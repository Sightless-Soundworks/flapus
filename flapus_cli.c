/* Command line front end for flapus.h: converts between WAV, FLAC and Ogg Opus. */
#define FLAPUS_IMPLEMENTATION
#include "flapus.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdarg.h>

/* fprintf(stderr, ...), but to a Windows console as UTF-16, so that file names show
   correctly whatever its code page. */
static void eprintf(const char *fmt, ...) {
   va_list ap;
   va_start(ap, fmt);
#ifdef _WIN32
   {
      HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
      DWORD mode, done;
      if (GetConsoleMode(h, &mode)) {
         char buf[4096];
         wchar_t w[4096];
         int n;
         vsnprintf(buf, sizeof(buf), fmt, ap);
         va_end(ap);
         buf[sizeof(buf)-1] = 0;
         /* UTF-8 (the arguments, see utf8_args), else the ANSI code page */
         if ((n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, buf, -1, w, 4096)) <= 0)
            n = MultiByteToWideChar(CP_ACP, 0, buf, -1, w, 4096);
         fflush(stderr);
         if (n > 1) WriteConsoleW(h, w, (DWORD)(n-1), &done, NULL);
         return;
      }
   }
#endif
   vfprintf(stderr, fmt, ap);
   va_end(ap);
}

static void usage(FILE *f) {
   fprintf(f,
      "flapus - Opus and FLAC encoder/decoder\n"
      "Usage: flapus [options] input [output]\n"
      "       flapus [options] --output-dir DIR input...\n"
      "       flapus -t input...\n"
      "       flapus --help | --version\n"
      "  The input format (WAV, FLAC, Ogg FLAC, Ogg Opus) is detected from the file.\n"
      "  The output format follows the extension: .wav, .flac or .opus.\n"
      "  Without output, a FLAC or Opus file is converted onto itself (FLAC to FLAC,\n"
      "  Opus to Opus); WAV input needs an output.\n"
      "  Use - for stdin or stdout (stdout needs --format).\n"
      "  A missing output folder is created.\n"
      "  Options may also follow the file names; -- ends the options. Options with a\n"
      "  value may also be written --name=VALUE.\n"
      "General:\n"
      "      --format F       output format: wav, flac or opus (overrides the extension)\n"
      "      --output-dir DIR  convert each input into DIR, named after it; the output\n"
      "                       format is --format, else the input's (WAV needs --format)\n"
      "  -t, --test           decode each input without output and report damage (the\n"
      "                       FLAC MD5, wrong Ogg CRCs and missing pages)\n"
      "      --search N       look for the start of the stream up to N KB into the input,\n"
      "                       such as an Opus stream in an exe (default 64)\n"
      "      --padding [N]    free bytes after the tags, so tags can be edited later:\n"
      "                       N, or without N 8192 for FLAC and 512 for Opus\n"
      "                       (default: none)\n"
      "      --remove-tags    leave out the input's tags and pictures\n"
      "      --discard-foreign-metadata  leave out WAV chunks besides \"fmt \" and \"data\"\n"
      "                       (default: kept, in FLAC as flac --keep-foreign-metadata\n"
      "                       stores them, and written back into WAV output)\n"
      "      --no-timestamp   do not give the output the input's modification time (and,\n"
      "                       FLAC to FLAC or Opus to Opus, its creation time)\n"
      "  -f, --force          overwrite an existing output file\n"
      "  -s, --silent         no progress display\n"
      "  -v, --version        show the version and how this build was made\n"
      "      --delete-input-file  delete the input file after a successful conversion\n"
      "Tags (FLAC and Opus output; they replace the input's tags of the same name):\n"
      "  -T, --tag NAME=VALUE  add a tag; an empty VALUE only removes the input's NAME tags\n"
      "      --tag-from-file NAME=FILE  add a tag with the contents of FILE\n"
      "      --picture SPEC   add a picture: FILE (front cover), or as with flac\n"
      "                       TYPE|MIME|DESCRIPTION|WIDTHxHEIGHTxDEPTH[/COLORS]|FILE\n"
      "                       (empty TYPE: front cover; empty MIME and size: from FILE)\n"
      "FLAC output:\n"
      "      --level N        0 (fastest) .. 8 (smallest), default 5\n"
      "  -V, --verify         decode every frame again and compare it with the input\n"
      "      --cuesheet FILE  store the cue sheet FILE as a CUESHEET block, as flac\n"
      "                       (WAV or FLAC input of one album; replaces the input's)\n"
      "      --lax            allow streams outside the FLAC subset (even smaller, but\n"
      "                       not every hardware player supports them)\n"
      "      --threads N      encoder threads, at most 64 (default 0 = one per CPU)\n"
      "      --no-seektable   no seek table (default: a seek point every 10 s)\n"
      "Sample format (WAV and FLAC output, and Opus from Opus):\n"
      "      --bits N         16, 24 or 32 (default: 16 from Opus, else the input's)\n"
      "      --float          32-bit float samples (WAV, or Opus from Opus)\n"
      "      --no-dither      plain rounding instead of shaped dither to 16 bits\n"
      "Opus input:\n"
      "      --rate N         output sample rate (default: original input rate)\n"
#ifdef FLAPUS_HAVE_ENCODER
      "Opus output:\n"
      "      --bitrate N      target bitrate in kbit/s (default: automatic)\n"
      "      --quality N      0-10 relative to the automatic bitrate (default 6)\n"
      "      --vbr            variable bitrate (default)\n"
      "      --cvbr           constrained variable bitrate\n"
      "      --hard-cbr       constant bitrate\n"
      "      --music          tune low bitrates for music\n"
      "      --speech         tune low bitrates for speech\n"
      "      --comp N         complexity 0-10 (default 10)\n"
      "      --framesize N    2.5, 5, 10, 20 (default), 40, 60, 80, 100, 120 ms\n"
      "      --expect-loss N  expected packet loss in percent (default 0)\n"
      "      --downmix-mono   downmix to mono\n"
      "      --downmix-stereo downmix to stereo (if more than 2 channels)\n"
      "      --no-phase-inv   disable phase inversion for intensity stereo\n"

      "      --serial N       Ogg serial number (default: random)\n"
#endif
      );
}

