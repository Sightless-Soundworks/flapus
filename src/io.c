/* ---- Audio pipeline: stream format, sinks, tags, WAV input/output, MD5, base64 ---- */

/* 1 if t is "NAME=value" with a valid Vorbis comment field name (0x20-0x7D except '='). */
static int fl_tag_valid(const char *t) {
   const char *p = t;
   if (!t) return 0;
   while (*p && *p != '=' && *p >= 0x20 && *p <= 0x7D) p++;
   return p > t && *p == '=';
}

/* FL_OK if every option is in range, else FL_ERR_BAD_ARG. */
static int fl_check_options(const fl_options *o) {
   int fs = o->frame_ms_x10, i;
   if (o->format < 0 || o->format > FL_FORMAT_OPUS) return FL_ERR_BAD_ARG;
   if (o->rate != 0 && (o->rate < 8000 || o->rate > 192000)) return FL_ERR_BAD_ARG;
   if ((o->bits && o->bits != 16 && o->bits != 24 && o->bits != 32) || (o->as_float & ~1)) return FL_ERR_BAD_ARG;
   if ((o->dither|o->flac_lax|o->vbr|o->cvbr|o->no_phase_inv) & ~1) return FL_ERR_BAD_ARG;
   if (o->flac_level < 0 || o->flac_level > 8 || o->threads < 0) return FL_ERR_BAD_ARG;
   if (o->bitrate < 0 || (o->bitrate > 0 && o->bitrate < 500)) return FL_ERR_BAD_ARG;
   if (o->complexity < 0 || o->complexity > 10) return FL_ERR_BAD_ARG;
   if (fs != 25 && fs != 50 && fs != 100 && fs != 200 && fs != 400 && fs != 600 && fs != 800 && fs != 1000 && fs != 1200)
      return FL_ERR_BAD_ARG;
   if (o->quality != -1 && !(o->quality >= 0 && o->quality <= 10)) return FL_ERR_BAD_ARG;
   if (o->quality >= 0 && o->bitrate > 0) return FL_ERR_BAD_ARG;
   if (o->signal < 0 || o->signal > 2 || o->expect_loss < 0 || o->expect_loss > 100) return FL_ERR_BAD_ARG;
   if (o->downmix < 0 || o->downmix > 2 || o->padding < 0 || o->padding > 0xFFFFFF) return FL_ERR_BAD_ARG;
   if ((o->flac_seektable|o->flac_verify|o->keep_time|o->remove_tags|o->discard_foreign|o->strict) & ~1) return FL_ERR_BAD_ARG;
   if (o->ntags < 0 || (o->ntags && !o->tags)) return FL_ERR_BAD_ARG;
   for (i = 0; i < o->ntags; i++)
      if (!fl_tag_valid(o->tags[i])) return FL_ERR_BAD_ARG;
   if (o->serialno < -1 || o->serialno > 4294967295LL || o->search < 0 || o->search > 1<<30) return FL_ERR_BAD_ARG;
   return FL_OK;
}

/* Buffered input that keeps at least the requested number of bytes in memory. The input
   is opened once, so stdin works as well: format detection looks at the buffer. base is
   the stream offset of buf[0]. Files can seek; pipes can only skip forward. */
typedef struct {
   FILE *f;
   fl_io io;            /* user input when f is NULL */
   unsigned char *buf;
   size_t cap, pos, len;
   fl_i64 base;
   int eof, seekable;
   int borrowed;        /* buf is the caller's memory (fl_reader_open_memory) */
} fl_inbuf;

/* fseek with 64-bit offsets, SEEK_SET and SEEK_CUR. */
static int fl_fseek64(FILE *f, fl_i64 off, int whence) {
#if defined(_WIN32)
   /* fpos_t is a 64-bit byte offset in every Windows C library, msvcrt.dll of NT 4 included */
   fpos_t pos;
   if (whence == SEEK_CUR) {
      if (fgetpos(f, &pos) != 0) return -1;
      off += pos;
   } else if (whence != SEEK_SET) return -1;
   pos = off;
   return fsetpos(f, &pos);
#elif (defined(__unix__) || defined(__APPLE__)) && !defined(__STRICT_ANSI__)
   return fseeko(f, (off_t)off, whence);
#else
   return off > LONG_MAX || off < LONG_MIN ? -1 : fseek(f, (long)off, whence);
#endif
}

static int fl_inbuf_open(fl_inbuf *b, const char *path) {
   memset(b, 0, sizeof(*b));
   if (!(b->f = fl_fopen(path, "rb"))) return FL_ERR_IO;
   b->seekable = b->f != stdin && fl_fseek64(b->f, 0, SEEK_CUR) == 0;
   return FL_OK;
}

static void fl_inbuf_open_io(fl_inbuf *b, const fl_io *io) {
   memset(b, 0, sizeof(*b));
   b->io = *io;
   b->seekable = io->seek != NULL;
}

/* Memory input: the whole stream is the buffer. */
static void fl_inbuf_open_memory(fl_inbuf *b, const void *data, size_t size) {
   memset(b, 0, sizeof(*b));
   b->buf = (unsigned char*)data;
   b->len = b->cap = size;
   b->eof = b->seekable = b->borrowed = 1;
}

static void fl_inbuf_close(fl_inbuf *b) {
   if (b->f) fl_fclose(b->f);
   if (!b->borrowed) free(b->buf);
   memset(b, 0, sizeof(*b));
}

static size_t fl_inbuf_raw(fl_inbuf *b, void *dst, size_t n) {
   if (b->borrowed) return 0;
   return b->f ? fread(dst, 1, n, b->f) : b->io.read ? b->io.read(b->io.user, dst, n) : 0;
}

static fl_i64 fl_inbuf_tell(const fl_inbuf *b) { return b->base+(fl_i64)b->pos; }

/* Makes n bytes available at buf+pos (fewer only at end of file). */
static int fl_inbuf_need(fl_inbuf *b, size_t n) {
   if (b->len-b->pos >= n || b->eof) return 0;
   if (b->pos > 0) {
      memmove(b->buf, b->buf+b->pos, b->len-b->pos);
      b->len -= b->pos;
      b->base += (fl_i64)b->pos;
      b->pos = 0;
   }
   if (n > b->cap) {
      size_t cap = n > 2*b->cap ? n : 2*b->cap;
      unsigned char *nb = (unsigned char*)realloc(b->buf, cap);
      if (!nb) return -1;
      b->buf = nb;
      b->cap = cap;
   }
   while (b->len < b->cap && !b->eof) {
      size_t r = fl_inbuf_raw(b, b->buf+b->len, b->cap-b->len);
      b->len += r;
      if (r == 0) b->eof = 1;
   }
   return 0;
}

/* Reads up to n bytes into dst, returns the number read. */
static size_t fl_inbuf_read(fl_inbuf *b, void *dst, size_t n) {
   size_t k = FL_MIN(n, b->len-b->pos);
   if (k) memcpy(dst, b->buf+b->pos, k);
   b->pos += k;
   if (k < n && !b->eof) {
      b->base += (fl_i64)b->len;
      b->pos = b->len = 0;
   }
   /* a read may return less than asked for; only 0 is the end */
   while (k < n && !b->eof) {
      size_t r = fl_inbuf_raw(b, (unsigned char*)dst+k, n-k);
      if (r == 0) b->eof = 1;
      b->base += (fl_i64)r;
      k += r;
   }
   return k;
}

/* Moves to stream offset off: within the buffer, by seeking, or (forward only) by
   reading through. Returns 0 or -1. */
static int fl_inbuf_seek(fl_inbuf *b, fl_i64 off) {
   unsigned char tmp[4096];
   if (off >= b->base && off <= b->base+(fl_i64)b->len) {
      b->pos = (size_t)(off-b->base);
      return 0;
   }
   if (b->seekable && !b->borrowed) {
      if (b->f ? fl_fseek64(b->f, off, SEEK_SET) != 0 : b->io.seek(b->io.user, off) != 0) return -1;
      b->base = off;
      b->pos = b->len = 0;
      b->eof = 0;
      return 0;
   }
   if (off < b->base || b->borrowed) return -1;
   b->pos = b->len;
   while (fl_inbuf_tell(b) < off && !b->eof) fl_inbuf_read(b, tmp, (size_t)FL_MIN(off-fl_inbuf_tell(b), (fl_i64)sizeof(tmp)));
   return fl_inbuf_tell(b) == off ? 0 : -1;
}

/* Skips n bytes; past the end of the input, to the end (memory input cannot seek there). */
static void fl_inbuf_skip(fl_inbuf *b, fl_u64 n) {
   if (n > (fl_u64)1<<62 || fl_inbuf_seek(b, fl_inbuf_tell(b)+(fl_i64)n) != 0) {
      b->pos = b->len;
      b->eof = 1;
   }
}

/* Input that cannot seek is read into memory, so that it can be scanned twice. */
static int fl_inbuf_make_seekable(fl_inbuf *b) {
   while (!b->seekable && !b->eof)
      if (fl_inbuf_need(b, b->len-b->pos+(b->cap ? b->cap : 65536)) < 0) return -1;
   return 0;
}

/* Output: a file, stdout or user callbacks. Errors are remembered until the end. */
typedef struct {
   FILE *f;
   fl_io io;            /* user output when f is NULL */
   int seekable, err;
} fl_out;

static fl_out *fl_out_file(const char *path, int rw) {
   fl_out *o = (fl_out*)calloc(1, sizeof(*o));
   if (!o) return NULL;
   if (!(o->f = fl_fopen(path, fl_is_std(path) ? "wb" : rw ? "w+b" : "wb"))) {
      free(o);
      return NULL;
   }
   o->seekable = o->f != stdout && fl_fseek64(o->f, 0, SEEK_CUR) == 0;  /* not a pipe */
   return o;
}

static fl_out *fl_out_from_io(const fl_io *io) {
   fl_out *o = (fl_out*)calloc(1, sizeof(*o));
   if (!o) return NULL;
   o->io = *io;
   o->seekable = io->seek != NULL;
   return o;
}

