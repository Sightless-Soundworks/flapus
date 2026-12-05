/* ---- Opus encoder front end: libopusenc buffering/resampling, Ogg output, opusenc main loop ---- */

/* ---- Ogg page packer (libopusenc ogg_packer.c) ---- */
typedef struct {
   fl_u64 granulepos;
   size_t buf_pos, buf_size, lacing_pos, lacing_size;
   int flags;
   size_t pageno;
} fl_oggp_page;

typedef struct {
   fl_i32 serialno;
   unsigned char *buf;
   size_t buf_fill, buf_begin, buf_cap;
   unsigned char *lacing;
   size_t lacing_fill, lacing_begin, lacing_cap;
   fl_oggp_page *pages;
   size_t pages_fill, pages_cap;
   fl_u64 muxing_delay, curr_granule, last_granule;
   int is_eos;
   size_t pageno;
   fl_out *out;
   fl_i64 written;  /* bytes written (ftell does not work on pipes) */
   int error;       /* FL_OK, FL_ERR_IO or FL_ERR_ALLOC; once set, nothing more is packed */
} fl_oggp;

static int fl_oggp_reserve(unsigned char **p, size_t *cap, size_t need) {
   if (need > *cap) {
      size_t n = need*3/2+1024;
      unsigned char *t = (unsigned char*)realloc(*p, n);
      if (!t) return -1;
      *p = t;
      *cap = n;
   }
   return 0;
}
static void fl_oggp_flush(fl_oggp *o) {
   size_t nb_lacing;
   int cont = 0;
   if (o->error || o->lacing_fill == o->lacing_begin) return;
   nb_lacing = o->lacing_fill-o->lacing_begin;
   do {
      fl_oggp_page *p;
      if (o->pages_fill >= o->pages_cap) {
         size_t cap = 1+o->pages_cap*3/2;
         fl_oggp_page *t = (fl_oggp_page*)realloc(o->pages, cap*sizeof(*o->pages));
         if (!t) {
            o->error = FL_ERR_ALLOC;
            return;
         }
         o->pages = t;
         o->pages_cap = cap;
      }
      p = &o->pages[o->pages_fill++];
      p->granulepos = o->curr_granule;
      p->lacing_pos = o->lacing_begin;
      p->lacing_size = nb_lacing;
      p->flags = cont;
      p->buf_pos = o->buf_begin;
      if (p->lacing_size > 255) {
         size_t bytes = 0;
         int i;
         for (i = 0; i < 255; i++) bytes += o->lacing[o->lacing_begin+i];
         p->buf_size = bytes;
         p->lacing_size = 255;
         p->granulepos = (fl_u64)-1;
         cont = 1;
      } else {
         p->buf_size = o->buf_fill-o->buf_begin;
         if (o->is_eos) p->flags |= 0x04;
      }
      nb_lacing -= p->lacing_size;
      o->lacing_begin += p->lacing_size;
      o->buf_begin += p->buf_size;
      p->pageno = o->pageno++;
      if (p->pageno == 0) p->flags |= 0x02;
   } while (nb_lacing > 0);
   o->last_granule = o->curr_granule;
}
static void fl_oggp_write_pages(fl_oggp *o) {
   size_t k;
   for (k = 0; k < o->pages_fill; k++) {
      fl_oggp_page *p = &o->pages[k];
      unsigned char h[27+255];
      fl_u32 crc = 0;
      fl_u64 g = p->granulepos;
      size_t i, hs = 27+p->lacing_size;
      memcpy(h, "OggS", 4);
      h[4] = 0;
      h[5] = (unsigned char)p->flags;
      for (i = 6; i < 14; i++) {
         h[i] = (unsigned char)(g&0xff);
         g >>= 8;
      }
      fl_put_le32(h+14, (fl_u32)o->serialno);
      fl_put_le32(h+18, (fl_u32)p->pageno);
      memset(h+22, 0, 4);
      h[26] = (unsigned char)p->lacing_size;
      memcpy(h+27, &o->lacing[p->lacing_pos], p->lacing_size);
      crc = fl_ogg_crc(crc, h, hs);
      crc = fl_ogg_crc(crc, o->buf+p->buf_pos, p->buf_size);
      fl_put_le32(h+22, crc);
      if (fl_out_write(o->out, h, hs) != hs || fl_out_write(o->out, o->buf+p->buf_pos, p->buf_size) != p->buf_size) o->error = FL_ERR_IO;
      o->written += hs+p->buf_size;
   }
   o->pages_fill = 0;
}
static void fl_oggp_commit(fl_oggp *o, const unsigned char *data, int bytes, fl_u64 granulepos, int eos) {
   size_t i, nb_255s = bytes/255;
   if (o->lacing_fill-o->lacing_begin+nb_255s+1 > 255 || (o->muxing_delay && granulepos-o->last_granule > o->muxing_delay))
      fl_oggp_flush(o);
   if (o->error) return;
   if (fl_oggp_reserve(&o->buf, &o->buf_cap, o->buf_fill+bytes) < 0 ||
       fl_oggp_reserve(&o->lacing, &o->lacing_cap, o->lacing_fill+nb_255s+1) < 0) {
      o->error = FL_ERR_ALLOC;
      return;
   }
   memcpy(o->buf+o->buf_fill, data, bytes);
   o->buf_fill += bytes;
   for (i = 0; i < nb_255s; i++) o->lacing[o->lacing_fill+i] = 255;
   o->lacing[o->lacing_fill+nb_255s] = (unsigned char)(bytes-255*nb_255s);
   o->lacing_fill += nb_255s+1;
   o->curr_granule = granulepos;
   o->is_eos = eos;
   if (o->muxing_delay && granulepos-o->last_granule >= o->muxing_delay) fl_oggp_flush(o);
}
/* Drops consumed data once all pages are written. */
static void fl_oggp_compact(fl_oggp *o) {
   if (o->pages_fill == 0 && o->buf_begin > 0) {
      memmove(o->buf, o->buf+o->buf_begin, o->buf_fill-o->buf_begin);
      o->buf_fill -= o->buf_begin;
      o->buf_begin = 0;
      memmove(o->lacing, o->lacing+o->lacing_begin, o->lacing_fill-o->lacing_begin);
      o->lacing_fill -= o->lacing_begin;
      o->lacing_begin = 0;
   }
}