/* --version: the version, whether the Opus encoder is built in, the target and the compiler. */
static void version(void) {
   printf("flapus %s\n", FLAPUS_VERSION);
#ifdef FLAPUS_HAVE_ENCODER
   printf("Opus encoder: libopus %s\n", lo_PACKAGE_VERSION);
#else
   printf("Opus encoder: not included\n");
#endif
#if defined(__x86_64__) || defined(_M_X64)
   printf("x86-64");
#elif defined(__i386__) || defined(_M_IX86)
   printf("x86 (32-bit)");
#elif defined(__aarch64__) || defined(_M_ARM64)
   printf("ARM64");
#elif defined(__arm__) || defined(_M_ARM)
   printf("ARM (32-bit)");
#else
   printf("%d-bit", (int)sizeof(void*)*8);
#endif
#if defined(__clang__)
   printf(", Clang %d.%d.%d\n", __clang_major__, __clang_minor__, __clang_patchlevel__);
#elif defined(__GNUC__)
   printf(", GCC %d.%d.%d\n", __GNUC__, __GNUC_MINOR__, __GNUC_PATCHLEVEL__);
#elif defined(_MSC_VER)
   printf(", MSVC %d\n", _MSC_VER);
#else
   printf("\n");
#endif
}

/* Appends an option to the ENCODER_OPTIONS tag text. */
static void note(char *opts, size_t size, const char *a, const char *b) {
   size_t len = strlen(opts);
   snprintf(opts+len, size-len, "%s%s%s%s", len ? " " : "", a, b ? " " : "", b ? b : "");
}

/* Progress line like flac: "input: 42% complete, ratio=0.541". */
typedef struct {
   const char *name;
   int percent, shown;
   clock_t last;
   double ratio;
} progress_state;

static void progress(void *user, double done, double ratio) {
   progress_state *p = (progress_state*)user;
   int percent = done >= 0 ? (int)(done*100) : -1;
   clock_t now = clock();
   p->ratio = ratio;
   if (done >= 1.0) return;  /* the final line is printed by main() */
   if (p->shown && percent == p->percent && now-p->last < CLOCKS_PER_SEC/2) return;
   p->percent = percent;
   p->last = now;
   p->shown = 1;
   if (percent >= 0 && ratio >= 0) eprintf("\r%s: %d%% complete, ratio=%.3f   ", p->name, percent, ratio);
   else if (percent >= 0) eprintf("\r%s: %d%% complete   ", p->name, percent);
   else if (ratio >= 0) eprintf("\r%s: ratio=%.3f   ", p->name, ratio);
   fflush(stderr);
}

/* Options without a value, and with one (--padding takes one only if it is a number). */
static const char *const flag_opts[] = {"-h", "--help", "-v", "--version", "-s", "--silent", "-f", "--force", "-t", "--test",
                                        "--delete-input-file", "--lax", "--no-seektable", "--discard-foreign-metadata",
                                        "-V", "--verify", "--remove-tags", "--no-timestamp", "--no-dither", "--float",
                                        "--vbr", "--cvbr", "--hard-cbr", "--music", "--speech", "--no-phase-inv",
                                        "--downmix-mono", "--downmix-stereo", NULL};
static const char *const value_opts[] = {"--format", "--level", "--threads", "--rate", "--bits", "--bitrate", "--comp",
                                         "--framesize", "--quality", "--expect-loss", "--padding", "--serial", "--search",
                                         "-T", "--tag", "--tag-from-file", "--picture", "--output-dir", "--cuesheet",
                                         NULL};

/* How many arguments option a takes, 0 or 1 (v: the next argument or NULL), or -1 if a
   is not an option. */
static int option_args(const char *a, const char *v) {
   int k;
   if (strcmp(a, "--padding") == 0) return v && *v && strspn(v, "0123456789") == strlen(v);
   for (k = 0; flag_opts[k]; k++)
      if (strcmp(a, flag_opts[k]) == 0) return 0;
   for (k = 0; value_opts[k]; k++)
      if (strcmp(a, value_opts[k]) == 0) return 1;
   return -1;
}

/* Splits argv into the options with their values (optv, *nopt entries) and the paths, in
   any order. "--" ends the options; "-" is a path. "--name=value" is split at its first '='
   (in argv itself). Returns the number of paths, or -1 after an error message. */
static int split_args(int argc, char **argv, const char **optv, int *nopt, const char **path) {
   int i, k, n = 0, only_paths = 0;
   *nopt = 0;
   for (i = 1; i < argc; i++) {
      char *a = argv[i], *eq = a[0] == '-' && a[1] == '-' ? strchr(a, '=') : NULL;
      if (only_paths || a[0] != '-' || a[1] == 0) {
         path[n++] = a;
      } else if (strcmp(a, "--") == 0) {
         only_paths = 1;
      } else if (eq) {
         *eq = 0;
         if ((k = option_args(a, eq+1)) < 0 || (k == 0 && strcmp(a, "--padding") != 0)) {
            eprintf(k < 0 ? "Error: unknown option %s (see flapus --help)\n" : "Error: %s takes no value\n", a);
            return -1;
         }
         if (k == 0) {
            eprintf("Error: invalid value for --padding: %s (0 to %d)\n", eq+1, 0xFFFFFF);
            return -1;
         }
         optv[(*nopt)++] = a;
         optv[(*nopt)++] = eq+1;
      } else if ((k = option_args(a, i+1 < argc ? argv[i+1] : NULL)) < 0) {
         eprintf("Error: unknown option %s (see flapus --help)\n", a);
         return -1;
      } else if (k && i+1 == argc) {
         eprintf("Error: %s needs a value\n", a);
         return -1;
      } else {
         optv[(*nopt)++] = a;
         if (k) optv[(*nopt)++] = argv[++i];
      }
   }
   return n;
}

/* Detected format of the input file (FL_FORMAT_* or FL_ERR_*), searched as opt->search
   says; *ogg: in an Ogg container, *at: where the stream starts. */
static int input_format(const char *path, const fl_options *opt, int *ogg, long long *at) {
   fl_inbuf in;
   int fmt;
   *ogg = 0;
   *at = 0;
   if ((fmt = fl_inbuf_open(&in, path)) != FL_OK) return fmt;
   fmt = fl_detect_format(&in, (fl_i64)opt->search<<10);
   *ogg = in.len-in.pos >= 4 && memcmp(in.buf+in.pos, "OggS", 4) == 0;
   *at = fl_inbuf_tell(&in);
   fl_inbuf_close(&in);
   return fmt;
}