static size_t fl_out_write(fl_out *o, const void *p, size_t n) {
   size_t r;
   if (!n) return 0;
   r = o->f ? fwrite(p, 1, n, o->f) : o->io.write ? o->io.write(o->io.user, p, n) : 0;
   if (r != n) o->err = 1;
   return r;
}

static int fl_out_seek(fl_out *o, fl_i64 off) {
   if (!o->seekable) return -1;
   return o->f ? fl_fseek64(o->f, off, SEEK_SET) : o->io.seek(o->io.user, off);
}

/* Reads back output (WAV above 4 GB); 0 if the output cannot be read. */
static size_t fl_out_read(fl_out *o, void *p, size_t n) {
   size_t k = 0, r;
   if (o->f) return fread(p, 1, n, o->f);
   while (k < n && o->io.read && (r = o->io.read(o->io.user, (unsigned char*)p+k, n-k)) > 0) k += r;
   return k;
}

/* Closes the output: FL_OK, or FL_ERR_IO if a write or the close failed. */
static int fl_out_close(fl_out *o) {
   int ret;
   if (!o) return FL_OK;
   ret = o->err ? FL_ERR_IO : FL_OK;
   if (o->f && fl_fclose(o->f) != 0) ret = FL_ERR_IO;
   free(o);
   return ret;
}

static void fl_put_le32(unsigned char *p, fl_u32 v) { p[0] = v; p[1] = v>>8; p[2] = v>>16; p[3] = v>>24; }
static void fl_put_le16(unsigned char *p, int v) { p[0] = v; p[1] = v>>8; }
static fl_u32 fl_get_le32(const unsigned char *p) { return p[0]|(p[1]<<8)|(p[2]<<16)|((fl_u32)p[3]<<24); }
static int fl_get_le16(const unsigned char *p) { return p[0]|(p[1]<<8); }

/* ---- MD5 (RFC 1321) ---- */
typedef struct {
   fl_u32 h[4];
   fl_u64 len;
   unsigned char buf[64];
} fl_md5;

static void fl_md5_init(fl_md5 *m) {
   m->h[0] = 0x67452301;
   m->h[1] = 0xefcdab89;
   m->h[2] = 0x98badcfe;
   m->h[3] = 0x10325476;
   m->len = 0;
}

/* The 64 steps written out (RFC 1321): about 1.5 times as fast as a loop over tables. */
#define FL_MD5_F(x, y, z) ((z)^((x)&((y)^(z))))
#define FL_MD5_G(x, y, z) FL_MD5_F(z, x, y)
#define FL_MD5_H(x, y, z) ((x)^(y)^(z))
#define FL_MD5_I(x, y, z) ((y)^((x)|~(z)))
#define FL_MD5_STEP(f, a, b, c, d, x, k, s) (a += f(b, c, d)+(x)+(k), a = (a<<(s)|a>>(32-(s)))+(b))

static void fl_md5_block(fl_md5 *m, const unsigned char *p) {
   fl_u32 w[16], a = m->h[0], b = m->h[1], c = m->h[2], d = m->h[3];
   int i;
   for (i = 0; i < 16; i++) w[i] = fl_get_le32(p+4*i);
   FL_MD5_STEP(FL_MD5_F, a, b, c, d, w[0], 0xd76aa478, 7);
   FL_MD5_STEP(FL_MD5_F, d, a, b, c, w[1], 0xe8c7b756, 12);
   FL_MD5_STEP(FL_MD5_F, c, d, a, b, w[2], 0x242070db, 17);
   FL_MD5_STEP(FL_MD5_F, b, c, d, a, w[3], 0xc1bdceee, 22);
   FL_MD5_STEP(FL_MD5_F, a, b, c, d, w[4], 0xf57c0faf, 7);
   FL_MD5_STEP(FL_MD5_F, d, a, b, c, w[5], 0x4787c62a, 12);
   FL_MD5_STEP(FL_MD5_F, c, d, a, b, w[6], 0xa8304613, 17);
   FL_MD5_STEP(FL_MD5_F, b, c, d, a, w[7], 0xfd469501, 22);
   FL_MD5_STEP(FL_MD5_F, a, b, c, d, w[8], 0x698098d8, 7);
   FL_MD5_STEP(FL_MD5_F, d, a, b, c, w[9], 0x8b44f7af, 12);
   FL_MD5_STEP(FL_MD5_F, c, d, a, b, w[10], 0xffff5bb1, 17);
   FL_MD5_STEP(FL_MD5_F, b, c, d, a, w[11], 0x895cd7be, 22);
   FL_MD5_STEP(FL_MD5_F, a, b, c, d, w[12], 0x6b901122, 7);
   FL_MD5_STEP(FL_MD5_F, d, a, b, c, w[13], 0xfd987193, 12);
   FL_MD5_STEP(FL_MD5_F, c, d, a, b, w[14], 0xa679438e, 17);
   FL_MD5_STEP(FL_MD5_F, b, c, d, a, w[15], 0x49b40821, 22);
   FL_MD5_STEP(FL_MD5_G, a, b, c, d, w[1], 0xf61e2562, 5);
   FL_MD5_STEP(FL_MD5_G, d, a, b, c, w[6], 0xc040b340, 9);
   FL_MD5_STEP(FL_MD5_G, c, d, a, b, w[11], 0x265e5a51, 14);
   FL_MD5_STEP(FL_MD5_G, b, c, d, a, w[0], 0xe9b6c7aa, 20);
   FL_MD5_STEP(FL_MD5_G, a, b, c, d, w[5], 0xd62f105d, 5);
   FL_MD5_STEP(FL_MD5_G, d, a, b, c, w[10], 0x02441453, 9);
   FL_MD5_STEP(FL_MD5_G, c, d, a, b, w[15], 0xd8a1e681, 14);
   FL_MD5_STEP(FL_MD5_G, b, c, d, a, w[4], 0xe7d3fbc8, 20);
   FL_MD5_STEP(FL_MD5_G, a, b, c, d, w[9], 0x21e1cde6, 5);
   FL_MD5_STEP(FL_MD5_G, d, a, b, c, w[14], 0xc33707d6, 9);
   FL_MD5_STEP(FL_MD5_G, c, d, a, b, w[3], 0xf4d50d87, 14);
   FL_MD5_STEP(FL_MD5_G, b, c, d, a, w[8], 0x455a14ed, 20);
   FL_MD5_STEP(FL_MD5_G, a, b, c, d, w[13], 0xa9e3e905, 5);
   FL_MD5_STEP(FL_MD5_G, d, a, b, c, w[2], 0xfcefa3f8, 9);
   FL_MD5_STEP(FL_MD5_G, c, d, a, b, w[7], 0x676f02d9, 14);
   FL_MD5_STEP(FL_MD5_G, b, c, d, a, w[12], 0x8d2a4c8a, 20);
   FL_MD5_STEP(FL_MD5_H, a, b, c, d, w[5], 0xfffa3942, 4);
   FL_MD5_STEP(FL_MD5_H, d, a, b, c, w[8], 0x8771f681, 11);
   FL_MD5_STEP(FL_MD5_H, c, d, a, b, w[11], 0x6d9d6122, 16);
   FL_MD5_STEP(FL_MD5_H, b, c, d, a, w[14], 0xfde5380c, 23);
   FL_MD5_STEP(FL_MD5_H, a, b, c, d, w[1], 0xa4beea44, 4);
   FL_MD5_STEP(FL_MD5_H, d, a, b, c, w[4], 0x4bdecfa9, 11);
   FL_MD5_STEP(FL_MD5_H, c, d, a, b, w[7], 0xf6bb4b60, 16);
   FL_MD5_STEP(FL_MD5_H, b, c, d, a, w[10], 0xbebfbc70, 23);
   FL_MD5_STEP(FL_MD5_H, a, b, c, d, w[13], 0x289b7ec6, 4);
   FL_MD5_STEP(FL_MD5_H, d, a, b, c, w[0], 0xeaa127fa, 11);
   FL_MD5_STEP(FL_MD5_H, c, d, a, b, w[3], 0xd4ef3085, 16);
   FL_MD5_STEP(FL_MD5_H, b, c, d, a, w[6], 0x04881d05, 23);
   FL_MD5_STEP(FL_MD5_H, a, b, c, d, w[9], 0xd9d4d039, 4);
   FL_MD5_STEP(FL_MD5_H, d, a, b, c, w[12], 0xe6db99e5, 11);
   FL_MD5_STEP(FL_MD5_H, c, d, a, b, w[15], 0x1fa27cf8, 16);
   FL_MD5_STEP(FL_MD5_H, b, c, d, a, w[2], 0xc4ac5665, 23);
   FL_MD5_STEP(FL_MD5_I, a, b, c, d, w[0], 0xf4292244, 6);
   FL_MD5_STEP(FL_MD5_I, d, a, b, c, w[7], 0x432aff97, 10);
   FL_MD5_STEP(FL_MD5_I, c, d, a, b, w[14], 0xab9423a7, 15);
   FL_MD5_STEP(FL_MD5_I, b, c, d, a, w[5], 0xfc93a039, 21);
   FL_MD5_STEP(FL_MD5_I, a, b, c, d, w[12], 0x655b59c3, 6);
   FL_MD5_STEP(FL_MD5_I, d, a, b, c, w[3], 0x8f0ccc92, 10);
   FL_MD5_STEP(FL_MD5_I, c, d, a, b, w[10], 0xffeff47d, 15);
   FL_MD5_STEP(FL_MD5_I, b, c, d, a, w[1], 0x85845dd1, 21);
   FL_MD5_STEP(FL_MD5_I, a, b, c, d, w[8], 0x6fa87e4f, 6);
   FL_MD5_STEP(FL_MD5_I, d, a, b, c, w[15], 0xfe2ce6e0, 10);
   FL_MD5_STEP(FL_MD5_I, c, d, a, b, w[6], 0xa3014314, 15);
   FL_MD5_STEP(FL_MD5_I, b, c, d, a, w[13], 0x4e0811a1, 21);
   FL_MD5_STEP(FL_MD5_I, a, b, c, d, w[4], 0xf7537e82, 6);
   FL_MD5_STEP(FL_MD5_I, d, a, b, c, w[11], 0xbd3af235, 10);
   FL_MD5_STEP(FL_MD5_I, c, d, a, b, w[2], 0x2ad7d2bb, 15);
   FL_MD5_STEP(FL_MD5_I, b, c, d, a, w[9], 0xeb86d391, 21);
   m->h[0] += a;
   m->h[1] += b;
   m->h[2] += c;
   m->h[3] += d;
}
#undef FL_MD5_F
#undef FL_MD5_G
#undef FL_MD5_H
#undef FL_MD5_I
#undef FL_MD5_STEP