/* ---- Ogg Opus encoder (libopusenc 0.3 logic) ---- */
#define OPE_LPC_PADDING 120
#define OPE_LPC_ORDER 24
#define OPE_LPC_INPUT 480
#define OPE_LPC_GOERTZEL_CONST 1.99931465f
#define OPE_BUFFER_SAMPLES (96000+24000)

/* ---- libopus multistream encoder, set up like opusenc ---- */
typedef struct {
   lo_OpusMSEncoder *ms;
   int duration;  /* OPUS_SET_EXPERT_FRAME_DURATION value */
} fl_msenc;

/* Stream layout of opus_multistream_surround_encoder_init() for families 0, 1 and 255. */
static int fl_msenc_layout(int channels, int family, int *streams, int *coupled, unsigned char *mapping) {
   static const unsigned char vorbis[8][10] = {
      {1, 0, 0}, {1, 1, 0, 1}, {2, 1, 0, 2, 1}, {2, 2, 0, 1, 2, 3}, {3, 2, 0, 4, 1, 2, 3},
      {4, 2, 0, 4, 1, 2, 3, 5}, {4, 3, 0, 4, 1, 2, 3, 5, 6}, {5, 3, 0, 6, 1, 2, 3, 4, 5, 7}};
   int i;
   if (channels < 1 || channels > 255) return FL_ERR_BAD_ARG;
   if (family == 0 && channels <= 2) {
      *streams = 1;
      *coupled = channels-1;
      for (i = 0; i < channels; i++) mapping[i] = (unsigned char)i;
   } else if (family == 1 && channels <= 8) {
      *streams = vorbis[channels-1][0];
      *coupled = vorbis[channels-1][1];
      for (i = 0; i < channels; i++) mapping[i] = vorbis[channels-1][2+i];
   } else if (family == 255) {
      *streams = channels;
      *coupled = 0;
      for (i = 0; i < channels; i++) mapping[i] = (unsigned char)i;
   } else return FL_ERR_UNSUPPORTED;
   return FL_OK;
}

static void fl_msenc_destroy(fl_msenc *st) {
   if (!st) return;
   free(st->ms);
   free(st);
}

static fl_msenc *fl_msenc_create(int channels, int family, int *err) {
   fl_msenc *st;
   int streams, coupled;
   unsigned char mapping[255];
   *err = fl_msenc_layout(channels, family, &streams, &coupled, mapping);
   if (*err != FL_OK) return NULL;
   *err = FL_ERR_ALLOC;
   st = (fl_msenc*)calloc(1, sizeof(*st));
   if (!st) return NULL;
   st->ms = (lo_OpusMSEncoder*)malloc(lo_opus_multistream_surround_encoder_get_size(channels, family));
   if (!st->ms || lo_opus_multistream_surround_encoder_init(st->ms, 48000, channels, family, &streams, &coupled,
         mapping, lo_OPUS_APPLICATION_AUDIO) != lo_OPUS_OK) {
      fl_msenc_destroy(st);
      return NULL;
   }
   st->duration = lo_OPUS_FRAMESIZE_20_MS;
   *err = FL_OK;
   return st;
}

static int fl_msenc_lookahead(fl_msenc *st) {
   lo_opus_int32 v = 0;
   lo_opus_multistream_encoder_ctl(st->ms, lo_OPUS_GET_LOOKAHEAD_REQUEST, &v);
   return v;
}

static void fl_msenc_set_duration(fl_msenc *st, int request) {
   st->duration = request;
   lo_opus_multistream_encoder_ctl(st->ms, lo_OPUS_SET_EXPERT_FRAME_DURATION_REQUEST, request);
}

