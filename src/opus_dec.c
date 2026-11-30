/* ---- Opus packet decoders: the libopus decoder of libopus.c behind the flapus API ---- */
/* FL_ERR_* code of a libopus error code. */
static int fl_opus_error(int err) {
   if (err == lo_OPUS_BAD_ARG || err == lo_OPUS_BUFFER_TOO_SMALL) return FL_ERR_BAD_ARG;
   return err == lo_OPUS_ALLOC_FAIL ? FL_ERR_ALLOC : FL_ERR_BAD_FILE;
}

/* OPUS_SET_GAIN takes -32768..32767; other gains are clamped to that range. */
static int fl_opus_gain(int gain_q8) { return gain_q8 < -32768 ? -32768 : (gain_q8 > 32767 ? 32767 : gain_q8); }

struct fl_opus_decoder {
   lo_OpusDecoder *st;
};

FLDEF fl_opus_decoder *fl_opus_decoder_create(int sample_rate, int channels, int *error) {
   fl_opus_decoder *dec;
   if (error) *error = FL_ERR_BAD_ARG;
   if (channels != 1 && channels != 2) return NULL;
   if (error) *error = FL_ERR_ALLOC;
   dec = (fl_opus_decoder*)malloc(sizeof(*dec));
   if (!dec) return NULL;
   dec->st = (lo_OpusDecoder*)malloc(lo_opus_decoder_get_size(channels));
   if (!dec->st) {
      free(dec);
      return NULL;
   }
   if (lo_opus_decoder_init(dec->st, sample_rate, channels) != lo_OPUS_OK) {
      fl_opus_decoder_destroy(dec);
      if (error) *error = FL_ERR_BAD_ARG;
      return NULL;
   }
   if (error) *error = FL_OK;
   return dec;
}

FLDEF void fl_opus_decoder_destroy(fl_opus_decoder *dec) {
   if (!dec) return;
   free(dec->st);
   free(dec);
}

FLDEF void fl_opus_decoder_reset_state(fl_opus_decoder *dec) { lo_opus_decoder_ctl(dec->st, lo_OPUS_RESET_STATE); }

FLDEF void fl_opus_decoder_set_gain(fl_opus_decoder *dec, int gain_q8) {
   lo_opus_decoder_ctl(dec->st, lo_OPUS_SET_GAIN(fl_opus_gain(gain_q8)));
}

FLDEF int fl_opus_decode_float(fl_opus_decoder *dec, const unsigned char *packet, int len, float *pcm, int max_frame_size) {
   int ret;
   if (len < 0) return FL_ERR_BAD_ARG;
   if (!packet) len = 0;
   ret = lo_opus_decode_float(dec->st, len ? packet : NULL, len, pcm, max_frame_size, 0);
   return ret < 0 ? fl_opus_error(ret) : ret;
}

struct fl_opus_ms_decoder {
   lo_OpusMSDecoder *st;
};

FLDEF fl_opus_ms_decoder *fl_opus_ms_decoder_create(int sample_rate, int channels, int streams, int coupled, const unsigned char *mapping, int *error) {
   fl_opus_ms_decoder *dec;
   lo_opus_int32 size;
   if (error) *error = FL_ERR_BAD_ARG;
   if (channels < 1 || channels > 255 || streams < 1 || coupled < 0 || coupled > streams || streams+coupled > 255) return NULL;
   size = lo_opus_multistream_decoder_get_size(streams, coupled);
   if (size <= 0) return NULL;
   if (error) *error = FL_ERR_ALLOC;
   dec = (fl_opus_ms_decoder*)malloc(sizeof(*dec));
   if (!dec) return NULL;
   dec->st = (lo_OpusMSDecoder*)malloc(size);
   if (!dec->st) {
      free(dec);
      return NULL;
   }
   if (lo_opus_multistream_decoder_init(dec->st, sample_rate, channels, streams, coupled, mapping) != lo_OPUS_OK) {
      fl_opus_ms_decoder_destroy(dec);
      if (error) *error = FL_ERR_BAD_ARG;
      return NULL;
   }
   if (error) *error = FL_OK;
   return dec;
}

FLDEF void fl_opus_ms_decoder_destroy(fl_opus_ms_decoder *dec) {
   if (!dec) return;
   free(dec->st);
   free(dec);
}

FLDEF void fl_opus_ms_decoder_reset_state(fl_opus_ms_decoder *dec) {
   lo_opus_multistream_decoder_ctl(dec->st, lo_OPUS_RESET_STATE);
}

FLDEF void fl_opus_ms_decoder_set_gain(fl_opus_ms_decoder *dec, int gain_q8) {
   lo_opus_multistream_decoder_ctl(dec->st, lo_OPUS_SET_GAIN(fl_opus_gain(gain_q8)));
}

FLDEF int fl_opus_ms_decode_float(fl_opus_ms_decoder *dec, const unsigned char *packet, int len, float *pcm, int max_frame_size) {
   int ret;
   if (max_frame_size <= 0 || len < 0) return FL_ERR_BAD_ARG;
   if (!packet) len = 0;
   ret = lo_opus_multistream_decode_float(dec->st, len ? packet : NULL, len, pcm, max_frame_size, 0);
   return ret < 0 ? fl_opus_error(ret) : ret;
}