/* 1 if the input file has float samples (stdin cannot be opened a second time). */
static int float_input(const char *path, const fl_options *opt) {
   fl_options o = *opt;
   fl_reader *r;
   fl_info info;
   int err;
   if (fl_is_std(path)) return 0;
   o.progress = NULL;
   if (!(r = fl_reader_open(path, &o, &err))) return 0;
   fl_reader_info(r, &info);
   fl_reader_close(r);
   return info.is_float;
}

/* Parses a whole number in [lo, hi]. */
static int get_int(const char *opt, const char *s, long lo, long hi, int *out) {
   char *end;
   long v = strtol(s, &end, 10);
   if (end == s || *end || v < lo || v > hi) {
      eprintf("Error: invalid value for %s: %s (%ld to %ld)\n", opt, s, lo, hi);
      return 0;
   }
   *out = (int)v;
   return 1;
}

/* Parses a number in [lo, hi]. */
static int get_num(const char *opt, const char *s, double lo, double hi, double *out) {
   char *end;
   double v = strtod(s, &end);
   if (end == s || *end || !(v >= lo && v <= hi)) {
      eprintf("Error: invalid value for %s: %s (%.10g to %.10g)\n", opt, s, lo, hi);
      return 0;
   }
   *out = v;
   return 1;
}

/* 1 if s (n bytes) is valid UTF-8. */
static int is_utf8(const unsigned char *s, size_t n) {
   size_t i = 0, k;
   while (i < n) {
      unsigned c = s[i], more = c < 0x80 ? 0 : c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : 4;
      fl_u32 v = c&(0x3F>>more);
      if (more == 4 || i+more >= n+(more == 0)) return 0;
      for (k = 1; k <= more; k++) {
         if ((s[i+k]&0xC0) != 0x80) return 0;
         v = v<<6|(s[i+k]&0x3F);
      }
      /* overlong, surrogate or above U+10FFFF */
      if ((more == 2 && (v < 0x800 || (v >= 0xD800 && v < 0xE000))) || (more == 3 && (v < 0x10000 || v > 0x10FFFF))) return 0;
      i += more+1;
   }
   return 1;
}

/* s (n bytes, no zero byte) as a new UTF-8 string: unchanged if it is UTF-8 (without a
   byte order mark), else from the ANSI code page (Windows) or Latin-1. NULL if out of memory. */
static char *to_utf8(const char *s, size_t n) {
   char *u;
   if (n >= 3 && memcmp(s, "\xEF\xBB\xBF", 3) == 0) {
      s += 3;
      n -= 3;
   }
   if (is_utf8((const unsigned char*)s, n)) {
      if ((u = (char*)malloc(n+1))) {
         memcpy(u, s, n);
         u[n] = 0;
      }
      return u;
   }
#ifdef _WIN32
   {
      int wn = MultiByteToWideChar(CP_ACP, 0, s, (int)n, NULL, 0), un;
      wchar_t *w = (wchar_t*)malloc(sizeof(wchar_t)*(wn+1));
      if (!w) return NULL;
      MultiByteToWideChar(CP_ACP, 0, s, (int)n, w, wn);
      un = WideCharToMultiByte(CP_UTF8, 0, w, wn, NULL, 0, NULL, NULL);
      if ((u = (char*)malloc(un+1))) {
         WideCharToMultiByte(CP_UTF8, 0, w, wn, u, un, NULL, NULL);
         u[un] = 0;
      }
      free(w);
      return u;
   }
#else
   {
      size_t i, k = 0;
      if (!(u = (char*)malloc(2*n+1))) return NULL;
      for (i = 0; i < n; i++) {
         unsigned char c = (unsigned char)s[i];
         if (c < 0x80) u[k++] = (char)c;
         else {
            u[k++] = (char)(0xC0|c>>6);
            u[k++] = (char)(0x80|(c&0x3F));
         }
      }
      u[k] = 0;
      return u;
   }
#endif
}

/* Reads the file at path (at most max bytes) into memory: returns it with a zero byte
   after it and its length in *len, or NULL after an error message. */
static unsigned char *read_file(const char *path, size_t max, size_t *len, const char *what) {
   FILE *f = fl_is_std(path) ? NULL : fl_fopen(path, "rb");
   unsigned char *b = NULL, *nb = NULL;
   size_t cap = 0, n = 0, r = 1;
   if (!f) {
      eprintf("Error: cannot open the %s %s\n", what, path);
      return NULL;
   }
   while (r > 0 && n <= max) {
      if (n == cap) {
         cap = cap ? 2*cap : 65536;
         if (!(nb = (unsigned char*)realloc(b, cap+1))) break;
         b = nb;
      }
      n += r = fread(b+n, 1, cap-n, f);
   }
   if (!nb) eprintf("Error: out of memory\n");
   else if (ferror(f)) eprintf("Error: cannot read the %s %s\n", what, path);
   else if (n > max) eprintf("Error: the %s %s is too large (at most %lu bytes)\n", what, path, (unsigned long)max);
   else {
      fclose(f);
      b[n] = 0;
      *len = n;
      return b;
   }
   fclose(f);
   free(b);
   return NULL;
}

/* -T NAME=VALUE: the tag in UTF-8 (a new string), or NULL after an error message. */
static char *make_tag(const char *opt, const char *v) {
   char *t;
   if (!fl_tag_valid(v)) {
      eprintf("Error: invalid value for %s: %s (NAME=VALUE; the name in ASCII without '=')\n", opt, v);
      return NULL;
   }
   if (!(t = to_utf8(v, strlen(v)))) eprintf("Error: out of memory\n");
   return t;
}

/* --tag-from-file NAME=FILE: "NAME=" and the contents of FILE, or NULL after an error message. */
static char *tag_from_file(const char *v) {
   size_t name, n;
   unsigned char *b;
   char *u, *t = NULL;
   if (!fl_tag_valid(v)) {
      eprintf("Error: invalid value for --tag-from-file: %s (NAME=FILE)\n", v);
      return NULL;
   }
   name = strcspn(v, "=")+1;
   if (!(b = read_file(v+name, 0xFFFFFF, &n, "tag file"))) return NULL;
   if (strlen((const char*)b) != n) eprintf("Error: the tag file %s contains a zero byte\n", v+name);
   else if (!(u = to_utf8((const char*)b, n))) eprintf("Error: out of memory\n");
   else {
      if ((t = (char*)malloc(name+strlen(u)+1))) {
         memcpy(t, v, name);
         strcpy(t+name, u);
      } else eprintf("Error: out of memory\n");
      free(u);
   }
   free(b);
   return t;
}