static void fl_md5_update(fl_md5 *m, const unsigned char *p, size_t n) {
   size_t have = (size_t)(m->len&63);
   m->len += n;
   if (have) {
      size_t take = 64-have < n ? 64-have : n;
      memcpy(m->buf+have, p, take);
      p += take;
      n -= take;
      if (have+take < 64) return;
      fl_md5_block(m, m->buf);
   }
   for (; n >= 64; n -= 64, p += 64) fl_md5_block(m, p);
   memcpy(m->buf, p, n);
}

static void fl_md5_final(fl_md5 *m, unsigned char out[16]) {
   unsigned char pad[72];
   fl_u64 bits = m->len*8;
   size_t padn = 64-(size_t)((m->len+8)&63);
   int i;
   memset(pad, 0, sizeof(pad));
   pad[0] = 0x80;
   fl_md5_update(m, pad, padn ? padn : 64);
   for (i = 0; i < 8; i++) pad[i] = (unsigned char)(bits>>(8*i));
   fl_md5_update(m, pad, 8);
   for (i = 0; i < 4; i++) fl_put_le32(out+4*i, m->h[i]);
}

/* Adds interleaved samples to the MD5 the way FLAC defines it (little-endian, (bits+7)/8 bytes). */
static void fl_md5_samples(fl_md5 *m, const fl_i32 *pcm, size_t n, int bits) {
   unsigned char tmp[4096];
   int bytes = (bits+7)/8;
   size_t i = 0;
   while (i < n) {
      size_t k, chunk = (n-i) < sizeof(tmp)/4 ? (n-i) : sizeof(tmp)/4;
      unsigned char *q = tmp;
      /* 2 and 3 bytes without the inner loop */
      if (bytes == 2)
         for (k = 0; k < chunk; k++, q += 2) {
            fl_u32 v = (fl_u32)pcm[i+k];
            q[0] = (unsigned char)v;
            q[1] = (unsigned char)(v>>8);
         }
      else if (bytes == 3)
         for (k = 0; k < chunk; k++, q += 3) {
            fl_u32 v = (fl_u32)pcm[i+k];
            q[0] = (unsigned char)v;
            q[1] = (unsigned char)(v>>8);
            q[2] = (unsigned char)(v>>16);
         }
      else
         for (k = 0; k < chunk; k++) {
            fl_u32 v = (fl_u32)pcm[i+k];
            int b;
            for (b = 0; b < bytes; b++) *q++ = (unsigned char)(v>>(8*b));
         }
      fl_md5_update(m, tmp, (size_t)(q-tmp));
      i += chunk;
   }
}

/* Ogg page CRC (polynomial 0x04c11db7), four bits at a time. */
static fl_u32 fl_ogg_crc(fl_u32 crc, const unsigned char *p, size_t n) {
   static const fl_u32 tab[16] = {0x00000000, 0x04c11db7, 0x09823b6e, 0x0d4326d9, 0x130476dc, 0x17c56b6b,
                                  0x1a864db2, 0x1e475005, 0x2608edb8, 0x22c9f00f, 0x2f8ad6d6, 0x2b4bcb61,
                                  0x350c9b64, 0x31cd86d3, 0x3c8ea00a, 0x384fbdbd};
   while (n--) {
      crc = crc<<4^tab[crc>>28^*p>>4];
      crc = crc<<4^tab[crc>>28^(*p++&15)];
   }
   return crc;
}

/* CRC of the Ogg page of len bytes at p, with its CRC field taken as zero. */
static fl_u32 fl_ogg_page_crc(const unsigned char *p, size_t len) {
   unsigned char h[27];
   memcpy(h, p, 27);
   memset(h+22, 0, 4);
   return fl_ogg_crc(fl_ogg_crc(0, h, 27), p+27, len-27);
}

/* ---- base64 (METADATA_BLOCK_PICTURE comments) ---- */
static char *fl_base64_encode(const unsigned char *p, int n) {
   static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
   char *out = (char*)malloc((size_t)(n+2)/3*4+1), *q = out;
   int i;
   if (!out) return NULL;
   for (i = 0; i < n; i += 3) {
      fl_u32 v = (fl_u32)p[i]<<16 | (i+1 < n ? p[i+1]<<8 : 0) | (i+2 < n ? p[i+2] : 0);
      *q++ = tab[v>>18];
      *q++ = tab[(v>>12)&63];
      *q++ = i+1 < n ? tab[(v>>6)&63] : '=';
      *q++ = i+2 < n ? tab[v&63] : '=';
   }
   *q = 0;
   return out;
}

/* Returns the decoded length or -1. */
static int fl_base64_decode(const char *s, int n, unsigned char *out) {
   fl_u32 acc = 0;
   int bits = 0, len = 0, i;
   for (i = 0; i < n; i++) {
      int c = s[i], v;
      if (c >= 'A' && c <= 'Z') v = c-'A';
      else if (c >= 'a' && c <= 'z') v = c-'a'+26;
      else if (c >= '0' && c <= '9') v = c-'0'+52;
      else if (c == '+') v = 62;
      else if (c == '/') v = 63;
      else if (c == '=') break;
      else return -1;
      acc = acc<<6|v;
      bits += 6;
      if (bits >= 8) {
         bits -= 8;
         out[len++] = (unsigned char)(acc>>bits);
      }
   }
   return len;
}

/* ---- Stream description shared by all sources and sinks ---- */
typedef struct {
   int type;  /* FLAC metadata block type */
   int len;
   unsigned char *data;
} fl_block;

typedef struct {
   int channels, rate;
   int bits;             /* significant bits per sample; samples are right-justified */
   int container_bits;   /* sample size of the source file (opusenc "samplesize") */
   int is_float;         /* samples are IEEE float bit patterns (bits = 32) */
   fl_i64 frames;        /* samples per channel, -1 = unknown */
   int opus_family;      /* Opus source: mapping family for the opusdec WAV header, else -1 */
   fl_u32 channel_mask;  /* WAV channel mask, 0 = default for the channel count */
   char **tags;          /* Vorbis comments "NAME=value" (vendor not kept) */
   int ntags;
   fl_block *blocks;     /* other FLAC metadata blocks (APPLICATION, CUESHEET) */
   int nblocks;
} fl_format;

static void fl_format_init(fl_format *f) {
   memset(f, 0, sizeof(*f));
   f->frames = -1;
   f->opus_family = -1;
}

/* Length for a header that cannot be patched at the end (stdout): the source length if
   it is exact, else -1 (Opus lengths are only approximate). */
static fl_i64 fl_exact_frames(const fl_format *f) { return f->opus_family >= 0 ? -1 : f->frames; }

static void fl_format_free(fl_format *f) {
   int i;
   for (i = 0; i < f->ntags; i++) free(f->tags[i]);
   for (i = 0; i < f->nblocks; i++) free(f->blocks[i].data);
   free(f->tags);
   free(f->blocks);
   f->tags = NULL;
   f->blocks = NULL;
   f->ntags = f->nblocks = 0;
}

static int fl_format_add_tag(fl_format *f, const char *s, int len) {
   char **t = (char**)realloc(f->tags, sizeof(char*)*(f->ntags+1));
   if (!t) return -1;
   f->tags = t;
   if (!(t[f->ntags] = (char*)malloc((size_t)len+1))) return -1;
   memcpy(t[f->ntags], s, len);
   t[f->ntags++][len] = 0;
   return 0;
}

static int fl_format_add_block(fl_format *f, int type, const unsigned char *data, int len) {
   fl_block *b = (fl_block*)realloc(f->blocks, sizeof(fl_block)*(f->nblocks+1));
   if (!b) return -1;
   f->blocks = b;
   b += f->nblocks;
   b->type = type;
   b->len = len;
   if (!(b->data = (unsigned char*)malloc(len > 0 ? len : 1))) return -1;
   memcpy(b->data, data, len);
   f->nblocks++;
   return 0;
}

/* Case-insensitive match of a comment field name ("NAME=" prefix). */
static int fl_tag_is(const char *tag, const char *name) {
   size_t n = strlen(name);
   return fl_same_ci(tag, name, n) && tag[n] == '=';
}

/* Parses a Vorbis comment block (vendor first) into f->tags. Returns 0 or -1. */
static int fl_parse_comments(fl_format *f, const unsigned char *p, long len) {
   fl_u64 pos = 4, n, i;  /* 64 bits: long has only 32 on Windows */
   if (len < 8) return -1;
   pos += fl_get_le32(p);
   if (pos+4 > (fl_u64)len) return -1;
   n = fl_get_le32(p+pos);
   pos += 4;
   for (i = 0; i < n; i++) {
      fl_u32 l;
      if (pos+4 > (fl_u64)len) return -1;
      l = fl_get_le32(p+pos);
      pos += 4;
      if (l > (fl_u64)len-pos) return -1;
      if (fl_format_add_tag(f, (const char*)p+pos, (int)l) < 0) return -1;
      pos += l;
   }
   return 0;
}

/* Sink: receives the decoded stream. Samples are interleaved in WAV/FLAC channel order. */
typedef struct fl_sink fl_sink;
struct fl_sink {
   int (*start)(fl_sink *s, const fl_format *f);
   int (*write)(fl_sink *s, const fl_i32 *pcm, int frames);
   int (*finish)(fl_sink *s);
   void (*destroy)(fl_sink *s);
   fl_i64 out_bytes, out_frames;  /* encoded output so far, for the ratio (0 = not reported) */
};