/* The opusenc ctl sequence; bitrate is already limited to 750 kbps per channel. */
static void fl_msenc_setup(fl_msenc *st, const fl_options *opt, int lsb_depth) {
   int f = opt->frame_ms_x10;
   fl_msenc_set_duration(st, f == 25 ? lo_OPUS_FRAMESIZE_2_5_MS : f == 50 ? lo_OPUS_FRAMESIZE_5_MS :
         f == 100 ? lo_OPUS_FRAMESIZE_10_MS : f == 400 ? lo_OPUS_FRAMESIZE_40_MS : f == 600 ? lo_OPUS_FRAMESIZE_60_MS :
         f == 800 ? lo_OPUS_FRAMESIZE_80_MS : f == 1000 ? lo_OPUS_FRAMESIZE_100_MS : f == 1200 ? lo_OPUS_FRAMESIZE_120_MS :
         lo_OPUS_FRAMESIZE_20_MS);
   lo_opus_multistream_encoder_ctl(st->ms, lo_OPUS_SET_BITRATE_REQUEST, (lo_opus_int32)opt->bitrate);
   lo_opus_multistream_encoder_ctl(st->ms, lo_OPUS_SET_VBR_REQUEST, (lo_opus_int32)opt->vbr);
   if (opt->vbr) lo_opus_multistream_encoder_ctl(st->ms, lo_OPUS_SET_VBR_CONSTRAINT_REQUEST, (lo_opus_int32)opt->cvbr);
   lo_opus_multistream_encoder_ctl(st->ms, lo_OPUS_SET_SIGNAL_REQUEST, (lo_opus_int32)(opt->signal == 1 ?
         lo_OPUS_SIGNAL_MUSIC : opt->signal == 2 ? lo_OPUS_SIGNAL_VOICE : lo_OPUS_AUTO));
   lo_opus_multistream_encoder_ctl(st->ms, lo_OPUS_SET_COMPLEXITY_REQUEST, (lo_opus_int32)opt->complexity);
   lo_opus_multistream_encoder_ctl(st->ms, lo_OPUS_SET_PACKET_LOSS_PERC_REQUEST, (lo_opus_int32)opt->expect_loss);
   lo_opus_multistream_encoder_ctl(st->ms, lo_OPUS_SET_LSB_DEPTH_REQUEST, (lo_opus_int32)lsb_depth);
   if (opt->no_phase_inv) lo_opus_multistream_encoder_ctl(st->ms, lo_OPUS_SET_PHASE_INVERSION_DISABLED_REQUEST, (lo_opus_int32)1);
}

/* analysis_frame_size samples are available; the frame size is the expert duration. */
static int fl_msenc_encode(fl_msenc *st, const float *pcm, int analysis_frame_size, unsigned char *data, fl_i32 max_bytes) {
   return lo_opus_multistream_encode_float(st->ms, pcm, analysis_frame_size, data, max_bytes);
}

typedef struct {
   int channels, streams;
   fl_i32 rate;
   fl_msenc *st;
   fl_resampler re;
   int have_re;
   float *buffer, *lpc_buffer;
   int buffer_start, buffer_end, frame_size, frame_size_request, decision_delay, draining;
   fl_i64 curr_granule, write_granule, end_granule, global_granule_offset;
   fl_oggp ogg;
   unsigned char *packet;
} fl_ope;

/* LPC extrapolation of the input tail (libopusenc extend_signal, vorbis_lpc_from_data). */
static void fl_ope_lpc_from_data(const float *data, float *lpci, int n, int stride) {
   double aut[OPE_LPC_ORDER+1], lpc[OPE_LPC_ORDER], error, epsilon;
   int i, j;
   j = OPE_LPC_ORDER+1;
   while (j--) {
      double d = 0;
      for (i = j; i < n; i++) d += (double)data[i*stride]*data[(i-j)*stride];
      aut[j] = d;
   }
   for (i = 1; i <= OPE_LPC_ORDER; i++) aut[i] -= aut[i]*(0.008f*0.008f)*i*i;
   error = aut[0]*(1.+1e-7);
   epsilon = 1e-6*aut[0]+1e-7;
   for (i = 0; i < OPE_LPC_ORDER; i++) {
      double r = -aut[i+1];
      if (error < epsilon) {
         memset(lpc+i, 0, (OPE_LPC_ORDER-i)*sizeof(*lpc));
         break;
      }
      for (j = 0; j < i; j++) r -= lpc[j]*aut[i-j];
      r /= error;
      lpc[i] = r;
      for (j = 0; j < i/2; j++) {
         double tmp = lpc[j];
         lpc[j] += r*lpc[i-1-j];
         lpc[i-1-j] += r*tmp;
      }
      if (i&1) lpc[j] += lpc[j]*r;
      error *= 1.-r*r;
   }
   {
      double g = .999, damp = g;
      for (j = 0; j < OPE_LPC_ORDER; j++) {
         lpc[j] *= damp;
         damp *= g;
      }
   }
   for (j = 0; j < OPE_LPC_ORDER; j++) lpci[j] = (float)lpc[j];
}
static void fl_ope_extend_signal(float *x, int before, int after, int channels) {
   int c, i, j;
   float window[OPE_LPC_PADDING];
   if (after == 0) return;
   before = FL_MIN(before, OPE_LPC_INPUT);
   if (before < 4*OPE_LPC_ORDER) {
      for (i = 0; i < after*channels; i++) x[i] = 0;
      return;
   }
   {
      /* window from a resonating IIR (Goertzel) */
      float m0 = 1, m1 = .5*OPE_LPC_GOERTZEL_CONST, a1 = OPE_LPC_GOERTZEL_CONST;
      window[0] = 1;
      for (i = 1; i < OPE_LPC_PADDING; i++) {
         window[i] = a1*m0-m1;
         m1 = m0;
         m0 = window[i];
      }
      for (i = 0; i < OPE_LPC_PADDING; i++) window[i] = .5+.5*window[i];
   }
   for (c = 0; c < channels; c++) {
      float lpc[OPE_LPC_ORDER];
      fl_ope_lpc_from_data(x-channels*before+c, lpc, before, channels);
      for (i = 0; i < after; i++) {
         float sum = 0;
         for (j = 0; j < OPE_LPC_ORDER; j++) sum -= x[(i-j-1)*channels+c]*lpc[j];
         x[i*channels+c] = sum;
      }
      for (i = 0; i < after; i++) x[i*channels+c] *= window[i];
   }
}

static int fl_frame_samples(int request) {
   return request <= 5005 ? 120<<(request-5001) : (request-5001-2)*960;
}