static fl_u32 get_be32(const unsigned char *p) { return (fl_u32)p[0]<<24|(fl_u32)p[1]<<16|(fl_u32)p[2]<<8|p[3]; }
static void put_be32(unsigned char *p, fl_u32 v) { p[0] = (unsigned char)(v>>24); p[1] = (unsigned char)(v>>16); p[2] = (unsigned char)(v>>8); p[3] = (unsigned char)v; }

/* Width, height, depth and colors of a PNG, JPEG or GIF picture, as flac reads them.
   Returns 0 if they cannot be read. */
static int picture_size(const char *mime, const unsigned char *p, size_t n, fl_u32 *dim) {
   size_t i;
   if (strcmp(mime, "image/png") == 0) {
      int palette = 0;
      for (i = 8; n >= 8 && i+12 < n; ) {
         fl_u32 len = get_be32(p+i);
         if (len > n-i-12) return 0;
         if (memcmp(p+i+4, "IHDR", 4) == 0 && len == 13) {
            static const int samples[7] = {1, 0, 3, 0, 2, 0, 4};
            dim[0] = get_be32(p+i+8);
            dim[1] = get_be32(p+i+12);
            if (p[i+17] == 3) {
               /* palette: 8 bits per sample, colors from PLTE */
               dim[2] = 24;
               palette = 1;
            } else {
               dim[2] = p[i+17] < 7 ? p[i+16]*samples[p[i+17]] : 0;
               dim[3] = 0;
               return 1;
            }
         } else if (palette && memcmp(p+i+4, "PLTE", 4) == 0) {
            dim[3] = len/3;
            return 1;
         }
         i += 12+len;
      }
   } else if (strcmp(mime, "image/jpeg") == 0) {
      for (i = 2; n >= 2 && i < n; ) {
         size_t len;
         while (i < n && p[i] != 0xFF) i++;
         while (i < n && p[i] == 0xFF) i++;
         if (i+2 >= n || p[i] == 0xDA || p[i] == 0xD9) return 0;
         len = (size_t)p[i+1]<<8|p[i+2];
         if (memchr("\xC0\xC1\xC2\xC3\xC5\xC6\xC7\xC9\xCA\xCB\xCD\xCE\xCF", p[i], 13)) {
            /* start of frame */
            if (len < 8 || len > n-i-1) return 0;
            dim[0] = (fl_u32)p[i+6]<<8|p[i+7];
            dim[1] = (fl_u32)p[i+4]<<8|p[i+5];
            dim[2] = (fl_u32)p[i+3]*p[i+8];
            dim[3] = 0;
            return 1;
         }
         if (len < 2 || len > n-i-1) return 0;
         i += 1+len;
      }
   } else if (strcmp(mime, "image/gif") == 0 && n >= 14) {
      dim[0] = p[6]|p[7]<<8;
      dim[1] = p[8]|p[9]<<8;
      dim[2] = 24;
      dim[3] = 1u<<((p[10]&7)+1);
      return 1;
   }
   return 0;
}

/* --picture SPEC, as with flac: FILE, or TYPE|MIME|DESCRIPTION|WIDTHxHEIGHTxDEPTH[/COLORS]|FILE
   (MIME "-->": FILE is a URL). Returns the METADATA_BLOCK_PICTURE tag, or NULL after an
   error message. */
static char *picture_tag(const char *spec) {
   const char *f[5], *mime;
   size_t flen[5], n = 0, i, mlen;
   fl_u32 type = 3, dim[4] = {0, 0, 0, 0};
   unsigned char *data = NULL, *blk = NULL;
   char *b64 = NULL, *t = NULL, mbuf[64];
   int k;
   for (k = 0, f[0] = spec; k < 4 && strchr(f[k], '|'); k++) {
      flen[k] = strcspn(f[k], "|");
      f[k+1] = f[k]+flen[k]+1;
   }
   if (k != 0 && k != 4) {
      eprintf("Error: invalid value for --picture: %s (FILE or TYPE|MIME|DESCRIPTION|WxHxDEPTH[/COLORS]|FILE)\n", spec);
      return NULL;
   }
   if (k == 4) {
      if (flen[0]) {
         char *end;
         unsigned long v = strtoul(f[0], &end, 10);
         if (end != f[0]+flen[0] || v > 20 || f[0][0] < '0' || f[0][0] > '9') {
            eprintf("Error: invalid picture type in --picture: %.*s (0 to 20)\n", (int)flen[0], f[0]);
            return NULL;
         }
         type = (fl_u32)v;
      }
      if (flen[3]) {
         /* WIDTHxHEIGHTxDEPTH[/COLORS] */
         const char *p = f[3];
         int part;
         for (part = 0; part < 4 && p < f[3]+flen[3]; part++) {
            char *end;
            dim[part] = (fl_u32)strtoul(p, &end, 10);
            if (end == p || (part < 2 && *end != 'x') || (part == 2 && end != f[3]+flen[3] && *end != '/')) break;
            p = end+1;
         }
         if (p != f[3]+flen[3]+1 || part < 3) {
            eprintf("Error: invalid picture size in --picture: %.*s (WIDTHxHEIGHTxDEPTH[/COLORS])\n", (int)flen[3], f[3]);
            return NULL;
         }
      }
   }
   mime = k == 4 && flen[1] ? f[1] : "";
   mlen = k == 4 ? flen[1] : 0;
   if (mlen == 3 && memcmp(mime, "-->", 3) == 0) {
      n = strlen(f[k]);
      if (!(data = (unsigned char*)malloc(n+1))) goto oom;
      memcpy(data, f[k], n+1);
   } else if (!(data = read_file(f[k], 0xFFFFFF, &n, "picture"))) {
      return NULL;
   }
   if (!mlen) {
      mime = n >= 8 && memcmp(data, "\x89PNG\r\n\x1a\n", 8) == 0 ? "image/png" :
             n >= 6 && (memcmp(data, "GIF87a", 6) == 0 || memcmp(data, "GIF89a", 6) == 0) ? "image/gif" :
             n >= 2 && memcmp(data, "\xFF\xD8", 2) == 0 ? "image/jpeg" : NULL;
      if (!mime) {
         eprintf("Error: unknown picture format of %s; give the MIME type in --picture\n", f[k]);
         goto done;
      }
      mlen = strlen(mime);
   }
   if (mlen >= sizeof(mbuf)) {
      eprintf("Error: the MIME type in --picture is too long\n");
      goto done;
   }
   memcpy(mbuf, mime, mlen);
   mbuf[mlen] = 0;
   if ((!dim[0] || !dim[1] || !dim[2]) && (strcmp(mbuf, "-->") == 0 || !picture_size(mbuf, data, n, dim))) {
      eprintf("Error: cannot read the size of the picture %s; give it in --picture\n", f[k]);
      goto done;
   }
   if (type == 1 && (dim[0] != 32 || dim[1] != 32 || (strcmp(mbuf, "image/png") != 0 && strcmp(mbuf, "-->") != 0))) {
      eprintf("Error: a picture of type 1 (file icon) must be a 32x32 PNG\n");
      goto done;
   }
   {
      /* the PICTURE block: type, MIME, description, size, data */
      size_t dlen = k == 4 ? flen[2] : 0, len = 32+mlen+dlen+n;
      unsigned char *q;
      if (len > 0xFFFFFF) {
         eprintf("Error: the picture %s is too large for a FLAC metadata block (16 MB)\n", f[k]);
         goto done;
      }
      if (!(q = blk = (unsigned char*)malloc(len))) goto oom;
      put_be32(q, type);
      put_be32(q+4, (fl_u32)mlen);
      memcpy(q+8, mbuf, mlen);
      q += 8+mlen;
      put_be32(q, (fl_u32)dlen);
      if (dlen) memcpy(q+4, f[2], dlen);
      q += 4+dlen;
      for (i = 0; i < 4; i++) put_be32(q+4*i, dim[i]);
      put_be32(q+16, (fl_u32)n);
      memcpy(q+20, data, n);
      if (!(b64 = fl_base64_encode(blk, (int)len)) || !(t = (char*)malloc(strlen(b64)+24))) goto oom;
      strcpy(t, "METADATA_BLOCK_PICTURE=");
      strcat(t, b64);
   }
   goto done;
oom:
   eprintf("Error: out of memory\n");
done:
   free(data);
   free(blk);
   free(b64);
   return t;
}