/* Source: an opened input that decodes step by step into a sink. */
typedef struct fl_source fl_source;
struct fl_source {
   fl_format fmt;
   /* decodes the next part: 1, 0 at the end, or an FL_ERR_* code */
   int (*step)(fl_source *s, fl_sink *sink);
   /* moves to a frame at or before frame and returns it in *at; NULL if not possible */
   int (*seek)(fl_source *s, fl_i64 frame, fl_i64 *at);
   void (*close)(fl_source *s);
   int end_status;  /* FL_ERR_CHECKSUM after a FLAC file read to the end whose MD5 differs */
   int damaged;     /* damage passed over (fl_options.strict) */
};

/* Default WAVE_FORMAT_EXTENSIBLE channel masks (FLAC channel order). */
static fl_u32 fl_default_mask(int channels) {
   static const fl_u32 masks[8] = {4, 3, 7, 0x33, 0x607, 0x60F, 0x70F, 0x63F};
   return channels >= 1 && channels <= 8 ? masks[channels-1] : 0;
}

/* ---- WAV input: RIFF, RF64/BW64 (EBU Tech 3306) and Sony Wave64 ---- */
static const unsigned char fl_w64_riff[16] = {'r', 'i', 'f', 'f', 0x2E, 0x91, 0xCF, 0x11, 0xA5, 0xD6, 0x28, 0xDB, 0x04, 0xC1, 0, 0};
/* Wave64 GUIDs of "wave", "fmt " and "data": the FourCC followed by these 12 bytes */
static const unsigned char fl_w64_tail[12] = {0xF3, 0xAC, 0xD3, 0x11, 0x8C, 0xD1, 0x00, 0xC0, 0x4F, 0x8E, 0xDB, 0x8A};

static fl_u64 fl_get_le64(const unsigned char *p) { return (fl_u64)fl_get_le32(p+4)<<32|fl_get_le32(p); }

/* 1 if the buffer starts a WAV, RF64/BW64 or Wave64 file. */
static int fl_is_wav(const unsigned char *b, size_t n) {
   if (n >= 12 && (memcmp(b, "RIFF", 4) == 0 || memcmp(b, "RF64", 4) == 0 || memcmp(b, "BW64", 4) == 0) &&
       memcmp(b+8, "WAVE", 4) == 0) return 1;
   return n >= 40 && memcmp(b, fl_w64_riff, 16) == 0 && memcmp(b+24, "wave", 4) == 0 && memcmp(b+28, fl_w64_tail, 12) == 0;
}

typedef struct {
   fl_source base;
   fl_inbuf *in;
   unsigned char *buf;
   fl_i32 *pcm;
   int bytes, C, shift;
   fl_i64 left, total, data_start;  /* frames left and in total (-1 if unknown) */
} fl_wav_src;

static int fl_wav_step(fl_source *s, fl_sink *sink) {
   fl_wav_src *w = (fl_wav_src*)s;
   int want = 4096, n, i, bytes = w->bytes, C = w->C, ret;
   if (w->left >= 0 && want > w->left) want = (int)w->left;
   n = want > 0 ? (int)(fl_inbuf_read(w->in, w->buf, (size_t)want*bytes*C)/((size_t)bytes*C)) : 0;
   for (i = 0; i < n*C; i++) {
      const unsigned char *p = w->buf+(size_t)i*bytes;
      fl_i32 v;
      if (bytes == 1) v = (int)p[0]-128;
      else if (bytes == 2) v = (fl_i16)(p[0]|(p[1]<<8));
      else if (bytes == 3) v = (fl_i32)(((fl_u32)p[0]<<8)|((fl_u32)p[1]<<16)|((fl_u32)p[2]<<24))>>8;
      else v = (fl_i32)fl_get_le32(p);
      if (w->shift) {
         if (v&((1<<w->shift)-1)) return FL_ERR_BAD_FILE;  /* samples use more bits than the header says */
         v >>= w->shift;
      }
      w->pcm[i] = v;
   }
   if (n > 0 && (ret = sink->write(sink, w->pcm, n)) != FL_OK) return ret;
   if (w->left >= 0 && n < want) s->damaged++;  /* the file ends before its data chunk does */
   if (w->left >= 0) w->left -= n;
   return n < want || want == 0 ? 0 : 1;
}

static int fl_wav_seek(fl_source *s, fl_i64 frame, fl_i64 *at) {
   fl_wav_src *w = (fl_wav_src*)s;
   if (!w->in->seekable && !w->in->eof) return FL_ERR_UNSUPPORTED;
   if (w->total >= 0 && frame > w->total) frame = w->total;
   if (fl_inbuf_seek(w->in, w->data_start+frame*w->bytes*w->C) != 0) return FL_ERR_IO;
   w->left = w->total >= 0 ? w->total-frame : -1;
   *at = frame;
   return FL_OK;
}

static void fl_wav_close(fl_source *s) {
   fl_wav_src *w = (fl_wav_src*)s;
   fl_format_free(&w->base.fmt);
   free(w->buf);
   free(w->pcm);
   free(w);
}

/* ---- Tags of WAV input: LIST/INFO and ID3v2 chunks ---- */

static char *fl_put_utf8(char *o, fl_u32 c) {
   if (c < 0x80) {
      *o++ = (char)c;
   } else if (c < 0x800) {
      *o++ = (char)(0xC0|c>>6);
      *o++ = (char)(0x80|(c&0x3F));
   } else if (c < 0x10000) {
      *o++ = (char)(0xE0|c>>12);
      *o++ = (char)(0x80|(c>>6&0x3F));
      *o++ = (char)(0x80|(c&0x3F));
   } else {
      *o++ = (char)(0xF0|c>>18);
      *o++ = (char)(0x80|(c>>12&0x3F));
      *o++ = (char)(0x80|(c>>6&0x3F));
      *o++ = (char)(0x80|(c&0x3F));
   }
   return o;
}

/* Text p (n bytes, up to a zero character) in encoding enc as a new UTF-8 string:
   0 ISO-8859-1, 1 UTF-16 (byte order from the BOM, else little-endian), 2 UTF-16BE, 3 UTF-8
   (if it is not valid: Windows-1252). *used: the bytes read, with the zero. NULL if out of
   memory. */
static char *fl_text_utf8(const unsigned char *p, size_t n, int enc, size_t *used) {
   static const fl_u16 cp1252[32] = {0x20AC, 0x81, 0x201A, 0x192, 0x201E, 0x2026, 0x2020, 0x2021, 0x2C6, 0x2030, 0x160,
                                     0x2039, 0x152, 0x8D, 0x17D, 0x8F, 0x90, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
                                     0x2013, 0x2014, 0x2DC, 0x2122, 0x161, 0x203A, 0x153, 0x9D, 0x17E, 0x178};
   char *u = (char*)malloc(3*n+1), *o = u;
   size_t i = 0, z;
   int be = enc == 2;
   if (!u) return NULL;
   if (enc == 1 || enc == 2) {
      if (enc == 1 && n >= 2 && ((p[0] == 0xFF && p[1] == 0xFE) || (p[0] == 0xFE && p[1] == 0xFF))) {
         be = p[0] == 0xFE;
         i = 2;
      }
      for (; i+1 < n; i += 2) {
         fl_u32 c = be ? (fl_u32)p[i]<<8|p[i+1] : (fl_u32)p[i+1]<<8|p[i], d;
         if (c == 0) {
            i += 2;
            break;
         }
         if (c >= 0xD800 && c < 0xE000) {
            d = i+3 < n ? (be ? (fl_u32)p[i+2]<<8|p[i+3] : (fl_u32)p[i+3]<<8|p[i+2]) : 0;
            if (c < 0xDC00 && d >= 0xDC00 && d < 0xE000) {
               c = 0x10000+((c-0xD800)<<10)+(d-0xDC00);
               i += 2;
            } else {
               c = 0xFFFD;  /* an unpaired surrogate */
            }
         }
         o = fl_put_utf8(o, c);
      }
      *used = FL_MIN(i, n);
   } else {
      for (z = 0; z < n && p[z]; z++);
      if (enc == 3 && fl_is_utf8(p, z)) {
         memcpy(o, p, z);
         o += z;
      } else {
         for (i = 0; i < z; i++) o = fl_put_utf8(o, enc == 3 && p[i] >= 0x80 && p[i] < 0xA0 ? cp1252[p[i]-0x80] : p[i]);
      }
      *used = z < n ? z+1 : n;
   }
   *o = 0;
   return u;
}

/* Adds the tag NAME=v unless v is empty (without trailing spaces) or the tag is there. */
static int fl_add_tag_value(fl_format *f, const char *name, const char *v) {
   size_t nl = strlen(name), vl = strlen(v);
   char *t;
   int i, ret = 0;
   while (vl > 0 && v[vl-1] == ' ') vl--;
   if (!vl) return 0;
   if (!(t = (char*)malloc(nl+vl+2))) return -1;
   memcpy(t, name, nl);
   t[nl] = '=';
   memcpy(t+nl+1, v, vl);
   t[nl+1+vl] = 0;
   for (i = 0; i < f->ntags && strcmp(f->tags[i], t) != 0; i++);
   if (i == f->ntags) ret = fl_format_add_tag(f, t, (int)(nl+1+vl));
   free(t);
   return ret;
}

/* Adds NAME=v; with total, "3/12" gives NAME=3 and total=12. */
static int fl_add_count_tag(fl_format *f, const char *name, const char *total, char *v) {
   char *t = total ? strchr(v, '/') : NULL;
   int r;
   if (t) *t++ = 0;
   r = fl_add_tag_value(f, name, v);
   if (r == 0 && t) r = fl_add_tag_value(f, total, t);
   return r;
}