static void fl_ope_encode_buffer(fl_ope *e) {
   fl_i32 max_packet_size = (1277*6+2)*e->streams;
   fl_i64 end_granule48k = (e->end_granule*48000+e->rate-1)/e->rate+e->global_granule_offset;
   while (e->buffer_end-e->buffer_start > e->frame_size+e->decision_delay) {
      int nbBytes, e_o_s;
      fl_i64 granulepos;
      /* last packet: avoid encoding too much padding */
      if (e->curr_granule+e->frame_size >= end_granule48k && e->draining && e->frame_size_request > 5004) {
         int min_samples = (int)(end_granule48k-e->curr_granule), req = 5004;
         while (fl_frame_samples(req) < min_samples) req++;
         e->frame_size_request = req;
         e->frame_size = fl_frame_samples(req);
         fl_msenc_set_duration(e->st, req);
      }
      nbBytes = fl_msenc_encode(e->st, &e->buffer[e->channels*e->buffer_start], e->buffer_end-e->buffer_start,
            e->packet, max_packet_size);
      if (nbBytes < 0) {
         e->ogg.error = FL_ERR_IO;
         return;
      }
      e->curr_granule += e->frame_size;
      granulepos = e->curr_granule;
      e_o_s = e->curr_granule >= end_granule48k;
      if (e_o_s) granulepos = end_granule48k;
      fl_oggp_commit(&e->ogg, e->packet, nbBytes, (fl_u64)granulepos, e_o_s);
      if (e_o_s) fl_oggp_flush(&e->ogg);
      fl_oggp_write_pages(&e->ogg);
      fl_oggp_compact(&e->ogg);
      e->buffer_start += e->frame_size;
      if (e_o_s) {
         e->buffer_start = e->buffer_end;
         return;
      }
   }
   if (e->buffer_end == OPE_BUFFER_SAMPLES && e->buffer_start > OPE_LPC_INPUT) {
      memmove(&e->buffer[0], &e->buffer[e->channels*(e->buffer_start-OPE_LPC_INPUT)],
            e->channels*(e->buffer_end-e->buffer_start+OPE_LPC_INPUT)*sizeof(*e->buffer));
      e->buffer_end -= e->buffer_start-OPE_LPC_INPUT;
      e->buffer_start = OPE_LPC_INPUT;
   }
}

static void fl_ope_write_float(fl_ope *e, const float *pcm, int n) {
   int C = e->channels, i;
   e->write_granule += n;
   e->end_granule = e->write_granule;
   if (e->lpc_buffer) {
      if (n < OPE_LPC_INPUT) {
         for (i = 0; i < (OPE_LPC_INPUT-n)*C; i++) e->lpc_buffer[i] = e->lpc_buffer[n*C+i];
         for (i = 0; i < n*C; i++) e->lpc_buffer[(OPE_LPC_INPUT-n)*C+i] = pcm[i];
      } else {
         for (i = 0; i < OPE_LPC_INPUT*C; i++) e->lpc_buffer[i] = pcm[(n-OPE_LPC_INPUT)*C+i];
      }
   }
   do {
      fl_u32 in_samples, out_samples = OPE_BUFFER_SAMPLES-e->buffer_end;
      if (e->have_re) {
         in_samples = n;
         fl_resampler_process(&e->re, pcm, &in_samples, &e->buffer[C*e->buffer_end], &out_samples);
      } else {
         int curr = (int)FL_MIN((fl_u32)n, out_samples);
         for (i = 0; i < C*curr; i++) e->buffer[C*e->buffer_end+i] = pcm[i];
         in_samples = out_samples = curr;
      }
      e->buffer_end += out_samples;
      pcm += in_samples*C;
      n -= in_samples;
      fl_ope_encode_buffer(e);
   } while (n > 0);
}

/* Output latency of the resampler (speex_resampler_get_output_latency), 0 without one. */
static int fl_ope_resampler_drain(const fl_ope *e) {
   return e->have_re ? (int)(((e->re.filt_len/2)*e->re.den_rate+(e->re.num_rate>>1))/e->re.num_rate) : 0;
}

static void fl_ope_drain(fl_ope *e) {
   int pad_samples, resampler_drain = fl_ope_resampler_drain(e), C = e->channels;
   pad_samples = FL_MAX(OPE_LPC_PADDING, (int)e->global_granule_offset+e->frame_size+resampler_drain+1);
   if (e->buffer_start > OPE_LPC_INPUT) {
      memmove(&e->buffer[0], &e->buffer[C*(e->buffer_start-OPE_LPC_INPUT)], C*(e->buffer_end-e->buffer_start+OPE_LPC_INPUT)*sizeof(*e->buffer));
      e->buffer_end -= e->buffer_start-OPE_LPC_INPUT;
      e->buffer_start = OPE_LPC_INPUT;
   }
   memset(&e->buffer[C*e->buffer_end], 0, pad_samples*C*sizeof(e->buffer[0]));
   if (e->have_re) {
      fl_ope_extend_signal(&e->lpc_buffer[OPE_LPC_INPUT*C], OPE_LPC_INPUT, OPE_LPC_PADDING, C);
      do {
         fl_u32 in_samples = OPE_LPC_PADDING, out_samples = pad_samples;
         fl_resampler_process(&e->re, &e->lpc_buffer[OPE_LPC_INPUT*C], &in_samples, &e->buffer[C*e->buffer_end], &out_samples);
         e->buffer_end += out_samples;
         pad_samples -= out_samples;
         memset(&e->lpc_buffer[OPE_LPC_INPUT*C], 0, OPE_LPC_PADDING*C*sizeof(e->lpc_buffer[0]));
      } while (pad_samples > 0);
   } else {
      fl_ope_extend_signal(&e->buffer[C*e->buffer_end], e->buffer_end, OPE_LPC_PADDING, C);
      e->buffer_end += pad_samples;
   }
   e->decision_delay = 0;
   e->draining = 1;
   fl_ope_encode_buffer(e);
}