typedef struct {
   int silent, force, delete_input, padding_on, many, test;
   const char *out_dir, *cue_path;
} cli_settings;

/* --cuesheet: checks the cue sheet against the input as the FLAC encoder will, for a message
   with the line. Returns 0, or 1 after an error message. */
static int check_cuesheet(const char *in_path, const fl_options *opt, const char *cue_path) {
   fl_reader *r;
   fl_info info;
   unsigned char *blk;
   const char *why;
   int err, len, line, ogg;
   long long at;
   if (fl_is_std(in_path)) return 0;  /* stdin can be read only once: the encoder checks it */
   if (input_format(in_path, opt, &ogg, &at) == FL_FORMAT_OPUS) {
      eprintf("Error: --cuesheet needs WAV or FLAC input (the length of Opus is not exact)\n");
      return 1;
   }
   if (!(r = fl_reader_open(in_path, opt, &err))) {
      eprintf("Error: %s: %s\n", in_path, fl_error_text(err));
      return 1;
   }
   fl_reader_info(r, &info);
   fl_reader_close(r);
   if (info.frames <= 0) {
      eprintf("Error: --cuesheet needs an input whose length is known\n");
      return 1;
   }
   err = fl_cuesheet_block(opt->cuesheet, info.rate, fl_cue_is_cd(info.channels, opt->bits ? opt->bits : info.bits, info.rate),
                           info.frames, &blk, &len, &line, &why);
   if (err == FL_OK) free(blk);
   else if (why) eprintf("Error: cue sheet %s, line %d: %s\n", cue_path, line, why);
   else eprintf("Error: %s\n", fl_error_text(err));
   return err != FL_OK;
}

/* Converts in_path to out_path (NULL: onto the input itself, FLAC to FLAC or Opus to Opus).
   Returns 0, or 1 after an error message. */