/* The INFO list p (n bytes after "INFO"), with the names ffmpeg maps. */
static int fl_info_tags(fl_format *f, const unsigned char *p, size_t n) {
   static const char *const map[][2] = {{"INAM", "TITLE"}, {"IART", "ARTIST"}, {"IPRD", "ALBUM"}, {"ICRD", "DATE"},
                                        {"IGNR", "GENRE"}, {"ICMT", "COMMENT"}, {"ITRK", "TRACKNUMBER"},
                                        {"IPRT", "TRACKNUMBER"}, {"ICOP", "COPYRIGHT"}, {"ILNG", "LANGUAGE"}};
   size_t i = 0, k, used;
   while (i+8 <= n) {
      fl_u32 len = fl_get_le32(p+i+4);
      if (len > n-i-8) len = (fl_u32)(n-i-8);
      for (k = 0; k < sizeof(map)/sizeof(map[0]); k++)
         if (memcmp(p+i, map[k][0], 4) == 0) {
            char *v = fl_text_utf8(p+i+8, len, 3, &used);
            int r = v ? fl_add_count_tag(f, map[k][1], strcmp(map[k][1], "TRACKNUMBER") == 0 ? "TOTALTRACKS" : NULL, v) : -1;
            free(v);
            if (r < 0) return FL_ERR_ALLOC;
            break;
         }
      i += 8+(size_t)len+(len&1);
   }
   return FL_OK;
}

static size_t fl_synchsafe(const unsigned char *p) { return (size_t)(p[0]&127)<<21|(p[1]&127)<<14|(p[2]&127)<<7|(p[3]&127); }

/* Undoes the ID3 unsynchronisation (FF 00 -> FF) of p in place; returns the new length. */
static size_t fl_id3_unsync(unsigned char *p, size_t n) {
   size_t i, k = 0;
   for (i = 0; i < n; i++) {
      p[k++] = p[i];
      if (p[i] == 0xFF && i+1 < n && p[i+1] == 0) i++;
   }
   return k;
}

/* The tag METADATA_BLOCK_PICTURE=base64 of a FLAC picture block: type, MIME type (ml
   bytes), description (dl bytes), dim (width, height, depth, colors) and data (n bytes).
   A new string, NULL if out of memory. */
static char *fl_picture_tag(fl_u32 type, const char *mime, size_t ml, const char *desc, size_t dl, const fl_u32 *dim,
                            const unsigned char *data, size_t n) {
   size_t len = 32+ml+dl+n;
   unsigned char *b = (unsigned char*)malloc(len), *q = b;
   char *b64, *t = NULL;
   int i;
   if (!b) return NULL;
   fl_put_be32(q, type);
   fl_put_be32(q+4, (fl_u32)ml);
   memcpy(q+8, mime, ml);
   q += 8+ml;
   fl_put_be32(q, (fl_u32)dl);
   if (dl) memcpy(q+4, desc, dl);
   q += 4+dl;
   for (i = 0; i < 4; i++) fl_put_be32(q+4*i, dim[i]);
   fl_put_be32(q+16, (fl_u32)n);
   memcpy(q+20, data, n);
   if ((b64 = fl_base64_encode(b, (int)len)) && (t = (char*)malloc(strlen(b64)+24))) {
      strcpy(t, "METADATA_BLOCK_PICTURE=");
      strcat(t, b64);
   }
   free(b64);
   free(b);
   return t;
}

/* Adds a picture as METADATA_BLOCK_PICTURE; the size is read from PNG, JPEG and GIF data,
   else 0, and a missing MIME type from the data ("image/" if unknown). */
static int fl_add_picture_tag(fl_format *f, fl_u32 type, const char *mime, const char *desc, const unsigned char *data, size_t n) {
   fl_u32 dim[4] = {0, 0, 0, 0};
   char *t;
   int ret;
   if (!*mime) mime = fl_picture_mime(data, n) ? fl_picture_mime(data, n) : "image/";
   else if (strcmp(mime, "image/jpg") == 0) mime = "image/jpeg";
   fl_picture_size(mime, data, n, dim);
   if (!(t = fl_picture_tag(type, mime, strlen(mime), desc, strlen(desc), dim, data, n))) return -1;
   ret = fl_format_add_tag(f, t, (int)strlen(t));
   free(t);
   return ret;
}

/* One ID3v2 frame id (data d, n bytes) as tags, with the names Picard maps to Vorbis comments;
   "3/12" in TRCK and TPOS also gives TOTALTRACKS and TOTALDISCS. */
static int fl_id3_frame(fl_format *f, const unsigned char *id, const unsigned char *d, size_t n) {
   static const char *const map[][2] = {{"TIT2", "TITLE"}, {"TPE1", "ARTIST"}, {"TPE2", "ALBUMARTIST"}, {"TALB", "ALBUM"},
                                        {"TYER", "DATE"}, {"TDRC", "DATE"}, {"TCON", "GENRE"}, {"TRCK", "TRACKNUMBER"},
                                        {"TPOS", "DISCNUMBER"}, {"TCOM", "COMPOSER"}, {"TPE3", "CONDUCTOR"},
                                        {"TPE4", "REMIXER"}, {"TEXT", "LYRICIST"}, {"TPUB", "LABEL"}, {"TSRC", "ISRC"},
                                        {"TCOP", "COPYRIGHT"}, {"TBPM", "BPM"}, {"TLAN", "LANGUAGE"}, {"TIT1", "GROUPING"},
                                        {"TIT3", "SUBTITLE"}, {"TENC", "ENCODEDBY"}, {"TMED", "MEDIA"},
                                        {"TSOP", "ARTISTSORT"}, {"TSOA", "ALBUMSORT"}, {"TSOT", "TITLESORT"},
                                        {"TSO2", "ALBUMARTISTSORT"}};
   const char *name = NULL;
   char *v = NULL, *desc = NULL, *s;
   size_t k, used, pos = 1;
   int enc = d[0], r = 0;
   if (enc > 3) return 0;
   for (k = 0; k < sizeof(map)/sizeof(map[0]) && !name; k++)
      if (memcmp(id, map[k][0], 4) == 0) name = map[k][1];
   if (name) {
      /* ID3v2.4 separates several values with zero characters */
      while (pos < n && r == 0) {
         if (!(v = fl_text_utf8(d+pos, n-pos, enc, &used))) return -1;
         pos += used ? used : n;
         s = v;
         if (memcmp(id, "TCON", 4) == 0 && *s == '(' && (s = strchr(v, ')')) && s[1]) s++;  /* "(17)Rock": the name */
         else s = v;
         r = fl_add_count_tag(f, name, memcmp(id, "TRCK", 4) == 0 ? "TOTALTRACKS" : memcmp(id, "TPOS", 4) == 0 ? "TOTALDISCS" : NULL, s);
         free(v);
      }
      return r;
   }
   if (memcmp(id, "TXXX", 4) == 0) {
      /* the description is the name */
      if (!(desc = fl_text_utf8(d+1, n-1, enc, &used))) return -1;
      pos = 1+used;
      for (s = desc; *s; s++) {
         if (*s >= 'a' && *s <= 'z') *s -= 32;
         if (*s < 0x20 || *s > 0x7D || *s == '=') break;
      }
      while (!*s && s > desc && pos < n && r == 0) {
         if (!(v = fl_text_utf8(d+pos, n-pos, enc, &used))) r = -1;
         else r = fl_add_tag_value(f, desc, v);
         pos += used ? used : n;
         free(v);
      }
   } else if ((memcmp(id, "COMM", 4) == 0 || memcmp(id, "USLT", 4) == 0) && n > 4) {
      /* language, description, text: only comments without a description (not iTunNORM) */
      if (!(desc = fl_text_utf8(d+4, n-4, enc, &used))) return -1;
      if ((id[0] == 'U' || !*desc) && 4+used < n) {
         if (!(v = fl_text_utf8(d+4+used, n-4-used, enc, &used))) r = -1;
         else r = fl_add_tag_value(f, id[0] == 'U' ? "LYRICS" : "COMMENT", v);
         free(v);
      }
   } else if (memcmp(id, "APIC", 4) == 0) {
      /* MIME type (ISO-8859-1), picture type, description, data */
      char *mime;
      if (!(mime = fl_text_utf8(d+1, n-1, 0, &used))) return -1;
      pos = 1+used;
      if (pos < n && strcmp(mime, "-->") != 0) {
         int type = d[pos++];
         if ((desc = fl_text_utf8(d+pos, n-pos, enc, &used))) r = fl_add_picture_tag(f, (fl_u32)type, mime, desc, d+pos+used, n-pos-used);
         else r = -1;
      }
      free(mime);
   }
   free(desc);
   return r;
}

/* The ID3v2.3 or 2.4 tag p (n bytes) as tags; others and damaged frames are left out. */
static int fl_id3_tags(fl_format *f, const unsigned char *p, size_t n) {
   unsigned char *b;
   size_t size, i = 0;
   int ver, flags, ret = FL_OK;
   if (n < 10 || memcmp(p, "ID3", 3) != 0 || p[3] < 3 || p[3] > 4) return FL_OK;
   ver = p[3];
   flags = p[5];
   size = FL_MIN(fl_synchsafe(p+6), n-10);
   if (!(b = (unsigned char*)malloc(size+1))) return FL_ERR_ALLOC;
   memcpy(b, p+10, size);
   if (ver == 3 && (flags&0x80)) size = fl_id3_unsync(b, size);
   if ((flags&0x40) && size >= 4) i = ver == 3 ? 4+(size_t)fl_get_be32(b) : fl_synchsafe(b);  /* the extended header */
   while (ret == FL_OK && i+10 <= size && i+10 > i) {
      unsigned char *id = b+i, *d = b+i+10;
      size_t len = ver == 4 ? fl_synchsafe(b+i+4) : fl_get_be32(b+i+4), k;
      int ff = b[i+9];
      for (k = 0; k < 4 && ((b[i+k] >= 'A' && b[i+k] <= 'Z') || (b[i+k] >= '0' && b[i+k] <= '9')); k++);
      if (k < 4 || len > size-i-10) break;  /* padding or the end */
      i += 10+len;
      /* frame flags: compression and encryption are left out; grouping, a data length and
         (ID3v2.4) unsynchronisation are undone */
      if (ver == 3) {
         if (ff&0xC0) continue;
         if ((ff&0x20) && len) {
            d++;
            len--;
         }
      } else {
         if (ff&0x0C) continue;
         if ((ff&0x40) && len) {
            d++;
            len--;
         }
         if (ff&0x01) {
            if (len < 4) continue;
            d += 4;
            len -= 4;
         }
         if ((ff&0x02) || (flags&0x80)) len = fl_id3_unsync(d, len);
      }
      if (len > 0 && fl_id3_frame(f, id, d, len) < 0) ret = FL_ERR_ALLOC;
   }
   free(b);
   return ret;
}