/* Appends n bytes; returns -1 (and keeps *p) if out of memory. */
static int fl_put_bytes(unsigned char **p, size_t *len, const void *src, size_t n) {
   unsigned char *t = (unsigned char*)realloc(*p, *len+n);
   if (!t) return -1;
   memcpy(t+*len, src, n);
   *p = t;
   *len += n;
   return 0;
}

/* Encodes a WAV file to Ogg Opus like opusenc (opus-tools git) and libopusenc 0.3. */
/* opusenc automatic bitrate for a stream layout and input rate, scaled by --quality. */
static int fl_default_bitrate(int streams, int coupled, fl_i32 rate, double quality) {
   static const double ratio[11] = {1/4., 1/3., 5/12., 1/2., 2/3., 5/6., 1., 7/6., 4/3., 5/3., 2.};
   int r = rate < 44100 ? (int)rate : 48000;
   int bitrate = ((64000*streams+32000*coupled)*(FL_MIN(48, FL_MAX(8, (r+1000)/1000))+16)+32)>>6;
   if (quality >= 0) {
      int l = (int)quality;
      double sc = quality >= 10 ? 2 : ratio[l]+(ratio[l+1]-ratio[l])*(quality-l);
      bitrate = (int)(bitrate*sc+.5);
   }
   return bitrate;
}

/* opusenc setup_downmix(): builds the in->out matrix, returns 0 if nothing to do. */
static int fl_setup_downmix(float *m, int in, int out) {
   static const float tab[7][8][2] = {
      {{1, 0}, {0, 1}},
      {{1, 0}, {0.7071f, 0.7071f}, {0, 1}},
      {{1, 0}, {0, 1}, {0.866f, 0.5f}, {0.5f, 0.866f}},
      {{1, 0}, {0.7071f, 0.7071f}, {0, 1}, {0.866f, 0.5f}, {0.5f, 0.866f}},
      {{1, 0}, {0.7071f, 0.7071f}, {0, 1}, {0.866f, 0.5f}, {0.5f, 0.866f}, {0.7071f, 0.7071f}},
      {{1, 0}, {0.7071f, 0.7071f}, {0, 1}, {0.866f, 0.5f}, {0.5f, 0.866f}, {0.6123f, 0.6123f}, {0.7071f, 0.7071f}},
      {{1, 0}, {0.7071f, 0.7071f}, {0, 1}, {0.866f, 0.5f}, {0.5f, 0.866f}, {0.866f, 0.5f}, {0.5f, 0.866f}, {0.7071f, 0.7071f}}};
   float sum = 0;
   int i, j;
   if (in > 8) out = 1;  /* more than 8 channels only go to mono */
   if (in <= out) return 0;
   if (in > 8) {
      for (i = 0; i < in; i++) m[i] = 1.0f/in;
      return 1;
   }
   if (out == 2) {
      for (j = 0; j < 2; j++)
         for (i = 0; i < in; i++) m[in*j+i] = tab[in-2][i][j];
   } else {
      for (i = 0; i < in; i++) m[i] = tab[in-2][i][0]+tab[in-2][i][1];
   }
   for (i = 0; i < in*out; i++) sum += m[i];
   sum = (float)out/sum;
   for (i = 0; i < in*out; i++) m[i] *= sum;
   return out;
}

/* opusenc read_downmix(). */
static void fl_apply_downmix(const float *m, const float *in, float *out, int n, int ic, int oc) {
   int i, j, k;
   for (i = 0; i < n; i++)
      for (j = 0; j < oc; j++) {
         float *samp = &out[i*oc+j];
         *samp = 0;
         for (k = 0; k < ic; k++) *samp += in[i*ic+k]*m[ic*j+k];
      }
}

/* strtod as in the C locale: tags use '.' whatever locale the program has set. NaN and
   infinity count as unparsable (0), as they would give a gain of +-128 dB. */
static double fl_strtod_c(const char *s, char **end) {
   const char *dp = localeconv()->decimal_point;
   char buf[64], *e;
   size_t i;
   double v;
   if (!dp[0] || dp[1] || dp[0] == '.') {
      v = strtod(s, end);
   } else {
      /* swap '.' and the locale's point, so strtod stops where it would in the C locale */
      for (i = 0; i+1 < sizeof(buf) && s[i]; i++) buf[i] = s[i] == '.' ? dp[0] : s[i] == dp[0] ? '.' : s[i];
      buf[i] = 0;
      v = strtod(buf, &e);
      *end = (char*)s+(e-buf);
   }
   if (v-v != 0) {
      *end = (char*)s;
      v = 0;
   }
   return v;
}

/* opusenc ReplayGain handling for FLAC input: album gain -> OpusHead gain (R128 level),
   track gain -> R128_TRACK_GAIN. Other ReplayGain tags are dropped. The reference
   loudness is in dB SPL (89 = -18 LUFS) or, if negative, in LUFS. */