static int convert_one(const char *in_path, const char *out_path, fl_options opt, cli_settings c) {
   progress_state ps;
   int ret, to_stdout, in_place;
   long made = 0;
   size_t bad;
   if (!out_path) {
      /* no output: FLAC to FLAC or Opus to Opus onto the input itself */
      int ogg = 0, fmt;
      long long at;
      if (fl_is_std(in_path)) {
         eprintf("Error: stdin input needs an output (- for stdout, with --format)\n");
         return 1;
      }
      if ((fmt = input_format(in_path, &opt, &ogg, &at)) == FL_FORMAT_WAV) {
         eprintf("Error: WAV input needs an output file\n");
         return 1;
      }
      if (fmt < 0) {
         eprintf("Error: %s\n", fl_error_text(fmt));
         return 1;
      }
      if (fmt == FL_FORMAT_FLAC && ogg) {
         eprintf("Error: Ogg FLAC input needs an output file (flapus writes native FLAC)\n");
         return 1;
      }
      if (opt.format && opt.format != fmt) {
         eprintf("Error: without an output file, --format must be the input's format\n");
         return 1;
      }
      opt.format = fmt;
      out_path = in_path;
      c.force = 1;  /* the existing output is the input itself */
   }
   if (c.padding_on) opt.padding = (opt.format ? opt.format : fl_format_from_name(out_path)) == FL_FORMAT_OPUS ? 512 : 8192;
   to_stdout = strcmp(out_path, "-") == 0;
   if (to_stdout && !opt.format) {
      eprintf("Error: output to stdout needs --format\n");
      return 1;
   }
   if (opt.cuesheet) {
      if ((opt.format ? opt.format : fl_format_from_name(out_path)) != FL_FORMAT_FLAC) {
         eprintf("Error: --cuesheet is for FLAC output\n");
         return 1;
      }
      if (check_cuesheet(in_path, &opt, c.cue_path)) return 1;
   }
   if (c.delete_input && strcmp(in_path, "-") == 0) {
      eprintf("Error: --delete-input-file needs an input file\n");
      return 1;
   }
   if (!to_stdout && !c.force && fl_file_exists(out_path) && !fl_is_device(out_path)) {
      eprintf("Error: %s exists (use -f to overwrite it)\n", out_path);
      return 1;
   }
   in_place = fl_same_file(in_path, out_path);
   if (in_place) {
      /* a stream inside another file (an exe) would replace the whole file */
      int ogg;
      long long at;
      if (input_format(in_path, &opt, &ogg, &at) >= 0 && at > 0) {
         eprintf("Error: the stream starts %lld bytes into %s, so it needs another output file\n", at, in_path);
         return 1;
      }
   }
   if (c.delete_input && in_place) {
      eprintf("Error: --delete-input-file would delete the output, which is the same file\n");
      return 1;
   }
   if (!to_stdout && !fl_is_device(out_path) && (made = fl_make_dirs(out_path, &bad)) < 0) {
      eprintf(made == -2 ? "Error: %.*s is a file, not a folder\n" : "Error: cannot create the folder %.*s\n", (int)bad, out_path);
      return 1;
   }
   memset(&ps, 0, sizeof(ps));
   ps.name = strcmp(in_path, "-") == 0 ? "stdin" : in_path;
   ps.ratio = -1;
   if (!c.silent) {
      opt.progress = progress;
      opt.progress_user = &ps;
   }
   ret = fl_convert_file(in_path, out_path, &opt);
   if (ret != FL_OK && (ret != FL_ERR_CHECKSUM || in_place) && made > 0) fl_remove_dirs(out_path, (size_t)made);
   if (!c.silent) {
      if (ret == FL_OK && ps.ratio >= 0 && !to_stdout)
         eprintf("\r%s: wrote %lld bytes, ratio=%.3f   \n", ps.name, (long long)fl_file_size(out_path), ps.ratio);
      else if (ret == FL_OK && ps.ratio >= 0) eprintf("\r%s: done, ratio=%.3f   \n", ps.name, ps.ratio);
      else if (ret == FL_OK) eprintf("\r%s: done              \n", ps.name);
      else if (ps.shown) eprintf("\n");
   }
   if (ret != FL_OK) {
      int flac_out = (opt.format ? opt.format : fl_format_from_name(out_path)) == FL_FORMAT_FLAC;
      eprintf("Error: %s%s%s\n", c.many ? in_path : "", c.many ? ": " : "", fl_error_text(ret),
              ret == FL_ERR_TOO_LARGE ? "; --remove-tags or --discard-foreign-metadata leaves them out" :
              ret == FL_ERR_UNSUPPORTED && flac_out && opt.as_float ? "; FLAC holds integer samples, so --float is for WAV output" :
              ret == FL_ERR_UNSUPPORTED && flac_out && !opt.bits && float_input(in_path, &opt) ?
                 "; FLAC holds integer samples, so float input needs --bits 16, 24 or 32" :
              ret != FL_ERR_CHECKSUM ? "" : in_place ? " (the input file was left unchanged)" : " (output written anyway)");
      return 1;
   }
   /* only after success, like flac --delete-input-file */
   if (c.delete_input && fl_remove(in_path) != 0) {
      eprintf("Error: cannot delete %s\n", in_path);
      return 1;
   }
   return 0;
}

/* -t: decodes each of the n inputs without output. Returns 0, or 1 if one is damaged or
   cannot be read. */
static int test_all(const char **path, int n, const fl_options *opt, cli_settings c) {
   int i, ret, failed = 0;
   for (i = 0; i < n; i++) {
      fl_options o = *opt;
      progress_state ps;
      memset(&ps, 0, sizeof(ps));
      ps.name = strcmp(path[i], "-") == 0 ? "stdin" : path[i];
      ps.ratio = -1;
      if (!c.silent) {
         o.progress = progress;
         o.progress_user = &ps;
      }
      if ((ret = fl_test_file(path[i], &o)) == FL_OK) {
         if (!c.silent) eprintf("\r%s: ok              \n", ps.name);
      } else {
         if (!c.silent && ps.shown) eprintf("\n");
         eprintf("Error: %s: %s\n", ps.name, fl_error_text(ret));
         failed = 1;
      }
   }
   return failed;
}

/* dir and the file name of in, with the extension of fmt instead of its own (a new string,
   NULL if out of memory). */
static char *output_name(const char *dir, const char *in, int fmt) {
   const char *base = in, *dot = NULL, *p, *ext = fmt == FL_FORMAT_WAV ? ".wav" : fmt == FL_FORMAT_FLAC ? ".flac" : ".opus";
   size_t d = strlen(dir), b;
   char *o;
   for (p = in; *p; p++)
#ifdef _WIN32
      if (fl_is_sep(*p) || *p == ':') base = p+1;
#else
      if (fl_is_sep(*p)) base = p+1;
#endif
   for (p = base; *p; p++)
      if (*p == '.' && p > base) dot = p;
   b = dot ? (size_t)(dot-base) : strlen(base);
   if (!(o = (char*)malloc(d+b+strlen(ext)+2))) return NULL;
   memcpy(o, dir, d);
#ifdef _WIN32
   if (d && !fl_is_sep(dir[d-1]) && dir[d-1] != ':') o[d++] = '\\';
#else
   if (d && !fl_is_sep(dir[d-1])) o[d++] = '/';
#endif
   memcpy(o+d, base, b);
   strcpy(o+d+b, ext);
   return o;
}

/* --output-dir: converts each of the n inputs into c.out_dir. Returns 0, or 1 if one failed
   (the others are converted all the same). */