/* The tags of LIST/INFO and of ID3, kept apart so that ID3 wins. */
typedef struct {
   fl_format info, id3;
} fl_wav_tags;

/* Tags from the chunk whose header ck was just read (contents len): LIST/INFO and "id3 " (or
   "ID3 "). The input stays at the contents. */
static int fl_wav_chunk_tags(fl_inbuf *in, const unsigned char *ck, fl_u64 len, fl_wav_tags *t) {
   const unsigned char *p;
   size_t n;
   int list = memcmp(ck, "LIST", 4) == 0;
   if ((!list && memcmp(ck, "id3 ", 4) != 0 && memcmp(ck, "ID3 ", 4) != 0) || len > 0xFFFFFF) return FL_OK;
   if (fl_inbuf_need(in, (size_t)len) < 0) return FL_ERR_ALLOC;
   p = in->buf+in->pos;
   n = (size_t)FL_MIN(len, (fl_u64)(in->len-in->pos));
   if (list) return n >= 4 && memcmp(p, "INFO", 4) == 0 ? fl_info_tags(&t->info, p+4, n-4) : FL_OK;
   return fl_id3_tags(&t->id3, p, n);
}

/* Sets f's tags: the ID3 ones, then those of LIST/INFO whose name ID3 does not have. */
static int fl_wav_merge_tags(fl_format *f, const fl_wav_tags *t) {
   int i, j;
   for (i = 0; i < t->id3.ntags; i++)
      if (fl_format_add_tag(f, t->id3.tags[i], (int)strlen(t->id3.tags[i])) < 0) return FL_ERR_ALLOC;
   for (i = 0; i < t->info.ntags; i++) {
      size_t nl = strcspn(t->info.tags[i], "=")+1;
      for (j = 0; j < t->id3.ntags && strncmp(t->id3.tags[j], t->info.tags[i], nl) != 0; j++);
      if (j == t->id3.ntags && fl_format_add_tag(f, t->info.tags[i], (int)strlen(t->info.tags[i])) < 0) return FL_ERR_ALLOC;
   }
   return FL_OK;
}

#define FL_WAV_KEEP_MAX 0x7FFFFF00  /* largest chunk kept: a block length is an int */

/* Foreign metadata as flac --keep-foreign-metadata stores it: one APPLICATION block "riff"
   (Wave64: "w64 ") per chunk in file order, the file header first, each chunk whole with
   its pad bytes but of "data" only the header. Adds the block of hdr (hl bytes) and body
   (n bytes). A block above 16 MB fits WAV output only: the FLAC sink refuses it. */
static int fl_wav_add_chunk(fl_format *f, int w64, const unsigned char *hdr, int hl, const unsigned char *body, size_t n) {
   unsigned char *b;
   int ret;
   if (n > FL_WAV_KEEP_MAX) return FL_ERR_TOO_LARGE;
   if (!(b = (unsigned char*)malloc(4+hl+n))) return FL_ERR_ALLOC;
   memcpy(b, w64 ? "w64 " : "riff", 4);
   memcpy(b+4, hdr, hl);
   if (n) memcpy(b+4+hl, body, n);
   ret = fl_format_add_block(f, 2, b, (int)(4+hl+n)) < 0 ? FL_ERR_ALLOC : FL_OK;
   free(b);
   return ret;
}

/* Adds the chunk whose header ck was just read (contents len, pad bytes after them); the
   input stays at the contents. *foreign counts the chunks besides "fmt ", "data" and "ds64". */
static int fl_wav_keep(fl_inbuf *in, fl_format *f, int w64, const unsigned char *ck, fl_u64 len, int pad, int *foreign) {
   int known = !w64 || memcmp(ck+4, fl_w64_tail, 12) == 0;
   int data = known && memcmp(ck, "data", 4) == 0;
   fl_u64 body = data ? 0 : len+pad;
   if (!known || (!data && memcmp(ck, "fmt ", 4) != 0 && (w64 || memcmp(ck, "ds64", 4) != 0))) (*foreign)++;
   if (body > FL_WAV_KEEP_MAX) return FL_ERR_TOO_LARGE;
   if (fl_inbuf_need(in, (size_t)body) < 0) return FL_ERR_ALLOC;
   return fl_wav_add_chunk(f, w64, ck, w64 ? 24 : 8, in->buf+in->pos, (size_t)FL_MIN(body, (fl_u64)(in->len-in->pos)));
}

/* Reads the chunks after the samples, from at up to end (-1 = the end of the file): their
   tags, and with keep the chunks as foreign metadata. Stops at anything that is not a
   complete chunk. */
static int fl_wav_tail(fl_inbuf *in, fl_format *f, int w64, fl_i64 at, fl_i64 end, int keep, fl_wav_tags *t, int *foreign) {
   unsigned char ck[24];
   int hl = w64 ? 24 : 8, ret, i;
   if (fl_inbuf_seek(in, at) != 0) return FL_OK;
   while (end < 0 || fl_inbuf_tell(in)+hl <= end) {
      fl_u64 len;
      int pad;
      if (fl_inbuf_read(in, ck, hl) != (size_t)hl) break;
      if (w64) {
         if ((len = fl_get_le64(ck+16)) < 24) break;
         len -= 24;
         pad = (int)((8-len%8)%8);
      } else {
         for (i = 0; i < 4 && ck[i] >= 0x20 && ck[i] <= 0x7E; i++);
         if (i < 4) break;  /* not a chunk ID, such as zero bytes at the end */
         len = fl_get_le32(ck+4);
         pad = (int)(len&1);
      }
      if (memcmp(ck, "data", 4) == 0 || (end >= 0 && fl_inbuf_tell(in)+(fl_i64)len > end)) break;
      if (len <= (keep ? FL_WAV_KEEP_MAX : 0xFFFFFF)) {
         if (fl_inbuf_need(in, (size_t)len) < 0) return FL_ERR_ALLOC;
         if (in->len-in->pos < len) break;  /* cut off */
      }
      if (keep && (ret = fl_wav_keep(in, f, w64, ck, len, pad, foreign)) != FL_OK) return ret;
      if (!w64 && (ret = fl_wav_chunk_tags(in, ck, len, t)) != FL_OK) return ret;
      fl_inbuf_skip(in, len+pad);
   }
   return FL_OK;
}

/* Opens WAV input: the header is read up to the samples, and the tags of LIST/INFO and ID3
   chunks (after the samples too, if the input can seek). keep: collect the foreign metadata
   into fmt.blocks (only if there are other chunks than "fmt " and "data"). */