static void fl_opus_gain_from_tags(const fl_format *f, char *r128, int *gain_q8) {
   double album = 0, track = 0, ref = -18, g;
   int saw_album = 0, saw_track = 0, i;
   *gain_q8 = 0;
   r128[0] = 0;
   for (i = 0; i < f->ntags; i++) {
      const char *t = f->tags[i];
      char *end;
      double v;
      if (fl_tag_is(t, "REPLAYGAIN_REFERENCE_LOUDNESS")) {
         v = fl_strtod_c(t+30, &end);
         if (end > t+30) ref = v < 0 ? v : v-89-18;
      } else if (fl_tag_is(t, "REPLAYGAIN_ALBUM_GAIN")) {
         v = fl_strtod_c(t+22, &end);
         if (end > t+22) {
            album = v;
            saw_album = 1;
         }
      } else if (fl_tag_is(t, "REPLAYGAIN_TRACK_GAIN")) {
         /* opusenc takes an unparsable track gain as 0 */
         track = fl_strtod_c(t+22, &end);
         saw_track = 1;
      }
   }
   if (saw_album) {
      g = 256*(album+(-23-ref))+0.5;
      *gain_q8 = g < -32768 ? -32768 : g < 32767 ? (int)floor(g) : 32767;
   }
   if (saw_track) {
      g = 256*(track-album)+0.5;
      sprintf(r128, "R128_TRACK_GAIN=%i", g < -32768 ? -32768 : g < 32767 ? (int)floor(g) : 32767);
   }
}

/* Source tags that are not copied to the Opus file. */
static int fl_opus_skip_tag(const char *t) {
   return fl_tag_is(t, "ENCODER") || fl_tag_is(t, "ENCODER_OPTIONS") || fl_tag_is(t, "R128_TRACK_GAIN") ||
          fl_tag_is(t, "R128_ALBUM_GAIN") || fl_tag_is(t, "REPLAYGAIN_ALBUM_GAIN") ||
          fl_tag_is(t, "REPLAYGAIN_TRACK_GAIN") || fl_tag_is(t, "REPLAYGAIN_ALBUM_PEAK") ||
          fl_tag_is(t, "REPLAYGAIN_TRACK_PEAK") || fl_tag_is(t, "REPLAYGAIN_REFERENCE_LOUDNESS");
}

static int fl_put_comment(unsigned char **tags, size_t *tlen, const char *c) {
   unsigned char n4[4];
   fl_put_le32(n4, (fl_u32)strlen(c));
   return fl_put_bytes(tags, tlen, n4, 4) | fl_put_bytes(tags, tlen, c, strlen(c));
}

/* Opus output: the opusenc main loop fed by any source (960-sample reads, WAV to Vorbis
   channel order, optional downmix, int to float scaling like opusenc's readers). */
typedef struct {
   fl_sink base;
   fl_out *out;         /* until start() hands it to the Ogg writer */
   fl_options opt;
   fl_ope *e;
   float *input, *raw, dmx[2*255], scale;
   int C, IC, n, is_float;
} fl_opus_sink;