static int convert_all(const char **path, int n, const fl_options *opt, cli_settings c) {
   char **done = (char**)calloc(n, sizeof(char*));
   int i, j, ndone = 0, failed = 0;
   if (!done) {
      eprintf("Error: out of memory\n");
      return 1;
   }
   for (i = 0; i < n; i++) {
      fl_options o = *opt;
      char *out;
      int ogg, fmt;
      long long at;
      if (fl_is_std(path[i])) {
         eprintf("Error: --output-dir needs input files, not stdin\n");
         failed = 1;
         continue;
      }
      if ((fmt = input_format(path[i], &o, &ogg, &at)) < 0) {
         eprintf("Error: %s: %s\n", path[i], fl_error_text(fmt));
         failed = 1;
         continue;
      }
      if (!o.format && fmt == FL_FORMAT_WAV) {
         eprintf("Error: %s: WAV input needs --format with --output-dir\n", path[i]);
         failed = 1;
         continue;
      }
      if (!o.format) o.format = fmt;
      if (!(out = output_name(c.out_dir, path[i], o.format))) {
         eprintf("Error: out of memory\n");
         failed = 1;
         break;
      }
      for (j = 0; j < ndone && strcmp(done[j], out) != 0; j++);
      if (j < ndone) {
         eprintf("Error: %s: another input was already written to %s\n", path[i], out);
         free(out);
         failed = 1;
         continue;
      }
      done[ndone++] = out;
      if (convert_one(path[i], out, o, c)) failed = 1;
   }
   while (ndone > 0) free(done[--ndone]);
   free(done);
   return failed;
}

static int run(int argc, char **argv) {
   fl_options opt;
   static char opts[256];
   cli_settings c;
   int i, paths, last;
   const char **path, **optv, **tags;
   double d;
   if (argc < 2) {
      usage(stderr);
      return 1;
   }
   if (!(optv = (const char**)malloc(sizeof(*optv)*argc)) || !(tags = (const char**)malloc(sizeof(*tags)*argc)) ||
       !(path = (const char**)malloc(sizeof(*path)*argc)) || (paths = split_args(argc, argv, optv, &last, path)) < 0) return 1;
   memset(&c, 0, sizeof(c));
   fl_options_init(&opt);
   opt.tags = tags;
   opt.keep_time = 1;  /* like flac */
   opt.threads = 0;  /* the command line tool uses every CPU (the library default is 1) */
   for (i = 0; i < last; i++) {
      const char *a = optv[i], *v = i+1 < last ? optv[i+1] : NULL;
      int ok = 1, takes = 1;
      if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
         usage(stdout);
         return 0;
      } else if (strcmp(a, "-v") == 0 || strcmp(a, "--version") == 0) {
         version();
         return 0;
      } else if (strcmp(a, "-s") == 0 || strcmp(a, "--silent") == 0) {
         c.silent = 1;
         takes = 0;
      } else if (strcmp(a, "-t") == 0 || strcmp(a, "--test") == 0) {
         c.test = 1;
         takes = 0;
      } else if (strcmp(a, "-f") == 0 || strcmp(a, "--force") == 0) {
         c.force = 1;
         takes = 0;
      } else if (strcmp(a, "--delete-input-file") == 0) {
         c.delete_input = 1;
         takes = 0;
      } else if (strcmp(a, "--lax") == 0) {
         opt.flac_lax = 1;
         takes = 0;
      } else if (strcmp(a, "--no-seektable") == 0) {
         opt.flac_seektable = 0;
         takes = 0;
      } else if (strcmp(a, "-V") == 0 || strcmp(a, "--verify") == 0) {
         opt.flac_verify = 1;
         takes = 0;
      } else if (strcmp(a, "--no-timestamp") == 0) {
         opt.keep_time = 0;
         takes = 0;
      } else if (strcmp(a, "--remove-tags") == 0) {
         opt.remove_tags = 1;
         takes = 0;
      } else if (strcmp(a, "--discard-foreign-metadata") == 0) {
         opt.discard_foreign = 1;
         takes = 0;
      } else if (strcmp(a, "--padding") == 0 && (!v || !*v || strspn(v, "0123456789") != strlen(v))) {
         c.padding_on = 1;  /* without a number: the standard size */
         takes = 0;
      } else if (strcmp(a, "--no-dither") == 0) {
         opt.dither = 0;
         takes = 0;
      } else if (strcmp(a, "--float") == 0) {
         opt.as_float = 1;
         takes = 0;
      } else if (strcmp(a, "--vbr") == 0 || strcmp(a, "--cvbr") == 0 || strcmp(a, "--hard-cbr") == 0) {
         opt.vbr = a[2] != 'h';
         opt.cvbr = a[2] == 'c';
         note(opts, sizeof(opts), a, NULL);
         takes = 0;
      } else if (strcmp(a, "--music") == 0 || strcmp(a, "--speech") == 0) {
         opt.signal = a[2] == 'm' ? 1 : 2;
         note(opts, sizeof(opts), a, NULL);
         takes = 0;
      } else if (strcmp(a, "--no-phase-inv") == 0) {
         opt.no_phase_inv = 1;
         note(opts, sizeof(opts), a, NULL);
         takes = 0;
      } else if (strcmp(a, "--downmix-mono") == 0 || strcmp(a, "--downmix-stereo") == 0) {
         opt.downmix = a[10] == 'm' ? 1 : 2;
         note(opts, sizeof(opts), a, NULL);
         takes = 0;
      } else if (option_args(a, v) != 1) {
         eprintf("Error: unknown option %s (see flapus --help)\n", a);
         return 1;
      } else if (!v) {
         eprintf("Error: %s needs a value\n", a);
         return 1;
      } else if (strcmp(a, "--format") == 0) {
         if (strcmp(v, "wav") == 0) opt.format = FL_FORMAT_WAV;
         else if (strcmp(v, "flac") == 0) opt.format = FL_FORMAT_FLAC;
         else if (strcmp(v, "opus") == 0) opt.format = FL_FORMAT_OPUS;
         else {
            eprintf("Error: invalid value for --format: %s (wav, flac or opus)\n", v);
            ok = 0;
         }
      } else if (strcmp(a, "--level") == 0) {
         ok = get_int(a, v, 0, 8, &opt.flac_level);
      } else if (strcmp(a, "--threads") == 0) {
         ok = get_int(a, v, 0, 64, &opt.threads);
      } else if (strcmp(a, "--rate") == 0) {
         ok = get_int(a, v, 8000, 192000, &opt.rate);
      } else if (strcmp(a, "--bits") == 0) {
         if ((ok = get_int(a, v, 16, 32, &opt.bits)) && opt.bits != 16 && opt.bits != 24 && opt.bits != 32) {
            eprintf("Error: --bits must be 16, 24 or 32\n");
            ok = 0;
         }
      } else if (strcmp(a, "--bitrate") == 0) {
         if ((ok = get_num(a, v, 0.5, 255*1024, &d))) opt.bitrate = (int)(d*1000);
      } else if (strcmp(a, "--comp") == 0) {
         ok = get_int(a, v, 0, 10, &opt.complexity);
      } else if (strcmp(a, "--framesize") == 0) {
         static const double sizes[9] = {2.5, 5, 10, 20, 40, 60, 80, 100, 120};
         int k;
         if ((ok = get_num(a, v, 2.5, 120, &d))) {
            for (k = 0; k < 9 && d != sizes[k]; k++);
            if (k == 9) {
               eprintf("Error: --framesize must be 2.5, 5, 10, 20, 40, 60, 80, 100 or 120\n");
               ok = 0;
            }
            opt.frame_ms_x10 = (int)(d*10+.5);
         }
      } else if (strcmp(a, "--quality") == 0) {
         ok = get_num(a, v, 0, 10, &opt.quality);
      } else if (strcmp(a, "--expect-loss") == 0) {
         ok = get_int(a, v, 0, 100, &opt.expect_loss);
      } else if (strcmp(a, "--padding") == 0) {
         ok = get_int(a, v, 0, 0xFFFFFF, &opt.padding);
         c.padding_on = 0;  /* the last --padding counts */
      } else if (strcmp(a, "--output-dir") == 0) {
         c.out_dir = v;
      } else if (strcmp(a, "--cuesheet") == 0) {
         size_t n;
         unsigned char *b = read_file(v, 1<<20, &n, "cue sheet");
         if ((ok = b != NULL) && strlen((const char*)b) != n) {
            eprintf("Error: the cue sheet %s contains a zero byte\n", v);
            ok = 0;
         }
         opt.cuesheet = (const char*)b;
         c.cue_path = v;
      } else if (strcmp(a, "--search") == 0) {
         ok = get_int(a, v, 0, 1<<30, &opt.search);
      } else if (strcmp(a, "--serial") == 0) {
         if ((ok = get_num(a, v, 0, 4294967295.0, &d)) && d != floor(d)) {
            eprintf("Error: --serial must be a whole number\n");
            ok = 0;
         }
         opt.serialno = (long long)d;
      } else if (strcmp(a, "-T") == 0 || strcmp(a, "--tag") == 0 || strcmp(a, "--tag-from-file") == 0 ||
                 strcmp(a, "--picture") == 0) {
         char *t = strcmp(a, "--picture") == 0 ? picture_tag(v) : strcmp(a, "--tag-from-file") == 0 ? tag_from_file(v) :
                   make_tag(a, v);
         if (t) tags[opt.ntags++] = t;
         ok = t != NULL;
      }
      if (!ok) return 1;
      if (takes) {
         /* as in opusenc, only options that shape the encoding */
         if (strcmp(a, "--level") != 0 && strcmp(a, "--threads") != 0 && strcmp(a, "--rate") != 0 &&
             strcmp(a, "--bits") != 0 && strcmp(a, "--format") != 0 && strcmp(a, "--padding") != 0 &&
             strcmp(a, "--serial") != 0 && strcmp(a, "--search") != 0 && strcmp(a, "-T") != 0 &&
             strcmp(a, "--tag") != 0 && strcmp(a, "--tag-from-file") != 0 && strcmp(a, "--picture") != 0 &&
             strcmp(a, "--output-dir") != 0 && strcmp(a, "--cuesheet") != 0)
            note(opts, sizeof(opts), a, v);
         i++;
      }
   }
   if (paths == 0) {
      eprintf("Error: no input file (see flapus --help)\n");
      return 1;
   }
   if (opt.bitrate > 0 && opt.quality >= 0) {
      eprintf("Error: --bitrate and --quality cannot be combined\n");
      return 1;
   }
   opt.comment_options = opts[0] ? opts : NULL;
   if (c.test && c.out_dir) {
      eprintf("Error: -t writes no output, so --output-dir does not go with it\n");
      return 1;
   }
   if (c.test) return test_all(path, paths, &opt, c);
   if (opt.cuesheet && paths > 1 && c.out_dir) {
      eprintf("Error: --cuesheet goes with one input only\n");
      return 1;
   }
   if (c.out_dir) {
      c.many = paths > 1;
      return convert_all(path, paths, &opt, c);
   }
   if (paths > 2) {
      eprintf("Error: more than two file names: %s (several inputs need --output-dir)\n", path[2]);
      return 1;
   }
   return convert_one(path[0], paths == 2 ? path[1] : NULL, opt, c);
}