static int fl_wav_open(fl_inbuf *in, int keep, fl_source **out) {
   unsigned char hdr[40], ck[24], fmt[40];
   int have_fmt = 0, ret, k, bytes = 0, C = 0, shift = 0, w64, rf64, foreign = 0;
   fl_i64 data_len = -1, ds64_data = -1, ds64_riff = -1, end;
   fl_wav_src *w = (fl_wav_src*)calloc(1, sizeof(*w));
   fl_format f;
   fl_wav_tags t;
   *out = NULL;
   if (!w) return FL_ERR_ALLOC;
   fl_format_init(&f);
   fl_format_init(&t.info);
   fl_format_init(&t.id3);
   ret = FL_ERR_BAD_FILE;
   if (fl_inbuf_need(in, 40) < 0) {
      ret = FL_ERR_ALLOC;
      goto fail;
   }
   if (!fl_is_wav(in->buf+in->pos, in->len-in->pos)) goto fail;
   w64 = memcmp(in->buf+in->pos, fl_w64_riff, 16) == 0;
   rf64 = !w64 && memcmp(in->buf+in->pos, "RIFF", 4) != 0;
   fl_inbuf_read(in, hdr, w64 ? 40 : 12);
   if (keep) {
      /* BW64 is stored as RF64, which flac knows */
      unsigned char h[12];
      memcpy(h, hdr, 12);
      if (rf64) memcpy(h, "RF64", 4);
      if ((k = fl_wav_add_chunk(&f, w64, w64 ? hdr : h, w64 ? 40 : 12, NULL, 0)) != FL_OK) {
         ret = k;
         goto fail;
      }
   }
   for (;;) {
      fl_u64 len;
      int pad;
      if (w64) {
         if (fl_inbuf_read(in, ck, 24) != 24) goto fail;
         len = fl_get_le64(ck+16);
         if (len < 24) goto fail;
         len -= 24;
         pad = (int)((8-len%8)%8);
      } else {
         if (fl_inbuf_read(in, ck, 8) != 8) goto fail;
         len = fl_get_le32(ck+4);
         pad = (int)(len&1);
      }
      if (keep && (k = fl_wav_keep(in, &f, w64, ck, len, pad, &foreign)) != FL_OK) {
         ret = k;
         goto fail;
      }
      if (!w64 && (k = fl_wav_chunk_tags(in, ck, len, &t)) != FL_OK) {
         ret = k;
         goto fail;
      }
      if (w64 && memcmp(ck+4, fl_w64_tail, 12) != 0) memset(ck, 0, 4);  /* not a known chunk */
      if (memcmp(ck, "fmt ", 4) == 0) {
         int format, n = len < 40 ? (int)len : 40;
         if (len < 16) goto fail;
         memset(fmt, 0, sizeof(fmt));
         if (fl_inbuf_read(in, fmt, n) != (size_t)n) goto fail;
         if (len > 40) fl_inbuf_skip(in, len-40);
         fl_inbuf_skip(in, pad);
         format = fl_get_le16(fmt);
         C = fl_get_le16(fmt+2);
         f.rate = (int)fl_get_le32(fmt+4);
         f.container_bits = f.bits = fl_get_le16(fmt+14);
         if (format == 0xFFFE && len >= 40) {
            int valid = fl_get_le16(fmt+18);
            format = fl_get_le16(fmt+24);
            f.channel_mask = fl_get_le32(fmt+20);
            if (valid > 0 && valid < f.bits) f.bits = valid;
         }
         if (format == 3 && f.container_bits == 32) f.is_float = 1;
         else if (format != 1 || (f.container_bits != 8 && f.container_bits != 16 && f.container_bits != 24 && f.container_bits != 32)) {
            ret = FL_ERR_UNSUPPORTED;
            goto fail;
         }
         if (f.is_float) f.bits = 32;
         shift = f.container_bits-f.bits;
         bytes = f.container_bits/8;
         have_fmt = 1;
      } else if (memcmp(ck, "data", 4) == 0) {
         if (!have_fmt) goto fail;
         if (rf64 && len == 0xFFFFFFFFu) data_len = ds64_data;
         else if (w64 || (len != 0xFFFFFFFFu && len != 0)) data_len = (fl_i64)len;
         break;
      } else if (rf64 && memcmp(ck, "ds64", 4) == 0 && len >= 28) {
         unsigned char ds[28];
         if (fl_inbuf_read(in, ds, 28) != 28) goto fail;
         ds64_riff = (fl_i64)FL_MIN(fl_get_le64(ds), (fl_u64)1<<62);
         ds64_data = (fl_i64)FL_MIN(fl_get_le64(ds+8), (fl_u64)1<<62);
         fl_inbuf_skip(in, len-28+pad);
      } else {
         fl_inbuf_skip(in, len+pad);
      }
   }
   if (C < 1 || C > 255 || f.rate <= 0 || f.rate > FL_MAX_RATE) {
      ret = FL_ERR_UNSUPPORTED;
      goto fail;
   }
   if (in->seekable && data_len >= 0) {
      /* the chunks after the samples, up to the end the header gives */
      fl_i64 back = fl_inbuf_tell(in), at = back+data_len+(w64 ? (8-data_len%8)%8 : data_len&1);
      end = w64 ? (fl_i64)FL_MIN(fl_get_le64(hdr+16), (fl_u64)1<<62) : rf64 ? (ds64_riff >= 0 ? 8+ds64_riff : -1) :
            8+(fl_i64)fl_get_le32(hdr+4);
      if (end < at) end = -1;  /* a size that streaming writers leave wrong */
      if ((k = fl_wav_tail(in, &f, w64, at, end, keep, &t, &foreign)) != FL_OK) {
         ret = k;
         goto fail;
      }
      if (fl_inbuf_seek(in, back) != 0) {
         ret = FL_ERR_IO;
         goto fail;
      }
   }
   if (!foreign) {
      /* only "fmt " and "data": nothing to keep */
      while (f.nblocks > 0) free(f.blocks[--f.nblocks].data);
      free(f.blocks);
      f.blocks = NULL;
   }
   if ((k = fl_wav_merge_tags(&f, &t)) != FL_OK) {
      ret = k;
      goto fail;
   }
   fl_format_free(&t.info);
   fl_format_free(&t.id3);
   if (f.channel_mask == fl_default_mask(C)) f.channel_mask = 0;
   f.channels = C;
   f.frames = data_len >= 0 ? data_len/((fl_i64)bytes*C) : -1;
   w->buf = (unsigned char*)malloc((size_t)4096*bytes*C);
   w->pcm = (fl_i32*)malloc(sizeof(fl_i32)*4096*C);
   if (!w->buf || !w->pcm) {
      ret = FL_ERR_ALLOC;
      goto fail;
   }
   w->in = in;
   w->bytes = bytes;
   w->C = C;
   w->shift = shift;
   w->left = w->total = f.frames;
   w->data_start = fl_inbuf_tell(in);
   w->base.fmt = f;
   w->base.step = fl_wav_step;
   w->base.seek = fl_wav_seek;
   w->base.close = fl_wav_close;
   *out = &w->base;
   return FL_OK;
fail:
   fl_format_free(&f);
   fl_format_free(&t.info);
   fl_format_free(&t.id3);
   free(w->buf);
   free(w->pcm);
   free(w);
   return ret;
}

/* ---- WAV output ----
   Opus sources get opusdec's header (16-bit, WAVE_FORMAT_EXTENSIBLE for family 1 with
   3..8 channels); other sources get flac's (extensible above 2 channels or 16 bits).
   Data that does not fit in 4 GB gets an RF64 header (EBU Tech 3306). */
typedef struct {
   fl_sink base;
   fl_out *f;
   int C, rate, bits, container, ext, is_float, rf64;
   fl_u32 mask;
   fl_i64 written;
   fl_u64 hdr_len;
   unsigned char *buf;
   size_t cap;
   unsigned char *fx;               /* foreign chunks (fl_wav_foreign): before "fmt ", between it and
                                       "data", after the samples, then the stored "fmt " chunk */
   size_t npre, nmid, npost, nfmt;  /* nfmt 0: a new "fmt " chunk */
} fl_wav_sink;

static const unsigned char fl_pcm_guid[16] = {1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71};

/* Header length up to the samples, without the ds64 chunk of RF64. */
static fl_u64 fl_wav_plain_len(const fl_wav_sink *w) {
   return 20+(w->nfmt ? w->nfmt : 8+(w->ext ? 40 : 16))+w->npre+w->nmid;
}

/* Largest data size of a plain RIFF header. */
static fl_u64 fl_wav_plain_max(const fl_wav_sink *w) {
   fl_u64 used = fl_wav_plain_len(w)+w->npost;
   return used < 0xFFFFFFFFu ? 0xFFFFFFFFu-used : 0;
}

/* 1 if the stored "fmt " chunk c (n bytes with its header) describes the samples written:
   then it is written as it was, so a WAV file comes back byte for byte. */
static int fl_wav_fmt_fits(const fl_wav_sink *w, const unsigned char *c, size_t n) {
   const unsigned char *p = c+8;
   fl_u32 len = fl_get_le32(c+4);
   int tag, bits, valid, bpf = w->container/8*w->C;
   fl_u32 mask = fl_default_mask(w->C);
   if (len < 16 || len > n-8) return 0;
   tag = fl_get_le16(p);
   bits = valid = fl_get_le16(p+14);
   if (tag == 0xFFFE) {
      if (len < 40 || memcmp(p+26, fl_pcm_guid+2, 14) != 0) return 0;
      if (fl_get_le16(p+18)) valid = fl_get_le16(p+18);
      mask = fl_get_le32(p+20);
      tag = fl_get_le16(p+24);
   }
   return tag == (w->is_float ? 3 : 1) && fl_get_le16(p+2) == w->C && fl_get_le32(p+4) == (fl_u32)w->rate &&
          fl_get_le32(p+8) == (fl_u32)bpf*w->rate && fl_get_le16(p+12) == bpf && bits == w->container &&
          valid == w->bits && mask == (w->ext ? w->mask : fl_default_mask(w->C));
}

/* Takes the foreign metadata from f->blocks (APPLICATION "riff", see fl_wav_add_chunk). Without
   a complete layout (header, "fmt ", "data") nothing is written. */
static int fl_wav_foreign(fl_wav_sink *w, const fl_format *f) {
   size_t len[3] = {0, 0, 0}, pos[3], nfmt = 0;
   const unsigned char *fmt = NULL;
   int pass, i, n, part;
   for (pass = 0; pass < 2; pass++) {
      for (i = n = part = 0; i < f->nblocks; i++) {
         const unsigned char *c = f->blocks[i].data+4;
         size_t cl = (size_t)f->blocks[i].len-4;
         if (f->blocks[i].type != 2 || f->blocks[i].len < 4 || memcmp(c-4, "riff", 4) != 0) continue;
         if (n++ == 0) {
            if (cl < 12 || (memcmp(c, "RIFF", 4) != 0 && memcmp(c, "RF64", 4) != 0) || memcmp(c+8, "WAVE", 4) != 0) return FL_OK;
         } else if (cl < 8 || (memcmp(c, "fmt ", 4) == 0 && part != 0) || (memcmp(c, "data", 4) == 0 && part != 1)) {
            return FL_OK;
         } else if (memcmp(c, "fmt ", 4) == 0 || memcmp(c, "data", 4) == 0) {
            if (++part == 1 && pass == 0) {
               fmt = c;
               nfmt = cl;
            }
         } else if (n == 2 && memcmp(c, "ds64", 4) == 0) {
            /* the RF64 sizes are written anew */
         } else if (pass == 0) {
            len[part] += cl;
         } else {
            memcpy(w->fx+pos[part], c, cl);
            pos[part] += cl;
         }
      }
      if (part != 2) return FL_OK;
      if (pass == 0) {
         if (!fl_wav_fmt_fits(w, fmt, nfmt)) nfmt = 0;
         if (!(w->fx = (unsigned char*)malloc(len[0]+len[1]+len[2]+nfmt+1))) return FL_ERR_ALLOC;
         pos[0] = 0;
         pos[1] = len[0];
         pos[2] = len[0]+len[1];
         if (nfmt) memcpy(w->fx+pos[2]+len[2], fmt, nfmt);
      }
   }
   w->npre = len[0];
   w->nmid = len[1];
   w->npost = len[2];
   w->nfmt = nfmt;
   return FL_OK;
}

static void fl_put_le64(unsigned char *p, fl_u64 v) {
   fl_put_le32(p, (fl_u32)v);
   fl_put_le32(p+4, (fl_u32)(v>>32));
}