static int fl_opus_start(fl_sink *s, const fl_format *f) {
   fl_opus_sink *o = (fl_opus_sink*)s;
   fl_options *opt = &o->opt;
   fl_ope *e;
   int ret, err, C, IC, bitrate, family, streams, coupled, gain;
   unsigned char mapping[255];
   char r128[40];
   IC = C = f->channels;
   /* opusenc takes 100 Hz and up */
   if (C < 1 || C > 255 || f->rate < 100 || f->rate > FL_MAX_RATE) return FL_ERR_UNSUPPORTED;
   if (opt->bitrate > 0 && opt->quality >= 0) return FL_ERR_BAD_ARG;
   o->is_float = f->is_float;
   o->scale = f->is_float ? 1.0f : (float)ldexp(1.0, 1-f->bits);
   /* opusenc downmix rule: below 16 kbps per channel surround is downmixed */
   if (opt->downmix == 0 && C > 2 && opt->bitrate > 0 && opt->bitrate < 16000*C) opt->downmix = C > 8 ? 1 : 2;
   if (opt->downmix > 0) C = fl_setup_downmix(o->dmx, IC, opt->downmix);
   if (C == 0) C = IC;
   /* opusenc: family 1 for 3..8 channels, 255 above */
   family = C > 8 ? 255 : C > 2;
   fl_msenc_layout(C, family, &streams, &coupled, mapping);
   /* opusenc default bitrate and limits */
   bitrate = opt->bitrate > 0 ? opt->bitrate : fl_default_bitrate(streams, coupled, f->rate, opt->quality);
   if (bitrate > 1024000*C || bitrate < 500) return FL_ERR_BAD_ARG;
   opt->bitrate = FL_MIN(750000*C, bitrate);
   o->C = C;
   o->IC = IC;
   o->e = e = (fl_ope*)calloc(1, sizeof(*e));
   o->input = (float*)malloc(sizeof(float)*960*C);
   o->raw = (float*)malloc(sizeof(float)*960*IC);
   if (!e || !o->input || !o->raw) return FL_ERR_ALLOC;
   fl_opus_gain_from_tags(f, r128, &gain);
   e->channels = C;
   e->rate = f->rate;
   e->frame_size = 960;
   e->decision_delay = 96000;
   e->global_granule_offset = -1;
   e->streams = streams;
   e->packet = (unsigned char*)malloc((1277*6+2)*streams);
   e->st = fl_msenc_create(C, family, &err);
   if (f->rate != 48000) {
      e->have_re = 1;
      if ((ret = fl_resampler_init(&e->re, C, f->rate, 48000)) != FL_OK) goto done;
      e->lpc_buffer = (float*)calloc((OPE_LPC_INPUT+OPE_LPC_PADDING)*C, sizeof(float));
      if (!e->lpc_buffer) {
         ret = FL_ERR_ALLOC;
         goto done;
      }
   }
   if (!e->st) {
      ret = err;
      goto done;
   }
   fl_msenc_setup(e->st, opt, FL_MAX(8, FL_MIN(24, f->container_bits)));
   e->frame_size_request = e->st->duration;
   e->frame_size = fl_frame_samples(e->frame_size_request);
   {
      /* OPE_BUFFER_SAMPLES as in libopusenc, plus the room that the drain needs beyond it:
         when it starts, at most OPE_LPC_INPUT+frame_size+decision_delay samples are left;
         the padding is the lookahead (below 1024)+frame_size+resampler latency+1.
         libopusenc asserts that this fits, which can fail at low rates (100 Hz with 60 ms
         frames). */
      int room = OPE_LPC_INPUT+2*e->frame_size+e->decision_delay+1024+fl_ope_resampler_drain(e)+1-OPE_BUFFER_SAMPLES;
      e->buffer = (float*)malloc(sizeof(float)*(OPE_BUFFER_SAMPLES+FL_MAX(room, 0))*C);
   }
   e->ogg.out = o->out;
   o->out = NULL;
   e->ogg.serialno = opt->serialno >= 0 ? (fl_i32)(fl_u32)opt->serialno : (fl_i32)fl_random32(e);
   e->ogg.muxing_delay = 48000;
   if (!e->ogg.out || !e->buffer || !e->packet || !e->st) {
      ret = e->ogg.out ? FL_ERR_ALLOC : FL_ERR_IO;
      goto done;
   }
   {
      /* OpusHead and OpusTags pages */
      unsigned char head[21+255];
      unsigned char *tags = NULL, *t;
      size_t tlen = 0;
      const char *vendor = "flapus (libopus " lo_PACKAGE_VERSION ")";
      unsigned char n4[4];
      int ncom = 1, padded, pad, i, oom = 0;
      e->global_granule_offset = fl_msenc_lookahead(e->st);
      memcpy(head, "OpusHead", 8);
      head[8] = 1;
      head[9] = (unsigned char)C;
      fl_put_le16(head+10, (int)e->global_granule_offset);
      fl_put_le32(head+12, (fl_u32)f->rate);
      fl_put_le16(head+16, gain);
      head[18] = (unsigned char)family;
      if (family != 0) {
         head[19] = (unsigned char)streams;
         head[20] = (unsigned char)coupled;
         memcpy(head+21, mapping, C);
      }
      fl_oggp_commit(&e->ogg, head, family != 0 ? 21+C : 19, 0, 0);
      fl_oggp_flush(&e->ogg);
      oom |= fl_put_bytes(&tags, &tlen, "OpusTags", 8);
      fl_put_le32(n4, (fl_u32)strlen(vendor));
      oom |= fl_put_bytes(&tags, &tlen, n4, 4);
      oom |= fl_put_bytes(&tags, &tlen, vendor, strlen(vendor));
      if (opt->comment_options) ncom++;
      if (r128[0]) ncom++;
      for (i = 0; i < f->ntags; i++) ncom += !fl_opus_skip_tag(f->tags[i]);
      fl_put_le32(n4, ncom);
      oom |= fl_put_bytes(&tags, &tlen, n4, 4);
      oom |= fl_put_comment(&tags, &tlen, "ENCODER=flapus");
      if (opt->comment_options) {
         char c2[300];
         snprintf(c2, sizeof(c2), "ENCODER_OPTIONS=%s", opt->comment_options);
         oom |= fl_put_comment(&tags, &tlen, c2);
      }
      for (i = 0; i < f->ntags; i++)
         if (!fl_opus_skip_tag(f->tags[i])) oom |= fl_put_comment(&tags, &tlen, f->tags[i]);
      if (r128[0]) oom |= fl_put_comment(&tags, &tlen, r128);
      /* opusenc --padding: reserve at least that many bytes and fill up the last
         Ogg segment; with 0 the tags are written without any padding */
      pad = opt->padding;
      padded = pad > 0 ? (int)((tlen+(size_t)pad+255)/255*255-1) : (int)tlen;
      if (oom || !(t = (unsigned char*)realloc(tags, padded))) {
         free(tags);
         ret = FL_ERR_ALLOC;
         goto done;
      }
      tags = t;
      memset(tags+tlen, 0, padded-tlen);
      fl_oggp_commit(&e->ogg, tags, padded, 0, 0);
      fl_oggp_flush(&e->ogg);
      fl_oggp_write_pages(&e->ogg);
      fl_oggp_compact(&e->ogg);
      free(tags);
   }
   ret = e->ogg.error;
done:
   return ret;
}

/* Converts n frames into o->raw at frame offset o->n (Vorbis channel order). */
static void fl_opus_convert(fl_opus_sink *o, const fl_i32 *pcm, int n) {
   static const int perm[8][8] = {
      {0}, {0, 1}, {0, 2, 1}, {0, 1, 2, 3}, {0, 2, 1, 3, 4}, {0, 2, 1, 4, 5, 3},
      {0, 2, 1, 5, 6, 4, 3}, {0, 2, 1, 6, 7, 4, 5, 3}};
   int C = o->IC, i, j;
   int permute = C == 3 || (C > 4 && C <= 8);
   float *out = o->raw+(size_t)o->n*C;
   for (i = 0; i < n; i++)
      for (j = 0; j < C; j++) {
         fl_i32 v = pcm[i*C+(permute ? perm[C-1][j] : j)];
         if (o->is_float) memcpy(&out[i*C+j], &v, 4);
         else out[i*C+j] = (float)v*o->scale;
      }
}