#ifdef _WIN32
/* argv as UTF-8 from the UTF-16 arguments (NULL if out of memory). flapus opens UTF-8 paths
   with _wfopen, so file names outside the ANSI code page work. */
static char **utf8_args(int argc, wchar_t **w) {
   char **a = (char**)calloc(argc+1, sizeof(char*));
   int i, n;
   for (i = 0; a && i < argc; i++) {
      n = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, NULL, 0, NULL, NULL);
      if (n <= 0 || !(a[i] = (char*)malloc(n))) return NULL;
      WideCharToMultiByte(CP_UTF8, 0, w[i], -1, a[i], n, NULL, NULL);
   }
   return a;
}
#endif

#ifdef _MSC_VER
int wmain(int argc, wchar_t **wargv) {
   char **argv = utf8_args(argc, wargv);
   if (!argv) {
      eprintf("Error: out of memory\n");
      return 1;
   }
   return run(argc, argv);
}
#elif defined(_WIN32)
/* MinGW: the UTF-16 arguments from msvcrt.dll's __wgetmainargs, looked up at run time so
   that nothing is imported; without it (another C library), the ANSI argv. */
int main(int argc, char **argv) {
   typedef int (__cdecl *wgetmainargs_fn)(int*, wchar_t***, wchar_t***, int, int*);
   HMODULE crt = GetModuleHandleA("msvcrt.dll");
   wgetmainargs_fn get = crt ? (wgetmainargs_fn)(void (*)(void))GetProcAddress(crt, "__wgetmainargs") : NULL;
   wchar_t **wargv, **wenv;
   int wargc, newmode = 0;
   char **u;
   if (get && get(&wargc, &wargv, &wenv, 0, &newmode) == 0 && wargc == argc && (u = utf8_args(wargc, wargv))) argv = u;
   return run(argc, argv);
}
#else
int main(int argc, char **argv) { return run(argc, argv); }
#endif