static int fl_wav_header(fl_wav_sink *w, fl_u64 data_bytes) {
   unsigned char h[48], q[48], d[8];
   int bpf = w->container/8*w->C, fmt = w->ext ? 40 : 16, hl = w->rf64 ? 48 : 12, ok;
   fl_u64 n = fl_wav_plain_len(w)+(w->rf64 ? 36 : 0), room = n+w->npost < 0xFFFFFFFFu ? 0xFFFFFFFFu-n-w->npost : 0;
   fl_u32 db = data_bytes > room ? (fl_u32)room : (fl_u32)data_bytes;
   if (w->rf64) {
      /* RF64 with a ds64 chunk; the 32-bit sizes are -1 */
      memcpy(h, "RF64", 4);
      fl_put_le32(h+4, 0xFFFFFFFFu);
      memcpy(h+8, "WAVEds64", 8);
      fl_put_le32(h+16, 28);
      fl_put_le64(h+20, data_bytes+(data_bytes&1)+n-8+w->npost);
      fl_put_le64(h+28, data_bytes);
      fl_put_le64(h+36, bpf ? data_bytes/bpf : 0);
      fl_put_le32(h+44, 0);
      db = 0xFFFFFFFFu;
   } else {
      memcpy(h, "RIFF", 4);
      fl_put_le32(h+4, (fl_u32)(db+(db&1)+n-8+w->npost));  /* with the pad byte after odd data, as flac */
      memcpy(h+8, "WAVE", 4);
   }
   memcpy(q, "fmt ", 4);
   fl_put_le32(q+4, fmt);
   fl_put_le16(q+8, w->ext ? 0xFFFE : w->is_float ? 3 : 1);
   fl_put_le16(q+10, w->C);
   fl_put_le32(q+12, w->rate);
   fl_put_le32(q+16, (fl_u32)bpf*w->rate);
   fl_put_le16(q+20, bpf);
   fl_put_le16(q+22, w->container);
   if (w->ext) {
      fl_put_le16(q+24, 22);
      fl_put_le16(q+26, w->bits);
      fl_put_le32(q+28, w->mask);
      memcpy(q+32, fl_pcm_guid, 16);
   }
   memcpy(d, "data", 4);
   fl_put_le32(d+4, db);
   w->hdr_len = n;
   ok = fl_out_write(w->f, h, hl) == (size_t)hl && fl_out_write(w->f, w->fx, w->npre) == w->npre;
   if (w->nfmt) ok = ok && fl_out_write(w->f, w->fx+w->npre+w->nmid+w->npost, w->nfmt) == w->nfmt;
   else ok = ok && fl_out_write(w->f, q, 8+fmt) == (size_t)(8+fmt);
   ok = ok && fl_out_write(w->f, w->fx+w->npre, w->nmid) == w->nmid && fl_out_write(w->f, d, 8) == 8;
   return ok ? FL_OK : FL_ERR_IO;
}

/* Moves everything after a plain header 36 bytes on, for an RF64 header (data that was
   not known to exceed 4 GB in advance). The file is open for reading as well. */
static int fl_wav_make_room(fl_wav_sink *w, fl_u64 end) {
   size_t chunk = 1<<20;
   unsigned char *b = (unsigned char*)malloc(chunk);
   fl_u64 pos = end;
   if (!b) return FL_ERR_ALLOC;
   while (pos > (fl_u64)w->hdr_len) {
      size_t k = (size_t)FL_MIN((fl_u64)chunk, pos-w->hdr_len);
      pos -= k;
      if (fl_out_seek(w->f, (fl_i64)pos) != 0 || fl_out_read(w->f, b, k) != k ||
          fl_out_seek(w->f, (fl_i64)pos+36) != 0 || fl_out_write(w->f, b, k) != k) {
         free(b);
         return FL_ERR_IO;
      }
   }
   free(b);
   return FL_OK;
}

/* Data size for the first header: 0 for files (rewritten in finish), but stdout cannot
   seek back, so it gets the exact length, or the maximum if that is unknown. */
static fl_u64 fl_wav_start_size(fl_wav_sink *w, const fl_format *f) {
   fl_i64 frames = fl_exact_frames(f);
   if (w->f->seekable) return 0;
   return frames >= 0 ? (fl_u64)frames*w->C*(w->container/8) : ~(fl_u64)0;
}

static int fl_wav_start(fl_sink *s, const fl_format *f) {
   fl_wav_sink *w = (fl_wav_sink*)s;
   static const fl_u32 opus_masks[8] = {4, 3, 7, 0x33, 0x37, 0x3F, 0x70F, 0x63F};
   int ret;
   w->C = f->channels;
   w->rate = f->rate;
   w->bits = f->bits;
   w->container = f->is_float ? 32 : (f->bits+7)/8*8;
   if (f->is_float) {
      w->is_float = 1;
   } else if (f->opus_family >= 0) {
      /* opusdec's header for 16 bits; above 16 bits always extensible */
      int surround = f->opus_family == 1 && w->C >= 3 && w->C <= 8;
      w->ext = surround || w->bits > 16;
      w->mask = surround ? opus_masks[w->C-1] : w->ext ? fl_default_mask(w->C) : 0;
   } else {
      w->ext = w->C > 2 || w->bits > 16 || w->bits != w->container;
      w->mask = f->channel_mask ? f->channel_mask : fl_default_mask(w->C);
   }
   if ((ret = fl_wav_foreign(w, f)) != FL_OK) return ret;
   if (fl_exact_frames(f) >= 0) w->rf64 = (fl_u64)fl_exact_frames(f)*w->C*(w->container/8) > fl_wav_plain_max(w);
   return fl_wav_header(w, fl_wav_start_size(w, f));
}

static int fl_wav_write(fl_sink *s, const fl_i32 *pcm, int n) {
   fl_wav_sink *w = (fl_wav_sink*)s;
   int bytes = w->container/8, shift = w->container-w->bits, i, b;
   size_t need = (size_t)n*w->C*bytes;
   unsigned char *q;
   if (w->is_float) shift = 0;
   if (need > w->cap) {
      unsigned char *nb = (unsigned char*)realloc(w->buf, need);
      if (!nb) return FL_ERR_ALLOC;
      w->buf = nb;
      w->cap = need;
   }
   q = w->buf;
   /* 2 and 3 bytes without the inner loop */
   if (bytes == 2)
      for (i = 0; i < n*w->C; i++, q += 2) {
         fl_u32 v = (fl_u32)pcm[i]<<shift;
         q[0] = (unsigned char)v;
         q[1] = (unsigned char)(v>>8);
      }
   else if (bytes == 3)
      for (i = 0; i < n*w->C; i++, q += 3) {
         fl_u32 v = (fl_u32)pcm[i]<<shift;
         q[0] = (unsigned char)v;
         q[1] = (unsigned char)(v>>8);
         q[2] = (unsigned char)(v>>16);
      }
   else
      for (i = 0; i < n*w->C; i++) {
         fl_u32 v = (fl_u32)pcm[i]<<shift;
         if (bytes == 1) *q++ = (unsigned char)(v+128);
         else for (b = 0; b < bytes; b++) *q++ = (unsigned char)(v>>(8*b));
      }
   if (fl_out_write(w->f, w->buf, need) != need) return FL_ERR_IO;
   w->written += n;
   return FL_OK;
}

static int fl_wav_finish(fl_sink *s) {
   fl_wav_sink *w = (fl_wav_sink*)s;
   fl_u64 data = (fl_u64)w->written*w->C*(w->container/8);
   int ret = FL_OK;
   if (data&1) ret = fl_out_write(w->f, "", 1) == 1 ? FL_OK : FL_ERR_IO;
   if (ret == FL_OK && fl_out_write(w->f, w->fx+w->npre+w->nmid, w->npost) != w->npost) ret = FL_ERR_IO;
   if (w->f->seekable) {  /* stdout keeps the header from start() */
      if (ret == FL_OK && !w->rf64 && data > fl_wav_plain_max(w)) {
         ret = fl_wav_make_room(w, w->hdr_len+data+(data&1)+w->npost);
         w->rf64 = 1;
      }
      if (ret == FL_OK) ret = fl_out_seek(w->f, 0) == 0 ? fl_wav_header(w, data) : FL_ERR_IO;
   }
   if (fl_out_close(w->f) != FL_OK && ret == FL_OK) ret = FL_ERR_IO;
   w->f = NULL;
   return ret;
}

static void fl_wav_destroy(fl_sink *s) {
   fl_wav_sink *w = (fl_wav_sink*)s;
   fl_out_close(w->f);
   free(w->buf);
   free(w->fx);
   free(w);
}

static fl_sink *fl_wav_sink_create(fl_out *out, int *err) {
   fl_wav_sink *w = (fl_wav_sink*)calloc(1, sizeof(*w));
   if (!w) {
      *err = FL_ERR_ALLOC;
      return NULL;
   }
   w->f = out;
   w->base.start = fl_wav_start;
   w->base.write = fl_wav_write;
   w->base.finish = fl_wav_finish;
   w->base.destroy = fl_wav_destroy;
   return &w->base;
}

/* ---- Memory output (fl_read_audio) ---- */
typedef struct {
   fl_sink base;
   fl_audio *a;
   fl_i64 cap;
} fl_mem_sink;

static int fl_mem_start(fl_sink *s, const fl_format *f) {
   fl_mem_sink *m = (fl_mem_sink*)s;
   m->a->channels = f->channels;
   m->a->rate = f->rate;
   m->a->bits = f->bits;
   m->a->is_float = f->is_float;
   m->a->frames = 0;
   return FL_OK;
}

static int fl_mem_write(fl_sink *s, const fl_i32 *pcm, int n) {
   fl_mem_sink *m = (fl_mem_sink*)s;
   fl_audio *a = m->a;
   if (a->frames+n > m->cap) {
      fl_i64 cap = m->cap ? 2*m->cap : 65536;
      int *ns;
      while (cap < a->frames+n) cap *= 2;
      ns = (int*)realloc(a->samples, (size_t)cap*a->channels*sizeof(int));
      if (!ns) return FL_ERR_ALLOC;
      a->samples = ns;
      m->cap = cap;
   }
   memcpy(a->samples+(size_t)a->frames*a->channels, pcm, (size_t)n*a->channels*sizeof(int));
   a->frames += n;
   return FL_OK;
}

static int fl_mem_finish(fl_sink *s) { (void)s; return FL_OK; }
static void fl_mem_destroy(fl_sink *s) { free(s); }