/* Encodes the buffered read of o->n frames (one opusenc read call). */
static void fl_opus_flush_read(fl_opus_sink *o) {
   if (o->C != o->IC) {
      fl_apply_downmix(o->dmx, o->raw, o->input, o->n, o->IC, o->C);
      fl_ope_write_float(o->e, o->input, o->n);
   } else fl_ope_write_float(o->e, o->raw, o->n);
   o->n = 0;
}

static int fl_opus_write(fl_sink *s, const fl_i32 *pcm, int n) {
   fl_opus_sink *o = (fl_opus_sink*)s;
   int frames_in = n;
   while (n > 0) {
      int k = FL_MIN(n, 960-o->n);
      fl_opus_convert(o, pcm, k);
      o->n += k;
      pcm += (size_t)k*o->IC;
      n -= k;
      if (o->n == 960) fl_opus_flush_read(o);
   }
   o->base.out_bytes = o->e->ogg.written;
   o->base.out_frames += frames_in;
   return o->e->ogg.error;
}

static int fl_opus_finish(fl_sink *s) {
   fl_opus_sink *o = (fl_opus_sink*)s;
   int ret;
   fl_opus_flush_read(o);  /* the last, short read (possibly empty) */
   fl_ope_drain(o->e);
   o->base.out_bytes = o->e->ogg.written;  /* the drained pages count for the final ratio */
   ret = o->e->ogg.error;
   if (fl_out_close(o->e->ogg.out) != FL_OK) ret = FL_ERR_IO;
   o->e->ogg.out = NULL;
   return ret;
}

static void fl_opus_destroy(fl_sink *s) {
   fl_opus_sink *o = (fl_opus_sink*)s;
   fl_ope *e = o->e;
   if (e) {
      fl_out_close(e->ogg.out);
      if (e->st) fl_msenc_destroy(e->st);
      if (e->have_re) fl_resampler_free(&e->re);
      free(e->buffer);
      free(e->lpc_buffer);
      free(e->packet);
      free(e->ogg.buf);
      free(e->ogg.lacing);
      free(e->ogg.pages);
      free(e);
   }
   free(o->input);
   free(o->raw);
   fl_out_close(o->out);
   free(o);
}

static fl_sink *fl_opus_sink_create(fl_out *out, const fl_options *opt, int *err) {
   fl_opus_sink *o = (fl_opus_sink*)calloc(1, sizeof(*o));
   if (!o) {
      *err = FL_ERR_ALLOC;
      return NULL;
   }
   o->out = out;
   o->opt = *opt;
   o->base.start = fl_opus_start;
   o->base.write = fl_opus_write;
   o->base.finish = fl_opus_finish;
   o->base.destroy = fl_opus_destroy;
   return &o->base;
}

/* ---- Public packet encoder API (48 kHz float input) ---- */
struct fl_opus_encoder {
   fl_msenc *ms;
   int channels, family, streams, coupled, frame_size;
   unsigned char mapping[255];
};

FLDEF fl_opus_encoder *fl_opus_encoder_create(int channels, const fl_options *opt_in, int *error) {
   fl_options opt;
   fl_opus_encoder *enc;
   int err;
   if (opt_in) opt = *opt_in;
   else fl_options_init(&opt);
   if (error) *error = FL_ERR_BAD_ARG;
   if (channels < 1 || channels > 255 || fl_check_options(&opt) != FL_OK) return NULL;
   enc = (fl_opus_encoder*)calloc(1, sizeof(*enc));
   if (!enc) {
      if (error) *error = FL_ERR_ALLOC;
      return NULL;
   }
   enc->channels = channels;
   enc->family = channels > 8 ? 255 : channels > 2;
   fl_msenc_layout(channels, enc->family, &enc->streams, &enc->coupled, enc->mapping);
   if (opt.bitrate <= 0) opt.bitrate = fl_default_bitrate(enc->streams, enc->coupled, 48000, opt.quality);
   if (opt.bitrate > 1024000*channels || opt.bitrate < 500) {
      free(enc);
      return NULL;
   }
   opt.bitrate = FL_MIN(750000*channels, opt.bitrate);
   enc->ms = fl_msenc_create(channels, enc->family, &err);
   if (!enc->ms) {
      free(enc);
      if (error) *error = err;
      return NULL;
   }
   fl_msenc_setup(enc->ms, &opt, 24);
   enc->frame_size = fl_frame_samples(enc->ms->duration);
   if (error) *error = FL_OK;
   return enc;
}

FLDEF void fl_opus_encoder_destroy(fl_opus_encoder *enc) {
   if (!enc) return;
   fl_msenc_destroy(enc->ms);
   free(enc);
}

FLDEF int fl_opus_encoder_frame_size(const fl_opus_encoder *enc) { return enc->frame_size; }
FLDEF int fl_opus_encoder_lookahead(const fl_opus_encoder *enc) { return fl_msenc_lookahead(enc->ms); }

FLDEF int fl_opus_encoder_layout(const fl_opus_encoder *enc, int *family, int *streams, int *coupled, unsigned char *mapping) {
   if (family) *family = enc->family;
   if (streams) *streams = enc->streams;
   if (coupled) *coupled = enc->coupled;
   if (mapping) memcpy(mapping, enc->mapping, enc->channels);
   return enc->channels;
}

FLDEF int fl_opus_encode_float(fl_opus_encoder *enc, const float *pcm, unsigned char *packet, int max_bytes) {
   int ret = fl_msenc_encode(enc->ms, pcm, enc->frame_size, packet, max_bytes);
   return ret < 0 ? FL_ERR_BAD_ARG : ret;
}
