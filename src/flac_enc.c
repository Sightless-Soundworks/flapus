/* ---- FLAC encoder: searches block sizes, predictors and residual coding for the smallest file ----

   Per block and channel the encoder compares constant, verbatim, fixed and LPC subframes.
   LPC candidates come from windowed autocorrelation (several apodizations), the covariance
   method (exact least squares), iteratively reweighted least squares that approximates the
   Rice cost, and a hill climb on the quantized coefficients. Rice partitions and parameters
   are chosen exactly. Block sizes are chosen per segment by dynamic programming (variable
   block size stream). With verify, every frame is decoded again and compared before it is
   written. */

#define FL_FLAC_SEGMENT 65536   /* samples per channel analysed at once */
#define FL_FLAC_BATCH 4         /* most segments encoded at a time (with many threads) */
#define FL_FLAC_MAX_ORDER 32
#define FL_PI 3.14159265358979323846
#define FL_LN2 0.69314718055994530942  /* the same double as fl_log(2.0) */
#define FL_SLACK 288   /* extra entries after every sample buffer */
#define FL_EST_PORDER 4  /* partition order limit of the block cost estimates */
#define FL_SEARCH_PORDER 5  /* partition order limit of the estimates that compare predictors */
#define FL_WCOV_BLOCK 128  /* samples per block of fl_wcov */
#define FL_SCREEN_PARTS 4  /* parts of a block for the energy estimate of window candidates */
#define FL_MAX_CAND 96     /* window candidates of a subframe: 27 windows, 3 orders each */

/* SSE2 versions of the hot loops (same results as the C code) */
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define FL_FLAC_SSE2 1
#endif

/* AVX2 versions too, used when the CPU has AVX2 (checked at run time; same results).
   FLAPUS_NO_AVX2 leaves them out. */
#if defined(FL_FLAC_SSE2) && !defined(FLAPUS_NO_AVX2) && (defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER))
#include <immintrin.h>
#define FL_FLAC_AVX2 1
#if defined(__GNUC__) || defined(__clang__)
#define FL_AVX2_FN __attribute__((target("avx2")))
#else
#include <intrin.h>
#define FL_AVX2_FN
#endif
#endif

/* 1 if the CPU has AVX2 and the operating system saves its registers. */
static int fl_cpu_avx2(void) {
#if defined(FL_FLAC_AVX2) && (defined(__GNUC__) || defined(__clang__))
   unsigned a, b, c, d, lo, hi;
   __asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
   if (a < 7) return 0;
   __asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
   if (!(c>>27&1) || !(c>>28&1)) return 0;  /* OSXSAVE, AVX */
   __asm__ __volatile__(".byte 0x0f, 0x01, 0xd0" : "=a"(lo), "=d"(hi) : "c"(0));  /* xgetbv */
   (void)hi;
   if ((lo&6) != 6) return 0;  /* XMM and YMM state */
   __asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
   return b>>5&1;
#elif defined(FL_FLAC_AVX2)
   int r[4];
   __cpuid(r, 0);
   if (r[0] < 7) return 0;
   __cpuid(r, 1);
   if (!(r[2]>>27&1) || !(r[2]>>28&1)) return 0;  /* OSXSAVE, AVX */
   if ((_xgetbv(0)&6) != 6) return 0;  /* XMM and YMM state */
   __cpuidex(r, 7, 0);
   return r[1]>>5&1;
#else
   return 0;
#endif
}

/* ---- Optional threads ---- */
#if !defined(FLAPUS_NO_THREADS) && defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#define FL_THREADS 1
#elif !defined(FLAPUS_NO_THREADS) && (defined(__unix__) || defined(__APPLE__))
#include <pthread.h>
#include <unistd.h>
#define FL_THREADS 2
#else
#define FL_THREADS 0
#endif
#define FL_MAX_THREADS 64
#define FL_THREAD_STACK (1<<20)  /* pthread stack: the search keeps about 60 KB of arrays on it,
                                    and musl's default is 128 KB */

/* A pool of threads that stay for the whole encoding: fl_pool_run() runs fn(ctx, t, nt) for
   t = 0..nt-1, t = 0 in the caller. The jobs take their items with fl_pool_next(), so a
   thread that is done early takes the next one. */
typedef struct fl_pool fl_pool;

typedef struct {
   fl_pool *p;
   int t;
} fl_pool_arg;

struct fl_pool {
   void (*fn)(void *ctx, int t, int nt);
   void *ctx;
   int nt;      /* threads of the current run */
   int size;    /* threads, the caller included */
   int stop, sync;  /* sync: the pthread mutex and conditions exist */
   long next;       /* next item of the current run */
   fl_pool_arg arg[FL_MAX_THREADS];
#if FL_THREADS == 1
   HANDLE th[FL_MAX_THREADS], go[FL_MAX_THREADS], done[FL_MAX_THREADS];
#elif FL_THREADS == 2
   pthread_t th[FL_MAX_THREADS];
   pthread_mutex_t m;
   pthread_cond_t go, done;
   int gen, pending;
#endif
};

#if FL_THREADS == 1
static DWORD WINAPI fl_pool_main(LPVOID arg) {
   fl_pool *p = ((fl_pool_arg*)arg)->p;
   int t = ((fl_pool_arg*)arg)->t;
   for (;;) {
      WaitForSingleObject(p->go[t], INFINITE);
      if (p->stop) return 0;
      p->fn(p->ctx, t, p->nt);
      SetEvent(p->done[t]);
   }
}
#elif FL_THREADS == 2
static void *fl_pool_main(void *arg) {
   fl_pool *p = ((fl_pool_arg*)arg)->p;
   int t = ((fl_pool_arg*)arg)->t, seen = 0;
   pthread_mutex_lock(&p->m);
   for (;;) {
      void (*fn)(void*, int, int);
      void *ctx;
      int nt;
      while (p->gen == seen && !p->stop) pthread_cond_wait(&p->go, &p->m);
      if (p->stop) break;
      /* read with gen, under the lock: a thread that wakes late must not see the next run */
      seen = p->gen;
      fn = p->fn;
      ctx = p->ctx;
      nt = p->nt;
      if (t >= nt) continue;
      pthread_mutex_unlock(&p->m);
      fn(ctx, t, nt);
      pthread_mutex_lock(&p->m);
      if (--p->pending == 0) pthread_cond_signal(&p->done);
   }
   pthread_mutex_unlock(&p->m);
   return NULL;
}
#endif

/* Starts up to n-1 threads (fewer if the system refuses more); p->size is then their
   number plus one. */
static void fl_pool_init(fl_pool *p, int n) {
   memset(p, 0, sizeof(*p));
   p->size = 1;
#if FL_THREADS == 1
   for (; p->size < n; p->size++) {
      int t = p->size;
      p->arg[t].p = p;
      p->arg[t].t = t;
      p->go[t] = CreateEvent(NULL, FALSE, FALSE, NULL);
      p->done[t] = CreateEvent(NULL, FALSE, FALSE, NULL);
      if (!p->go[t] || !p->done[t] || !(p->th[t] = CreateThread(NULL, 0, fl_pool_main, &p->arg[t], 0, NULL))) {
         if (p->go[t]) CloseHandle(p->go[t]);
         if (p->done[t]) CloseHandle(p->done[t]);
         break;
      }
   }
#elif FL_THREADS == 2
   pthread_attr_t attr;
   if (n <= 1) return;
   p->sync = 1;
   pthread_mutex_init(&p->m, NULL);
   pthread_cond_init(&p->go, NULL);
   pthread_cond_init(&p->done, NULL);
   pthread_attr_init(&attr);
   pthread_attr_setstacksize(&attr, FL_THREAD_STACK);
   for (; p->size < n; p->size++) {
      p->arg[p->size].p = p;
      p->arg[p->size].t = p->size;
      if (pthread_create(&p->th[p->size], &attr, fl_pool_main, &p->arg[p->size]) != 0) break;
   }
   pthread_attr_destroy(&attr);
#else
   (void)n;
#endif
}

static void fl_pool_free(fl_pool *p) {
   int t;
#if FL_THREADS == 1
   p->stop = 1;
   for (t = 1; t < p->size; t++) SetEvent(p->go[t]);
   for (t = 1; t < p->size; t++) {
      WaitForSingleObject(p->th[t], INFINITE);
      CloseHandle(p->th[t]);
      CloseHandle(p->go[t]);
      CloseHandle(p->done[t]);
   }
#elif FL_THREADS == 2
   if (!p->sync) return;
   pthread_mutex_lock(&p->m);
   p->stop = 1;
   pthread_cond_broadcast(&p->go);
   pthread_mutex_unlock(&p->m);
   for (t = 1; t < p->size; t++) pthread_join(p->th[t], NULL);
   pthread_mutex_destroy(&p->m);
   pthread_cond_destroy(&p->go);
   pthread_cond_destroy(&p->done);
   p->sync = 0;
#else
   (void)t;
#endif
   p->size = 1;
}

/* Runs fn(ctx, t, nt) for t = 0..nt-1 (nt at most p->size) and waits for all. */
static void fl_pool_run(fl_pool *p, void (*fn)(void*, int, int), void *ctx, int nt) {
#if FL_THREADS == 1
   int t;
#endif
   nt = FL_MAX(1, FL_MIN(nt, p->size));
#if FL_THREADS == 2
   if (p->sync) pthread_mutex_lock(&p->m);  /* the threads read the run under the lock */
#endif
   p->fn = fn;
   p->ctx = ctx;
   p->next = 0;
   p->nt = nt;
   if (nt == 1) {
#if FL_THREADS == 2
      if (p->sync) pthread_mutex_unlock(&p->m);
#endif
      fn(ctx, 0, 1);
      return;
   }
#if FL_THREADS == 1
   for (t = 1; t < nt; t++) SetEvent(p->go[t]);
   fn(ctx, 0, nt);
   WaitForMultipleObjects(nt-1, p->done+1, TRUE, INFINITE);
#elif FL_THREADS == 2
   p->pending = nt-1;
   p->gen++;
   pthread_cond_broadcast(&p->go);
   pthread_mutex_unlock(&p->m);
   fn(ctx, 0, nt);
   pthread_mutex_lock(&p->m);
   while (p->pending) pthread_cond_wait(&p->done, &p->m);
   pthread_mutex_unlock(&p->m);
#endif
}

/* The next item of the current run, for any of its threads. */
static int fl_pool_next(fl_pool *p) {
#if FL_THREADS == 1
   if (p->nt > 1) return (int)InterlockedIncrement(&p->next)-1;
#elif FL_THREADS == 2
   if (p->nt > 1) {
      int v;
      pthread_mutex_lock(&p->m);
      v = (int)p->next++;
      pthread_mutex_unlock(&p->m);
      return v;
   }
#endif
   return (int)p->next++;
}

static int fl_cpu_count(void) {
#if FL_THREADS == 1
   SYSTEM_INFO si;
   GetSystemInfo(&si);
   return (int)si.dwNumberOfProcessors;
#elif FL_THREADS == 2
   long n = sysconf(_SC_NPROCESSORS_ONLN);
   return n > 0 ? (int)n : 1;
#else
   return 1;
#endif
}

typedef struct {
   int max_order;     /* LPC order limit */
   int max_porder;    /* Rice partition order limit */
   int max_block;     /* block size limit */
   int unit;          /* block size grid for the search (0 = fixed block size) */
   int fixed_block;   /* block size when unit == 0 */
   int subdiv;        /* LPC windows: 1 = tukey(0.5), else as flac's subdivide_tukey(subdiv) */
   int picks;         /* LPC orders tried per window: the best by prediction error */
   int prec_range;    /* coefficient precisions tried around the default (99 = outward while they
                         help) */
   int ls;            /* covariance method candidates */
   int irls;          /* IRLS iterations */
   int climb;         /* hill climbing passes */
   int dp_search;     /* block costs: 0 = quick estimate from prefix sums, 1 = light search */
   int refine;        /* second search near the first one's block boundaries: distance in units */
   int thin;          /* first search without the blocks of 3*2^a units (needs refine) */
   int screen;        /* window candidates tried, those with the lowest energy estimate (0 = all) */
   int one_mode;      /* stereo: full search only for the decorrelation the quick estimate picks */
   int estimate;      /* report the estimated instead of the exact subframe size */
} fl_flac_cfg;

static void fl_flac_level(fl_flac_cfg *c, int level, int lax, int rate) {
   static const fl_flac_cfg levels[9] = {
      /* order porder block unit fixed sub picks prec ls irls climb dp refine thin screen one */
      {8, 6, 4608, 0, 4096, 1, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
      {12, 8, 4608, 0, 4096, 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0},
      {12, 8, 4608, 1024, 4096, 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0},
      {12, 8, 4608, 512, 4096, 3, 1, 99, 0, 0, 0, 0, 0, 0, 0, 1, 0},
      {12, 8, 4608, 256, 4096, 3, 1, 99, 0, 0, 0, 0, 1, 1, 0, 1, 0},
      {12, 8, 4608, 256, 4096, 4, 1, 99, 0, 0, 0, 0, 1, 1, 3, 1, 0},
      {12, 8, 4608, 256, 4096, 5, 1, 99, 0, 4, 0, 0, 1, 1, 3, 1, 0},
      {12, 8, 4608, 256, 4096, 5, 3, 99, 0, 4, 0, 0, 1, 1, 0, 1, 0},
      {12, 8, 4608, 256, 4096, 5, 3, 99, 1, 8, 8, 0, 1, 0, 0, 0, 0}};
   *c = levels[level];
   if (lax) {
      if (c->max_order > 8) c->max_order = 32;
      c->max_porder = 15;
      c->max_block = rate > 48000 ? 32768 : 16384;
   } else if (rate > 48000) c->max_block = 16384;
   /* the quick estimate misjudges long blocks and high orders */
   if (lax || rate > 48000) c->dp_search = 1;
   if (rate > 48000) {
      if (c->max_order == 12) c->max_order = 32;
   }
   if (c->unit && rate > 48000) {
      /* a coarser grid above 48 kHz: 5-8 times faster, the size changes by about 0.01 % */
      int u = c->max_block/(level >= 7 ? 16 : 8);
      if (c->unit < u) c->unit = u;
   }
}

/* ---- Bit writer (MSB first) ---- */
typedef struct {
   unsigned char *buf;
   size_t cap, len;
   fl_u64 acc;
   int n;
} fl_bw;

static int fl_bw_reserve(fl_bw *w, size_t bytes) {
   if (w->len+bytes > w->cap) {
      size_t cap = w->cap ? w->cap : 1<<16;
      unsigned char *nb;
      while (cap < w->len+bytes) cap *= 2;
      if (!(nb = (unsigned char*)realloc(w->buf, cap))) return -1;
      w->buf = nb;
      w->cap = cap;
   }
   return 0;
}

static void fl_bw_put(fl_bw *w, fl_u32 v, int k) {
   if (k == 0) return;
   if (k < 32) v &= (1u<<k)-1;
   w->acc = w->acc<<k|v;
   w->n += k;
   while (w->n >= 8) {
      w->n -= 8;
      w->buf[w->len++] = (unsigned char)(w->acc>>w->n);
   }
}

static void fl_bw_put_signed(fl_bw *w, fl_i32 v, int k) {
   if (k > 32) {
      /* 33-bit side channel of 32-bit audio: the sign extension first */
      fl_bw_put(w, v < 0 ? (1u<<(k-32))-1 : 0, k-32);
      k = 32;
   }
   fl_bw_put(w, (fl_u32)v, k);
}

static void fl_bw_zeros(fl_bw *w, fl_u32 q) {
   while (q >= 32) {
      fl_bw_put(w, 0, 32);
      q -= 32;
   }
   fl_bw_put(w, 0, (int)q);
}

static void fl_bw_align(fl_bw *w) {
   if (w->n) fl_bw_put(w, 0, 8-w->n);
}

/* Number of bits needed for x (0 for 0). */
static int fl_bitlen(fl_u32 x) {
#if defined(__GNUC__)
   return x ? 32-__builtin_clz(x) : 0;
#else
   return fl_ilog(x);
#endif
}

/* ---- Rice coding ---- */
static fl_u32 fl_zz(fl_i32 r) { return ((fl_u32)r<<1)^(fl_u32)(r>>31); }

/* Starting Rice parameter of a partition: bit length of min(s/n, 2^32-1) minus 1 for s > n,
   else 0, without the 64-bit division. */
static int fl_rice_k0(fl_u64 s, fl_u32 n) {
   int t;
   if (s <= n) return 0;
#if defined(__GNUC__)
   t = 64-__builtin_clzll(s)-fl_bitlen(n);
#else
   t = (s>>32 ? 32+fl_bitlen((fl_u32)(s>>32)) : fl_bitlen((fl_u32)s))-fl_bitlen(n);
#endif
   if (((fl_u64)n<<t) > s) t--;
   return t > 31 ? 31 : t;
}

/* Estimated bits of one partition with parameter k: n*(k+1)+(max(s-corr, 0)>>k), where
   corr = n*(2^k-1)/2 rounded down; exact for k == 0. */
static fl_u64 fl_rice_q(fl_u64 s, fl_u64 corr, int k) { return s > corr ? (s-corr)>>k : 0; }

/* Best estimated cost of a partition (Rice parameter k0 or k0+1, or escape). Without the
   floor the cost n*(k+1)+(s-corr)/2^k is lowest at k0 or k0+1, and at k0+1 if
   2s > n*(2^(k0+2)-1). An escape stores at most 31 bits per sample. */
static fl_u64 fl_rice_part_est(fl_u64 s, fl_u32 n, fl_u32 umax, int kmax) {
   fl_u64 best, c;
   int k, eb;
   if (n == 0) return 0;
   k = fl_rice_k0(s, n);
   if (k < kmax && 2*s > ((fl_u64)n<<(k+2))-n) k++;
   if (k > kmax) k = kmax;
   best = (fl_u64)n*(k+1)+fl_rice_q(s, (((fl_u64)n<<k)-n)>>1, k);
   if ((eb = fl_bitlen(umax)) > 31) return best;
   c = 5+(fl_u64)n*eb;
   return c < best ? c : best;
}

typedef struct {
   fl_u64 *sum;
   fl_u32 *umax;
} fl_rice_ws;

/* Highest usable partition order for a block of n samples and predictor order. */
static int fl_rice_max_porder(int n, int order, int limit) {
   int p = limit;
   while (p > 0 && (((n>>p)<<p) != n || (n>>p) <= order)) p--;
   return p;
}

/* Best estimate over the partition orders pmax..0 from the sums and ORs of the finest
   partitions in ws (see fl_rice_estimate for best). */
static fl_u64 fl_rice_levels(fl_rice_ws *ws, int n, int order, int pmax, int kmax, fl_u64 best) {
   int parts = 1<<pmax, p, pbits = kmax > 14 ? 5 : 4;
   for (;;) {
      fl_u64 tot = 6+(fl_u64)parts*pbits;
      /* partition costs only add up: stop the level once it cannot win */
      for (p = 0; p < parts && tot < best; p++) {
         fl_u32 cnt = (fl_u32)((n>>pmax)-(p == 0 ? order : 0));
         tot += fl_rice_part_est(ws->sum[p], cnt, ws->umax[p], kmax);
      }
      if (tot < best) best = tot;
      if (pmax == 0) break;
      pmax--;
      parts >>= 1;
      for (p = 0; p < parts; p++) {
         ws->sum[p] = ws->sum[2*p]+ws->sum[2*p+1];
         ws->umax[p] = ws->umax[2*p]|ws->umax[2*p+1];
      }
   }
   return best;
}

/* Fast estimate of the residual bits (including the residual header). Estimates of limit or
   more are not computed to the end: the result is then limit. */
static fl_u64 fl_rice_estimate(fl_rice_ws *ws, const fl_u32 *u, int n, int order, int max_porder, int kmax, fl_u64 limit) {
   int pmax, parts, p, i, psize;
   const fl_u32 *q = u;
   while (max_porder > 0 && (n>>max_porder) < 16) max_porder--;
   pmax = fl_rice_max_porder(n, order, max_porder);
   parts = 1<<pmax;
   psize = n>>pmax;
   /* finest level sums (four independent sums: integer addition, so the order is free) */
   for (p = 0; p < parts; p++) {
      int cnt = p == 0 ? psize-order : psize;
      fl_u64 s0 = 0, s1 = 0, s2 = 0, s3 = 0;
      fl_u32 m0 = 0, m1 = 0, m2 = 0, m3 = 0;
#ifdef FL_FLAC_SSE2
      __m128i vs0 = _mm_setzero_si128(), vs1 = vs0, vm = vs0, z = vs0;
      fl_u64 t2[2];
      for (i = 0; i+3 < cnt; i += 4) {
         __m128i v = _mm_loadu_si128((const __m128i*)(q+i));
         vm = _mm_or_si128(vm, v);
         vs0 = _mm_add_epi64(vs0, _mm_unpacklo_epi32(v, z));
         vs1 = _mm_add_epi64(vs1, _mm_unpackhi_epi32(v, z));
      }
      _mm_storeu_si128((__m128i*)t2, _mm_add_epi64(vs0, vs1));
      s0 = t2[0];
      s1 = t2[1];
      vm = _mm_or_si128(vm, _mm_shuffle_epi32(vm, _MM_SHUFFLE(1, 0, 3, 2)));
      vm = _mm_or_si128(vm, _mm_shuffle_epi32(vm, _MM_SHUFFLE(2, 3, 0, 1)));
      m0 = (fl_u32)_mm_cvtsi128_si32(vm);
#else
      for (i = 0; i+3 < cnt; i += 4) {
         s0 += q[i];
         s1 += q[i+1];
         s2 += q[i+2];
         s3 += q[i+3];
         m0 |= q[i];
         m1 |= q[i+1];
         m2 |= q[i+2];
         m3 |= q[i+3];
      }
#endif
      for (; i < cnt; i++) {
         s0 += q[i];
         m0 |= q[i];
      }
      q += cnt;
      ws->sum[p] = (s0+s1)+(s2+s3);
      ws->umax[p] = (m0|m1)|(m2|m3);  /* OR has the same bit length as the maximum */
   }
   return fl_rice_levels(ws, n, order, pmax, kmax, limit);
}

/* fl_rice_estimate from prefix sums of u (the sum of u[a..b) is U[b]-U[a]), without escapes;
   with shift for u>>shift. */
static fl_u64 fl_rice_estimate_sums(fl_rice_ws *ws, const fl_u64 *U, int shift, int n, int order, int max_porder, int kmax, fl_u64 limit) {
   int pmax, p, psize;
   while (max_porder > 0 && (n>>max_porder) < 16) max_porder--;
   pmax = fl_rice_max_porder(n, order, max_porder);
   psize = n>>pmax;
   for (p = 0; p < 1<<pmax; p++) {
      ws->sum[p] = (U[(p+1)*psize-order]-U[p ? p*psize-order : 0])>>shift;
      ws->umax[p] = 0xFFFFFFFF;
   }
   return fl_rice_levels(ws, n, order, pmax, kmax, limit);
}

/* Limit for an estimate that only has to beat best after header bits. */
static fl_u64 fl_est_limit(fl_u64 best, fl_u64 header) { return best > header ? best-header : 0; }

/* Exact Rice coding plan of a residual. */
typedef struct {
   int porder, method;
   int *k;     /* parameter per partition; escapes are stored as -1-bits */
} fl_rice_plan;

static fl_u64 fl_rice_part_exact(const fl_u32 *u, fl_u32 n, int k) {
   fl_u64 s = (fl_u64)n*(k+1);
   fl_u32 i;
   for (i = 0; i < n; i++) s += u[i]>>k;
   return s;
}

/* Best exact parameter (or escape, at most 31 bits) of one partition; returns bits without the
   parameter field. */
static fl_u64 fl_rice_part_best(const fl_u32 *u, fl_u32 n, int kmax, int *kout) {
   fl_u64 s = 0, best, c;
   fl_u32 m = 0, i;
   int k, k0, eb;
   if (n == 0) {
      *kout = 0;
      return 0;
   }
   for (i = 0; i < n; i++) {
      s += u[i];
      m |= u[i];
   }
   k0 = fl_rice_k0(s, n);
   if (k0 > kmax) k0 = kmax;
   best = fl_rice_part_exact(u, n, k0);
   *kout = k0;
   for (k = k0-1; k >= 0 && (c = fl_rice_part_exact(u, n, k)) < best; k--) {
      best = c;
      *kout = k;
   }
   if (*kout == k0)
      for (k = k0+1; k <= kmax && (c = fl_rice_part_exact(u, n, k)) < best; k++) {
         best = c;
         *kout = k;
      }
   eb = fl_bitlen(m);
   c = 5+(fl_u64)n*eb;
   if (eb <= 31 && c < best) {
      best = c;
      *kout = -1-eb;
   }
   return best;
}

/* fl_rice_part_best from the partition's masked sums: L[k] = sum of (u mod 2^k) for k < B,
   L[B] = sum of u, all u < 2^B. Then the sum of u>>k is (L[B]-L[k])>>k. */
static fl_u64 fl_rice_part_best_L(const fl_u64 *L, int B, fl_u32 m, fl_u32 n, int kmax, int *kout) {
   fl_u64 best, c;
   int k, k0, eb;
   if (n == 0) {
      *kout = 0;
      return 0;
   }
#define FL_RCOST(k) ((fl_u64)n*((k)+1)+((k) < B ? (L[B]-L[k])>>(k) : 0))
   k0 = fl_rice_k0(L[B], n);
   if (k0 > kmax) k0 = kmax;
   best = FL_RCOST(k0);
   *kout = k0;
   for (k = k0-1; k >= 0 && (c = FL_RCOST(k)) < best; k--) {
      best = c;
      *kout = k;
   }
   if (*kout == k0)
      for (k = k0+1; k <= kmax && (c = FL_RCOST(k)) < best; k++) {
         best = c;
         *kout = k;
      }
#undef FL_RCOST
   eb = fl_bitlen(m);
   c = 5+(fl_u64)n*eb;
   if (eb <= 31 && c < best) {
      best = c;
      *kout = -1-eb;
   }
   return best;
}

/* L[b] = sum of (u mod 2^b) for b < B and L[B] = sum of u (all u < 2^B), from the number of
   u with bit j set: L[b] = sum over j < b of count_j*2^j. */
static void fl_masked_sums(const fl_u32 *u, int n, int B, fl_u64 *L) {
   fl_u32 cnt[32];
   fl_u64 acc = 0;
   int i = 0, b;
#ifdef FL_FLAC_SSE2
   __m128i vc[32], one = _mm_set1_epi32(1);
   for (b = 0; b < B; b++) vc[b] = _mm_setzero_si128();
   for (; i+3 < n; i += 4) {
      __m128i v = _mm_loadu_si128((const __m128i*)(u+i));
      for (b = 0; b < B; b++) vc[b] = _mm_add_epi32(vc[b], _mm_and_si128(_mm_srli_epi32(v, b), one));
   }
   for (b = 0; b < B; b++) {
      fl_u32 t[4];
      _mm_storeu_si128((__m128i*)t, vc[b]);
      cnt[b] = t[0]+t[1]+t[2]+t[3];
   }
#else
   for (b = 0; b < B; b++) cnt[b] = 0;
#endif
   for (; i < n; i++)
      for (b = 0; b < B; b++) cnt[b] += u[i]>>b&1;
   for (b = 0; b < B; b++) {
      L[b] = acc;
      acc += (fl_u64)cnt[b]<<b;
   }
   L[B] = acc;
}

/* Exact plan: best partition order and parameters (method 0 and 1 compared). With room in
   L (FL_RICE_L entries), the masked sums of the finest partitions (fl_masked_sums) give
   every parameter of every partition order without another pass. */
#define FL_RICE_L (2*256*33)
static fl_u64 fl_rice_exact(fl_rice_plan *plan, int *tmp, fl_u64 *L, fl_u32 *lor, const fl_u32 *u, int n, int order,
                            int max_porder, int allow_rice2) {
   int pmax = fl_rice_max_porder(n, order, max_porder), method, p, j;
   fl_u64 best = ~(fl_u64)0;
   fl_u32 all = 0;
   int i, B, fparts = 1<<pmax;
   for (i = 0; i < n-order; i++) all |= u[i];
   B = fl_bitlen(all);
   /* below 2^15, k = 14 costs at most as much as any larger k, so Rice2 cannot win */
   if (B <= 15) allow_rice2 = 0;
   if (2*fparts <= 512 && 2*fparts*(B+1) <= FL_RICE_L) {
      /* heap order: level p starts at 2^p-1, the halves of j are 2j+1 and 2j+2 */
      int psize = n>>pmax, b;
      const fl_u32 *q = u;
      for (j = 0; j < fparts; j++) {
         int cnt = psize-(j == 0 ? order : 0), at = fparts-1+j;
         fl_u64 *Lj = L+(size_t)at*(B+1);
         fl_u32 o = 0;
         for (i = 0; i < cnt; i++) o |= q[i];
         lor[at] = o;
         fl_masked_sums(q, cnt, B, Lj);
         q += cnt;
      }
      for (j = fparts-2; j >= 0; j--) {
         fl_u64 *Lj = L+(size_t)j*(B+1), *La = L+(size_t)(2*j+1)*(B+1), *Lb = La+(B+1);
         for (b = 0; b <= B; b++) Lj[b] = La[b]+Lb[b];
         lor[j] = lor[2*j+1]|lor[2*j+2];
      }
      for (method = 0; method <= allow_rice2; method++) {
         int kmax = method ? 30 : 14, pbits = method ? 5 : 4;
         for (p = 0; p <= pmax; p++) {
            int np = 1<<p, ps = n>>p, at = np-1;
            fl_u64 tot = 6+(fl_u64)np*pbits;
            for (j = 0; j < np && tot < best; j++)
               tot += fl_rice_part_best_L(L+(size_t)(at+j)*(B+1), B, lor[at+j], (fl_u32)(ps-(j == 0 ? order : 0)), kmax, &tmp[j]);
            if (tot < best) {
               best = tot;
               plan->porder = p;
               plan->method = method;
               memcpy(plan->k, tmp, sizeof(int)*np);
            }
         }
      }
      return best;
   }
   for (method = 0; method <= allow_rice2; method++) {
      int kmax = method ? 30 : 14, pbits = method ? 5 : 4;
      for (p = 0; p <= pmax; p++) {
         int parts = 1<<p, psize = n>>p;
         const fl_u32 *q = u;
         fl_u64 tot = 6+(fl_u64)parts*pbits;
         for (j = 0; j < parts && tot < best; j++) {
            fl_u32 cnt = (fl_u32)(psize-(j == 0 ? order : 0));
            tot += fl_rice_part_best(q, cnt, kmax, &tmp[j]);
            q += cnt;
         }
         if (tot < best) {
            best = tot;
            plan->porder = p;
            plan->method = method;
            memcpy(plan->k, tmp, sizeof(int)*parts);
         }
      }
   }
   return best;
}

static void fl_rice_write(fl_bw *w, const fl_rice_plan *plan, const fl_i32 *res, int n, int order) {
   int parts = 1<<plan->porder, psize = n>>plan->porder, pbits = plan->method ? 5 : 4, j, i = order;
   fl_bw_put(w, plan->method, 2);
   fl_bw_put(w, plan->porder, 4);
   for (j = 0; j < parts; j++) {
      int k = plan->k[j], end = (j+1)*psize;
      if (k < 0) {
         int eb = -1-k;
         fl_bw_put(w, (1u<<pbits)-1, pbits);
         fl_bw_put(w, eb, 5);
         for (; i < end; i++) fl_bw_put_signed(w, res[i], eb);
      } else {
         fl_bw_put(w, k, pbits);
         for (; i < end; i++) {
            fl_u32 v = fl_zz(res[i]), q = v>>k;
            if (q+1+k <= 32) fl_bw_put(w, (1u<<k|(v&((1u<<k)-1))), (int)q+1+k);
            else {
               fl_bw_zeros(w, q);
               fl_bw_put(w, 1, 1);
               fl_bw_put(w, v, k);
            }
         }
      }
   }
}

/* ---- Subframe description ---- */
typedef struct {
   int type;       /* 0 constant, 1 verbatim, 2 fixed, 3 LPC */
   int order, wasted, prec, shift;
   fl_i32 coef[FL_FLAC_MAX_ORDER];
   fl_u64 bits;    /* exact size of the subframe */
   int porder, method;
   const int *k;   /* Rice plan of the residual (NULL = make it when writing) */
} fl_sf;

/* Per-thread work space for the subframe search. */
typedef struct {
   int cap;
   fl_i32 *x, *res;
   fl_i16 *x16, *x16l;   /* x in 16-bit parts for fl_lpc_sums (see fl_fill_x16) */
   fl_u32 *u;
   fl_i64 *acc, *acc2;
   double *xd, *wx, *wt, *e;
   fl_rice_ws rws;
   fl_rice_plan plan;
   int *ktmp;
   fl_u64 *rl;     /* fl_rice_exact's masked sums */
   fl_u32 *rlor;
   double *wcov;   /* fl_lpc_ls's work space */
   double *scov;   /* covariance matrices of the parts of the block (screening) */
   double *cand;   /* window candidates (screening) */
   int avx2;       /* use the AVX2 versions */
} fl_ws;

static void fl_ws_free(fl_ws *w) {
   free(w->x);
   free(w->x16);
   free(w->x16l);
   free(w->res);
   free(w->u);
   free(w->acc);
   free(w->acc2);
   free(w->xd);
   free(w->wx);
   free(w->wt);
   free(w->e);
   free(w->rws.sum);
   free(w->rws.umax);
   free(w->plan.k);
   free(w->ktmp);
   free(w->rl);
   free(w->rlor);
   free(w->wcov);
   free(w->scov);
   free(w->cand);
   memset(w, 0, sizeof(*w));
}

static int fl_ws_alloc(fl_ws *w, int n, int max_porder) {
   int parts = 1<<max_porder;
   if (n <= w->cap) return 0;
   fl_ws_free(w);
   w->cap = n;
   n += FL_SLACK;
   w->x = (fl_i32*)calloc(n, sizeof(fl_i32));
   w->x16 = (fl_i16*)calloc(n, sizeof(fl_i16));
   w->x16l = (fl_i16*)calloc(n, sizeof(fl_i16));
   w->res = (fl_i32*)malloc(sizeof(fl_i32)*n);
   w->u = (fl_u32*)malloc(sizeof(fl_u32)*n);
   w->acc = (fl_i64*)malloc(sizeof(fl_i64)*n);
   w->acc2 = (fl_i64*)malloc(sizeof(fl_i64)*n);
   w->xd = (double*)calloc(n, sizeof(double));
   w->wx = (double*)malloc(sizeof(double)*n);
   w->wt = (double*)malloc(sizeof(double)*n);
   w->e = (double*)malloc(sizeof(double)*n);
   w->rws.sum = (fl_u64*)malloc(sizeof(fl_u64)*parts);
   w->rws.umax = (fl_u32*)malloc(sizeof(fl_u32)*parts);
   w->plan.k = (int*)malloc(sizeof(int)*parts);
   w->ktmp = (int*)malloc(sizeof(int)*parts);
   w->rl = (fl_u64*)malloc(sizeof(fl_u64)*FL_RICE_L);
   w->rlor = (fl_u32*)malloc(sizeof(fl_u32)*512);
   w->wcov = (double*)malloc(sizeof(double)*FL_FLAC_MAX_ORDER*FL_WCOV_BLOCK);
   w->scov = (double*)malloc(sizeof(double)*FL_SCREEN_PARTS*(FL_FLAC_MAX_ORDER+1)*(FL_FLAC_MAX_ORDER+1));
   w->cand = (double*)malloc(sizeof(double)*FL_MAX_CAND*FL_FLAC_MAX_ORDER);
   return w->x && w->x16 && w->x16l && w->res && w->u && w->acc && w->acc2 && w->xd && w->wx && w->wt && w->e &&
          w->rws.sum && w->rws.umax && w->plan.k && w->ktmp && w->rl && w->rlor && w->wcov && w->scov &&
          w->cand ? 0 : -1;
}

/* ---- Prediction ---- */

#ifdef FL_FLAC_AVX2
/* fl_fixed_residual for bps <= 27, 8 samples at a time (the same 32-bit arithmetic). */
static FL_AVX2_FN void fl_fixed_residual_avx2(const fl_i32 *x, int n, int order, fl_i32 *r, fl_u32 *u) {
   int i = order;
   for (; i+7 < n; i += 8) {
      __m256i x0 = _mm256_loadu_si256((const __m256i*)(x+i)), v;
      if (order == 0) v = x0;
      else {
         __m256i x1 = _mm256_loadu_si256((const __m256i*)(x+i-1));
         if (order == 1) v = _mm256_sub_epi32(x0, x1);
         else {
            __m256i x2 = _mm256_loadu_si256((const __m256i*)(x+i-2));
            if (order == 2) v = _mm256_add_epi32(_mm256_sub_epi32(x0, _mm256_slli_epi32(x1, 1)), x2);
            else {
               __m256i x3 = _mm256_loadu_si256((const __m256i*)(x+i-3)), d = _mm256_sub_epi32(x1, x2);
               if (order == 3) v = _mm256_sub_epi32(_mm256_sub_epi32(x0, _mm256_add_epi32(_mm256_slli_epi32(d, 1), d)), x3);
               else {
                  __m256i x4 = _mm256_loadu_si256((const __m256i*)(x+i-4)), x2s = _mm256_slli_epi32(x2, 1);
                  v = _mm256_sub_epi32(x0, _mm256_slli_epi32(_mm256_add_epi32(x1, x3), 2));
                  v = _mm256_add_epi32(_mm256_add_epi32(v, _mm256_add_epi32(_mm256_slli_epi32(x2s, 1), x2s)), x4);
               }
            }
         }
      }
      if (r) _mm256_storeu_si256((__m256i*)(r+i), v);
      _mm256_storeu_si256((__m256i*)(u+i-order), _mm256_xor_si256(_mm256_slli_epi32(v, 1), _mm256_srai_epi32(v, 31)));
   }
   for (; i < n; i++) {
      fl_i32 v;
      switch (order) {
      case 0: v = x[i]; break;
      case 1: v = x[i]-x[i-1]; break;
      case 2: v = x[i]-2*x[i-1]+x[i-2]; break;
      case 3: v = x[i]-3*(x[i-1]-x[i-2])-x[i-3]; break;
      default: v = x[i]-4*(x[i-1]+x[i-3])+6*x[i-2]+x[i-4]; break;
      }
      if (r) r[i] = v;
      u[i-order] = fl_zz(v);
   }
}
#endif

/* Fixed predictor residual r and its zigzag values u[i-order]; returns 0 if a residual does
   not fit in 32 bits. For bps <= 27 every residual and partial sum is below 2^30 in
   magnitude, so 32-bit arithmetic is exact. r may be NULL with avx2 and bps <= 27. */
static int fl_fixed_residual(const fl_i32 *x, int n, int order, int bps, fl_i32 *r, fl_u32 *u, int avx2) {
   int i;
#ifdef FL_FLAC_AVX2
   if (avx2 && bps <= 27) {
      for (i = 0; i < order && r; i++) r[i] = x[i];
      fl_fixed_residual_avx2(x, n, order, r, u);
      return 1;
   }
#else
   (void)avx2;
#endif
   for (i = 0; i < order; i++) r[i] = x[i];
   if (bps <= 27) {
      fl_i32 v;
      switch (order) {
      case 0:
         for (i = 0; i < n; i++) {
            r[i] = x[i];
            u[i] = fl_zz(x[i]);
         }
         break;
      case 1:
         for (i = 1; i < n; i++) {
            v = x[i]-x[i-1];
            r[i] = v;
            u[i-1] = fl_zz(v);
         }
         break;
      case 2:
         for (i = 2; i < n; i++) {
            v = x[i]-2*x[i-1]+x[i-2];
            r[i] = v;
            u[i-2] = fl_zz(v);
         }
         break;
      case 3:
         for (i = 3; i < n; i++) {
            v = x[i]-3*(x[i-1]-x[i-2])-x[i-3];
            r[i] = v;
            u[i-3] = fl_zz(v);
         }
         break;
      default:
         for (i = 4; i < n; i++) {
            v = x[i]-4*(x[i-1]+x[i-3])+6*x[i-2]+x[i-4];
            r[i] = v;
            u[i-4] = fl_zz(v);
         }
         break;
      }
      return 1;
   }
   for (i = order; i < n; i++) {
      fl_i64 p;
      switch (order) {
      case 0: p = 0; break;
      case 1: p = x[i-1]; break;
      case 2: p = 2*(fl_i64)x[i-1]-x[i-2]; break;
      case 3: p = 3*((fl_i64)x[i-1]-x[i-2])+x[i-3]; break;
      default: p = 4*((fl_i64)x[i-1]+x[i-3])-6*(fl_i64)x[i-2]-x[i-4]; break;
      }
      p = x[i]-p;
      if (p > 0x7FFFFFFF || p < -0x7FFFFFFF) return 0;
      r[i] = (fl_i32)p;
      u[i-order] = fl_zz((fl_i32)p);
   }
   return 1;
}

#ifdef FL_FLAC_AVX2
/* fl_lpc_sums modes 3 and 4 with 16 sums at a time, as the SSE2 code: into acc, or (u not
   NULL, shift >= 1) on to the residual u of x as fl_lpc_residual_avx2 makes it, in one pass. */
static FL_AVX2_FN void fl_lpc_pairs_avx2(const fl_i16 *x16, const fl_i16 *x16l, int n, const fl_i32 *c, int order, int mode,
                                         fl_i64 *acc, const fl_i32 *x, int shift, fl_u32 *u) {
   __m256i cv[FL_FLAC_MAX_ORDER/2+1], z = _mm256_setzero_si256();
   __m128i sh = _mm_cvtsi32_si128(shift);
   int i, j, np = order/2;
   for (j = 0; j < np; j++) cv[j] = _mm256_set1_epi32((fl_i32)((fl_u32)(fl_u16)c[2*j+1]<<16|(fl_u16)c[2*j]));
   if (order&1) cv[np] = _mm256_set1_epi32((fl_i32)(fl_u16)c[order-1]);
   for (i = order; i < n; i += 16) {
      __m256i h0 = z, h1 = z, va, vb, v;
      for (j = 0; j < np; j++) {
         const fl_i16 *ph = x16+i-1-2*j;
         va = _mm256_loadu_si256((const __m256i*)ph);
         vb = _mm256_loadu_si256((const __m256i*)(ph-1));
         h0 = _mm256_add_epi32(h0, _mm256_madd_epi16(_mm256_unpacklo_epi16(va, vb), cv[j]));
         h1 = _mm256_add_epi32(h1, _mm256_madd_epi16(_mm256_unpackhi_epi16(va, vb), cv[j]));
      }
      if (order&1) {
         va = _mm256_loadu_si256((const __m256i*)(x16+i-order));
         h0 = _mm256_add_epi32(h0, _mm256_madd_epi16(_mm256_unpacklo_epi16(va, z), cv[np]));
         h1 = _mm256_add_epi32(h1, _mm256_madd_epi16(_mm256_unpackhi_epi16(va, z), cv[np]));
      }
      if (mode == 4) {
         __m256i l0 = z, l1 = z;
         for (j = 0; j < np; j++) {
            const fl_i16 *pl = x16l+i-1-2*j;
            va = _mm256_loadu_si256((const __m256i*)pl);
            vb = _mm256_loadu_si256((const __m256i*)(pl-1));
            l0 = _mm256_add_epi32(l0, _mm256_madd_epi16(_mm256_unpacklo_epi16(va, vb), cv[j]));
            l1 = _mm256_add_epi32(l1, _mm256_madd_epi16(_mm256_unpackhi_epi16(va, vb), cv[j]));
         }
         if (order&1) {
            va = _mm256_loadu_si256((const __m256i*)(x16l+i-order));
            l0 = _mm256_add_epi32(l0, _mm256_madd_epi16(_mm256_unpacklo_epi16(va, z), cv[np]));
            l1 = _mm256_add_epi32(l1, _mm256_madd_epi16(_mm256_unpackhi_epi16(va, z), cv[np]));
         }
         h0 = _mm256_add_epi32(_mm256_slli_epi32(h0, 15), l0);
         h1 = _mm256_add_epi32(_mm256_slli_epi32(h1, 15), l1);
      }
      /* unpack works per 128-bit lane: h0 holds the sums 0-3 and 8-11, h1 the sums 4-7 and 12-15 */
      if (u) {
         v = _mm256_sub_epi32(_mm256_loadu_si256((const __m256i*)(x+i)), _mm256_sra_epi32(_mm256_permute2x128_si256(h0, h1, 0x20), sh));
         _mm256_storeu_si256((__m256i*)(u+i-order), _mm256_xor_si256(_mm256_slli_epi32(v, 1), _mm256_srai_epi32(v, 31)));
         v = _mm256_sub_epi32(_mm256_loadu_si256((const __m256i*)(x+i+8)), _mm256_sra_epi32(_mm256_permute2x128_si256(h0, h1, 0x31), sh));
         _mm256_storeu_si256((__m256i*)(u+i+8-order), _mm256_xor_si256(_mm256_slli_epi32(v, 1), _mm256_srai_epi32(v, 31)));
      } else {
         _mm256_storeu_si256((__m256i*)(acc+i), _mm256_cvtepi32_epi64(_mm256_castsi256_si128(h0)));
         _mm256_storeu_si256((__m256i*)(acc+i+4), _mm256_cvtepi32_epi64(_mm256_castsi256_si128(h1)));
         _mm256_storeu_si256((__m256i*)(acc+i+8), _mm256_cvtepi32_epi64(_mm256_extracti128_si256(h0, 1)));
         _mm256_storeu_si256((__m256i*)(acc+i+12), _mm256_cvtepi32_epi64(_mm256_extracti128_si256(h1, 1)));
      }
   }
}

/* fl_lpc_sums modes 1, 3 and 4 with 16 sums at a time (the same sums). */
static FL_AVX2_FN void fl_lpc_sums_avx2(const double *xd, const fl_i16 *x16, const fl_i16 *x16l, int n, const fl_i32 *c,
                                        int order, int mode, fl_i64 *acc) {
   int i, j;
   if (mode == 1) {
      /* the sums are integers below 2^51: adding 1.5*2^52 puts them in the low bits */
      const __m256d mg = _mm256_set1_pd(6755399441055744.0);
      const __m256i mgi = _mm256_castpd_si256(mg);
      for (i = order; i < n; i += 16) {
         __m256d a0 = _mm256_setzero_pd(), a1 = a0, a2 = a0, a3 = a0;
         for (j = 0; j < order; j++) {
            const double *h = xd+i-1-j;
            __m256d cj = _mm256_set1_pd((double)c[j]);
            a0 = _mm256_add_pd(a0, _mm256_mul_pd(cj, _mm256_loadu_pd(h)));
            a1 = _mm256_add_pd(a1, _mm256_mul_pd(cj, _mm256_loadu_pd(h+4)));
            a2 = _mm256_add_pd(a2, _mm256_mul_pd(cj, _mm256_loadu_pd(h+8)));
            a3 = _mm256_add_pd(a3, _mm256_mul_pd(cj, _mm256_loadu_pd(h+12)));
         }
         _mm256_storeu_si256((__m256i*)(acc+i), _mm256_sub_epi64(_mm256_castpd_si256(_mm256_add_pd(a0, mg)), mgi));
         _mm256_storeu_si256((__m256i*)(acc+i+4), _mm256_sub_epi64(_mm256_castpd_si256(_mm256_add_pd(a1, mg)), mgi));
         _mm256_storeu_si256((__m256i*)(acc+i+8), _mm256_sub_epi64(_mm256_castpd_si256(_mm256_add_pd(a2, mg)), mgi));
         _mm256_storeu_si256((__m256i*)(acc+i+12), _mm256_sub_epi64(_mm256_castpd_si256(_mm256_add_pd(a3, mg)), mgi));
      }
   } else {
      fl_lpc_pairs_avx2(x16, x16l, n, c, order, mode, acc, NULL, 0, NULL);
   }
}
#endif

/* Unshifted LPC prediction sums acc[i] = sum c[j]*x[i-1-j] for i >= order. mode 0: the sum
   fits in 32 bits (wrapping 32-bit arithmetic is exact), 3: the same with 16-bit samples
   (x16 = x) and coefficients, two taps at a time, 4 (SSE2): the same with x = x16*2^15+x16l,
   1: double is exact (xd = x as double), 2: 64-bit. Modes 0, 1, 3 and 4 read and write up
   to 255 entries past n (buffers have FL_SLACK). */
static void fl_lpc_sums(const fl_i32 *x, const double *xd, const fl_i16 *x16, const fl_i16 *x16l, int n,
                        const fl_i32 *c, int order, int mode, fl_i64 *acc, int avx2) {
   int i, j, k;
#ifdef FL_FLAC_AVX2
   if (avx2 && (mode == 1 || mode >= 3)) {
      fl_lpc_sums_avx2(xd, x16, x16l, n, c, order, mode, acc);
      return;
   }
#else
   (void)avx2;
#endif
#ifdef FL_FLAC_SSE2
   if (mode == 4) {
      /* like mode 3 for the high and the low parts; the parts fit pmaddwd the same way */
      __m128i cv[FL_FLAC_MAX_ORDER/2+1], z = _mm_setzero_si128();
      int np = order/2;
      for (j = 0; j < np; j++) cv[j] = _mm_set1_epi32((fl_i32)((fl_u32)(fl_u16)c[2*j+1]<<16|(fl_u16)c[2*j]));
      if (order&1) cv[np] = _mm_set1_epi32((fl_i32)(fl_u16)c[order-1]);
      for (i = order; i < n; i += 8) {
         __m128i h0 = z, h1 = z, l0 = z, l1 = z, a, sg;
         for (j = 0; j < np; j++) {
            const fl_i16 *ph = x16+i-1-2*j, *pl = x16l+i-1-2*j;
            __m128i va = _mm_loadu_si128((const __m128i*)ph), vb = _mm_loadu_si128((const __m128i*)(ph-1));
            __m128i la = _mm_loadu_si128((const __m128i*)pl), lb = _mm_loadu_si128((const __m128i*)(pl-1));
            h0 = _mm_add_epi32(h0, _mm_madd_epi16(_mm_unpacklo_epi16(va, vb), cv[j]));
            h1 = _mm_add_epi32(h1, _mm_madd_epi16(_mm_unpackhi_epi16(va, vb), cv[j]));
            l0 = _mm_add_epi32(l0, _mm_madd_epi16(_mm_unpacklo_epi16(la, lb), cv[j]));
            l1 = _mm_add_epi32(l1, _mm_madd_epi16(_mm_unpackhi_epi16(la, lb), cv[j]));
         }
         if (order&1) {
            __m128i va = _mm_loadu_si128((const __m128i*)(x16+i-order)), la = _mm_loadu_si128((const __m128i*)(x16l+i-order));
            h0 = _mm_add_epi32(h0, _mm_madd_epi16(_mm_unpacklo_epi16(va, z), cv[np]));
            h1 = _mm_add_epi32(h1, _mm_madd_epi16(_mm_unpackhi_epi16(va, z), cv[np]));
            l0 = _mm_add_epi32(l0, _mm_madd_epi16(_mm_unpacklo_epi16(la, z), cv[np]));
            l1 = _mm_add_epi32(l1, _mm_madd_epi16(_mm_unpackhi_epi16(la, z), cv[np]));
         }
         a = _mm_add_epi32(_mm_slli_epi32(h0, 15), l0);
         sg = _mm_srai_epi32(a, 31);
         _mm_storeu_si128((__m128i*)(acc+i), _mm_unpacklo_epi32(a, sg));
         _mm_storeu_si128((__m128i*)(acc+i+2), _mm_unpackhi_epi32(a, sg));
         a = _mm_add_epi32(_mm_slli_epi32(h1, 15), l1);
         sg = _mm_srai_epi32(a, 31);
         _mm_storeu_si128((__m128i*)(acc+i+4), _mm_unpacklo_epi32(a, sg));
         _mm_storeu_si128((__m128i*)(acc+i+6), _mm_unpackhi_epi32(a, sg));
      }
      return;
   }
#else
   (void)x16l;
#endif
   if (mode == 3) {
      /* |c*x| <= 2^29, so a pair of products fits in 32 bits even for the stale samples
         past n; the sums wrap like mode 0 */
#ifdef FL_FLAC_SSE2
      /* 8 sums at a time: pmaddwd on the pairs (x[i-1-j], x[i-2-j]) and (c[j], c[j+1]) */
      __m128i cv[FL_FLAC_MAX_ORDER/2+1], z = _mm_setzero_si128();
      int np = order/2;
      for (j = 0; j < np; j++) cv[j] = _mm_set1_epi32((fl_i32)((fl_u32)(fl_u16)c[2*j+1]<<16|(fl_u16)c[2*j]));
      if (order&1) cv[np] = _mm_set1_epi32((fl_i32)(fl_u16)c[order-1]);
      for (i = order; i < n; i += 8) {
         __m128i a0 = z, a1 = z, sg;
         for (j = 0; j < np; j++) {
            const fl_i16 *h0 = x16+i-1-2*j;
            __m128i va = _mm_loadu_si128((const __m128i*)h0), vb = _mm_loadu_si128((const __m128i*)(h0-1));
            a0 = _mm_add_epi32(a0, _mm_madd_epi16(_mm_unpacklo_epi16(va, vb), cv[j]));
            a1 = _mm_add_epi32(a1, _mm_madd_epi16(_mm_unpackhi_epi16(va, vb), cv[j]));
         }
         if (order&1) {
            __m128i va = _mm_loadu_si128((const __m128i*)(x16+i-order));
            a0 = _mm_add_epi32(a0, _mm_madd_epi16(_mm_unpacklo_epi16(va, z), cv[np]));
            a1 = _mm_add_epi32(a1, _mm_madd_epi16(_mm_unpackhi_epi16(va, z), cv[np]));
         }
         sg = _mm_srai_epi32(a0, 31);
         _mm_storeu_si128((__m128i*)(acc+i), _mm_unpacklo_epi32(a0, sg));
         _mm_storeu_si128((__m128i*)(acc+i+2), _mm_unpackhi_epi32(a0, sg));
         sg = _mm_srai_epi32(a1, 31);
         _mm_storeu_si128((__m128i*)(acc+i+4), _mm_unpacklo_epi32(a1, sg));
         _mm_storeu_si128((__m128i*)(acc+i+6), _mm_unpackhi_epi32(a1, sg));
      }
#else
      fl_u32 t[256];
      for (i = order; i < n; i += 256) {
         for (k = 0; k < 256; k++) t[k] = 0;
         for (j = 0; j+1 < order; j += 2) {
            const fl_i16 *h0 = x16+i-1-j, *h1 = x16+i-2-j;
            fl_i32 c0 = c[j], c1 = c[j+1];
            for (k = 0; k < 256; k++) t[k] += (fl_u32)(c0*h0[k]+c1*h1[k]);
         }
         if (j < order) {
            const fl_i16 *h0 = x16+i-1-j;
            fl_i32 c0 = c[j];
            for (k = 0; k < 256; k++) t[k] += (fl_u32)(c0*h0[k]);
         }
         for (k = 0; k < 256; k++) acc[i+k] = (fl_i32)t[k];
      }
#endif
   } else if (mode == 0) {
      fl_u32 t[256];
      for (i = order; i < n; i += 256) {
         for (k = 0; k < 256; k++) t[k] = 0;
         for (j = 0; j < order; j++) {
            const fl_i32 *h = x+i-1-j;
            fl_u32 cj = (fl_u32)c[j];
            for (k = 0; k < 256; k++) t[k] += cj*(fl_u32)h[k];
         }
         for (k = 0; k < 256; k++) acc[i+k] = (fl_i32)t[k];
      }
   } else if (mode == 1) {
      /* 8 sums at a time in registers, the taps in the inner loop */
      for (i = order; i < n; i += 8) {
#ifdef FL_FLAC_SSE2
         /* the sums are integers below 2^51: adding 1.5*2^52 puts them in the low bits */
         const __m128d mg = _mm_set1_pd(6755399441055744.0);
         const __m128i mgi = _mm_castpd_si128(mg);
         __m128d a0 = _mm_setzero_pd(), a1 = a0, a2 = a0, a3 = a0;
         for (j = 0; j < order; j++) {
            const double *h = xd+i-1-j;
            __m128d cj = _mm_set1_pd((double)c[j]);
            a0 = _mm_add_pd(a0, _mm_mul_pd(cj, _mm_loadu_pd(h)));
            a1 = _mm_add_pd(a1, _mm_mul_pd(cj, _mm_loadu_pd(h+2)));
            a2 = _mm_add_pd(a2, _mm_mul_pd(cj, _mm_loadu_pd(h+4)));
            a3 = _mm_add_pd(a3, _mm_mul_pd(cj, _mm_loadu_pd(h+6)));
         }
         _mm_storeu_si128((__m128i*)(acc+i), _mm_sub_epi64(_mm_castpd_si128(_mm_add_pd(a0, mg)), mgi));
         _mm_storeu_si128((__m128i*)(acc+i+2), _mm_sub_epi64(_mm_castpd_si128(_mm_add_pd(a1, mg)), mgi));
         _mm_storeu_si128((__m128i*)(acc+i+4), _mm_sub_epi64(_mm_castpd_si128(_mm_add_pd(a2, mg)), mgi));
         _mm_storeu_si128((__m128i*)(acc+i+6), _mm_sub_epi64(_mm_castpd_si128(_mm_add_pd(a3, mg)), mgi));
#else
         double t[8] = {0, 0, 0, 0, 0, 0, 0, 0};
         for (j = 0; j < order; j++) {
            const double *h = xd+i-1-j;
            double cj = c[j];
            for (k = 0; k < 8; k++) t[k] += cj*h[k];
         }
         for (k = 0; k < 8; k++) acc[i+k] = (fl_i64)t[k];
#endif
      }
   } else {
      for (i = order; i < n; i++) {
         fl_i64 sum = 0;
         const fl_i32 *h = x+i-1;
         for (j = 0; j < order; j++) sum += (fl_i64)c[j]*h[-j];
         acc[i] = sum;
      }
   }
}

/* Arithmetic mode for fl_lpc_sums: |sum| < order*2^(prec-1)*2^(bps-1) < 2^(need-2). */
static int fl_lpc_mode(int bps, int prec, int order) {
   int need = bps+prec+fl_bitlen(order);
#ifdef FL_FLAC_SSE2
   if (need <= 33) return bps <= 16 ? 3 : 4;
#else
   if (need <= 33) return bps <= 16 ? 3 : 0;
#endif
   return need <= 53 ? 1 : 2;
}

/* The 16-bit parts of x for modes 3 (bps <= 16: x16 = x) and 4 (x16 = x>>15, x16l = x&0x7FFF). */
static void fl_fill_x16_parts(fl_i16 *x16, fl_i16 *x16l, const fl_i32 *x, int n, int bps) {
   int i = 0;
   if (bps <= 16) {
#ifdef FL_FLAC_SSE2
      for (; i+3 < n; i += 4) {
         __m128i v = _mm_loadu_si128((const __m128i*)(x+i));
         _mm_storel_epi64((__m128i*)(x16+i), _mm_packs_epi32(v, v));
      }
#endif
      for (; i < n; i++) x16[i] = (fl_i16)x[i];
   }
#ifdef FL_FLAC_SSE2
   else if (bps <= 27) {
      __m128i m = _mm_set1_epi32(0x7FFF);
      for (; i+3 < n; i += 4) {
         __m128i v = _mm_loadu_si128((const __m128i*)(x+i)), h = _mm_srai_epi32(v, 15), l = _mm_and_si128(v, m);
         _mm_storel_epi64((__m128i*)(x16+i), _mm_packs_epi32(h, h));
         _mm_storel_epi64((__m128i*)(x16l+i), _mm_packs_epi32(l, l));
      }
      for (; i < n; i++) {
         x16[i] = (fl_i16)(x[i]>>15);
         x16l[i] = (fl_i16)(x[i]&0x7FFF);
      }
   }
#endif
}

static void fl_fill_x16(fl_ws *ws, const fl_i32 *x, int n, int bps) { fl_fill_x16_parts(ws->x16, ws->x16l, x, n, bps); }

#ifdef FL_FLAC_AVX2
/* The 32-bit part of fl_lpc_residual, 8 samples at a time. */
static FL_AVX2_FN void fl_lpc_residual_avx2(const fl_i32 *x, int n, int order, int shift, const fl_i64 *acc, fl_u32 *u) {
   __m256i lows = _mm256_setr_epi32(0, 2, 4, 6, 1, 3, 5, 7);
   __m128i sh = _mm_cvtsi32_si128(shift);
   int i = order;
   for (; i+7 < n; i += 8) {
      /* the low halves of eight 64-bit sums */
      __m256i a = _mm256_permutevar8x32_epi32(_mm256_loadu_si256((const __m256i*)(acc+i)), lows);
      __m256i b = _mm256_permutevar8x32_epi32(_mm256_loadu_si256((const __m256i*)(acc+i+4)), lows);
      __m256i v = _mm256_sub_epi32(_mm256_loadu_si256((const __m256i*)(x+i)), _mm256_sra_epi32(_mm256_permute2x128_si256(a, b, 0x20), sh));
      _mm256_storeu_si256((__m256i*)(u+i-order), _mm256_xor_si256(_mm256_slli_epi32(v, 1), _mm256_srai_epi32(v, 31)));
   }
   for (; i < n; i++) u[i-order] = fl_zz(x[i]-((fl_i32)acc[i]>>shift));
}
#endif

#ifdef FL_FLAC_AVX2
/* The 64-bit part of fl_lpc_residual, 4 samples at a time (the same results). */
static FL_AVX2_FN int fl_lpc_residual64_avx2(const fl_i32 *x, int n, int order, int shift, const fl_i64 *acc, fl_u32 *u) {
   __m256i lows = _mm256_setr_epi32(0, 2, 4, 6, 1, 3, 5, 7), z = _mm256_setzero_si256(), bad = z;
   __m256i lim = _mm256_set1_epi64x(0x7FFFFFFF);
   __m128i sh = _mm_cvtsi32_si128(shift);
   fl_i64 b = 0, t[4];
   int i = order;
   for (; i+3 < n; i += 4) {
      /* arithmetic shift of 64-bit lanes: logical shift with the sign flipped around it */
      __m256i a = _mm256_loadu_si256((const __m256i*)(acc+i)), sg = _mm256_cmpgt_epi64(z, a);
      __m256i v = _mm256_sub_epi64(_mm256_cvtepi32_epi64(_mm_loadu_si128((const __m128i*)(x+i))),
                                   _mm256_xor_si256(_mm256_srl_epi64(_mm256_xor_si256(a, sg), sh), sg));
      __m128i v32 = _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(v, lows));
      bad = _mm256_or_si256(bad, _mm256_srli_epi64(_mm256_add_epi64(v, lim), 32));  /* outside [-2^31+1, 2^31-1] */
      _mm_storeu_si128((__m128i*)(u+i-order), _mm_xor_si128(_mm_slli_epi32(v32, 1), _mm_srai_epi32(v32, 31)));
   }
   _mm256_storeu_si256((__m256i*)t, bad);
   b = t[0]|t[1]|t[2]|t[3];
   for (; i < n; i++) {
      fl_i64 v = x[i]-(acc[i]>>shift);
      b |= (v+0x7FFFFFFF)>>32;
      u[i-order] = fl_zz((fl_i32)v);
   }
   return b == 0;
}
#endif

/* Zigzag residual u[i-order] from prediction sums; returns 0 on 32-bit overflow. With
   mode 0, 3 or 4 sums (|acc| < 2^31, bps <= 27) and shift >= 1 the residual cannot overflow
   and is computed in 32 bits. */
static int fl_lpc_residual(const fl_i32 *x, int n, int order, int shift, int mode, const fl_i64 *acc, fl_u32 *u, int avx2) {
   int i = order;
   fl_i64 bad = 0;
#ifdef FL_FLAC_AVX2
   if (avx2 && (mode == 0 || mode >= 3) && shift >= 1) {
      fl_lpc_residual_avx2(x, n, order, shift, acc, u);
      return 1;
   }
#else
   (void)avx2;
#endif
   if ((mode == 0 || mode >= 3) && shift >= 1) {
#ifdef FL_FLAC_SSE2
      __m128i sh = _mm_cvtsi32_si128(shift);
      for (; i+3 < n; i += 4) {
         /* the low halves of four 64-bit sums */
         __m128i lo = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i*)(acc+i)), _MM_SHUFFLE(2, 0, 2, 0));
         __m128i hi = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i*)(acc+i+2)), _MM_SHUFFLE(2, 0, 2, 0));
         __m128i v = _mm_sub_epi32(_mm_loadu_si128((const __m128i*)(x+i)), _mm_sra_epi32(_mm_unpacklo_epi64(lo, hi), sh));
         _mm_storeu_si128((__m128i*)(u+i-order), _mm_xor_si128(_mm_slli_epi32(v, 1), _mm_srai_epi32(v, 31)));
      }
#endif
      for (; i < n; i++) u[i-order] = fl_zz(x[i]-((fl_i32)acc[i]>>shift));
      return 1;
   }
#ifdef FL_FLAC_AVX2
   if (avx2) return fl_lpc_residual64_avx2(x, n, order, shift, acc, u);
#endif
   for (; i < n; i++) {
      fl_i64 v = x[i]-(acc[i]>>shift);
      bad |= (v+0x7FFFFFFF)>>32;  /* nonzero outside [-2^31+1, 2^31-1] */
      u[i-order] = fl_zz((fl_i32)v);
   }
   return bad == 0;
}

/* Levinson-Durbin: lpc[o-1][0..o-1] for every order o <= max_order; err[o] prediction error. */
static int fl_levinson(const double *R, int max_order, double lpc[][FL_FLAC_MAX_ORDER], double *err) {
   double a[FL_FLAC_MAX_ORDER+1], t[FL_FLAC_MAX_ORDER+1], e = R[0];
   int i, j, o;
   if (!(e > 0)) return 0;
   a[0] = 1;
   for (o = 1; o <= max_order; o++) {
      double k = -R[o];
      for (j = 1; j < o; j++) k -= a[j]*R[o-j];
      k /= e;
      if (!(k > -1.0 && k < 1.0)) return o-1;
      for (j = 1; j < o; j++) t[j] = a[j]+k*a[o-j];
      for (j = 1; j < o; j++) a[j] = t[j];
      a[o] = k;
      e *= 1-k*k;
      if (!(e > 0)) e = R[0]*1e-15;
      for (i = 0; i < o; i++) lpc[o-1][i] = -a[i+1];
      err[o] = e;
   }
   return max_order;
}

/* Quantizes coefficients like libFLAC (error feedback). Returns 0 if not representable. */
static int fl_quantize(const double *lp, int order, int prec, fl_i32 *q, int *shift_out) {
   double cmax = 0, err = 0;
   int i, log2cmax, shift, qmax = (1<<(prec-1))-1, qmin = -qmax-1;
   for (i = 0; i < order; i++) cmax = FL_MAX(cmax, fabs(lp[i]));
   if (!(cmax > 0)) return 0;
   frexp(cmax, &log2cmax);
   shift = prec-1-log2cmax;
   if (shift > 15) shift = 15;
   if (shift < 0) return 0;
   for (i = 0; i < order; i++) {
      long v;
      err += lp[i]*(1<<shift);
      v = lround(err);
      if (v > qmax) v = qmax;
      else if (v < qmin) v = qmin;
      err -= v;
      q[i] = (fl_i32)v;
   }
   *shift_out = shift;
   return 1;
}

/* Tukey window with tapers of p/2 of the length at each end, p = 0.5/parts. */
static void fl_window(double *w, int n, int parts) {
   int np = (int)(0.5/parts/2*n), i;
   for (i = 0; i < n; i++) w[i] = 1;
   for (i = 0; i < np; i++) w[i] = w[n-1-i] = 0.5-0.5*fl_cos(FL_PI*(i+1)/(np+1));
}

/* Window cache keyed by (length, parts). */
typedef struct {
   int n, parts;
   double *w;
} fl_wcache_entry;

#define FL_WCACHE 128
typedef struct {
   fl_wcache_entry e[FL_WCACHE];
   int next;
} fl_wcache;

static const double *fl_window_get(fl_wcache *c, int n, int parts) {
   int i;
   fl_wcache_entry *e;
   for (i = 0; i < FL_WCACHE; i++)
      if (c->e[i].w && c->e[i].n == n && c->e[i].parts == parts) return c->e[i].w;
   e = &c->e[c->next];
   c->next = (c->next+1)%FL_WCACHE;
   free(e->w);
   e->w = (double*)malloc(sizeof(double)*n);
   if (!e->w) return NULL;
   e->n = n;
   e->parts = parts;
   fl_window(e->w, n, parts);
   return e->w;
}

static void fl_wcache_free(fl_wcache *c) {
   int i;
   for (i = 0; i < FL_WCACHE; i++) free(c->e[i].w);
}

#ifdef FL_FLAC_AVX2
/* fl_autocorr for four lags k, k+4, k+8, k+12 at a time. These lags see x[i] in the same
   lane, so every lane (s0-s3) adds the same products in the same order. */
static FL_AVX2_FN void fl_autocorr_avx2(const double *x, int n, int lags, double *R) {
   int k0, g, i, i0, k;
   for (k0 = 0; k0 <= lags; k0 += k0%4 == 3 ? 13 : 1) {
      __m256d a[4];
      double t[4];
      int ng = FL_MIN(4, (lags-k0)/4+1), top = k0+4*(ng-1);
      for (g = 0; g < 4; g++) a[g] = _mm256_setzero_pd();
      /* the first products of the smaller lags, then all lags together */
      for (g = 0; g < ng-1; g++)
         for (i = k0+4*g; i < top && i+3 < n; i += 4)
            a[g] = _mm256_add_pd(a[g], _mm256_mul_pd(_mm256_loadu_pd(x+i), _mm256_loadu_pd(x+i-k0-4*g)));
      for (i = top; i+3 < n; i += 4) {
         __m256d xi = _mm256_loadu_pd(x+i);
         a[0] = _mm256_add_pd(a[0], _mm256_mul_pd(xi, _mm256_loadu_pd(x+i-k0)));
         if (ng > 1) a[1] = _mm256_add_pd(a[1], _mm256_mul_pd(xi, _mm256_loadu_pd(x+i-k0-4)));
         if (ng > 2) a[2] = _mm256_add_pd(a[2], _mm256_mul_pd(xi, _mm256_loadu_pd(x+i-k0-8)));
         if (ng > 3) a[3] = _mm256_add_pd(a[3], _mm256_mul_pd(xi, _mm256_loadu_pd(x+i-k0-12)));
      }
      /* where fl_autocorr's loop of lag k stops: i0, or k itself if it does not start */
      for (i0 = k0; i0+3 < n; i0 += 4);
      for (g = 0; g < ng; g++) {
         double s0, s1, s2, s3;
         k = k0+4*g;
         _mm256_storeu_pd(t, a[g]);
         s0 = t[0];
         s1 = t[1];
         s2 = t[2];
         s3 = t[3];
         for (i = FL_MAX(i0, k); i < n; i++) s0 += x[i]*x[i-k];
         R[k] = (s0+s1)+(s2+s3);
      }
   }
}
#endif

static void fl_autocorr(const double *x, int n, int lags, double *R, int avx2) {
   int k, i;
#ifdef FL_FLAC_AVX2
   if (avx2) {
      fl_autocorr_avx2(x, n, lags, R);
      return;
   }
#else
   (void)avx2;
#endif
   for (k = 0; k <= lags; k++) {
      double s0 = 0, s1 = 0, s2 = 0, s3 = 0;
#ifdef FL_FLAC_SSE2
      /* lanes (s0, s1) and (s2, s3): the same products and sums in the same order */
      __m128d a01 = _mm_setzero_pd(), a23 = a01;
      double t4[4];
      for (i = k; i+3 < n; i += 4) {
         a01 = _mm_add_pd(a01, _mm_mul_pd(_mm_loadu_pd(x+i), _mm_loadu_pd(x+i-k)));
         a23 = _mm_add_pd(a23, _mm_mul_pd(_mm_loadu_pd(x+i+2), _mm_loadu_pd(x+i+2-k)));
      }
      _mm_storeu_pd(t4, a01);
      _mm_storeu_pd(t4+2, a23);
      s0 = t4[0];
      s1 = t4[1];
      s2 = t4[2];
      s3 = t4[3];
#else
      for (i = k; i+3 < n; i += 4) {
         s0 += x[i]*x[i-k];
         s1 += x[i+1]*x[i+1-k];
         s2 += x[i+2]*x[i+2-k];
         s3 += x[i+3]*x[i+3-k];
      }
#endif
      for (; i < n; i++) s0 += x[i]*x[i-k];
      R[k] = (s0+s1)+(s2+s3);
   }
}

/* Solves the weighted least squares normal equations for one order by Cholesky.
   phi: order x order matrix (row stride FL_FLAC_MAX_ORDER), psi: right side. */
static int fl_cholesky_solve(double phi[][FL_FLAC_MAX_ORDER], const double *psi, int order, double *a) {
   double L[FL_FLAC_MAX_ORDER][FL_FLAC_MAX_ORDER], y[FL_FLAC_MAX_ORDER], ridge = 0;
   int i, j, k;
   for (i = 0; i < order; i++) ridge += phi[i][i];
   ridge = ridge/order*1e-9+1e-9;
   for (i = 0; i < order; i++) {
      for (j = 0; j <= i; j++) {
         double s = phi[i][j]+(i == j ? ridge : 0);
         for (k = 0; k < j; k++) s -= L[i][k]*L[j][k];
         if (i == j) {
            if (!(s > 0)) return 0;
            L[i][i] = sqrt(s);
         } else L[i][j] = s/L[j][j];
      }
   }
   for (i = 0; i < order; i++) {
      double s = psi[i];
      for (k = 0; k < i; k++) s -= L[i][k]*y[k];
      y[i] = s/L[i][i];
   }
   for (i = order-1; i >= 0; i--) {
      double s = y[i];
      for (k = i+1; k < order; k++) s -= L[k][i]*a[k];
      a[i] = s/L[i][i];
   }
   return 1;
}

/* d[i] = a[i]*b[i]. */
static void fl_mul(double *d, const double *a, const double *b, int n) {
   int i = 0;
#ifdef FL_FLAC_SSE2
   for (; i+1 < n; i += 2) _mm_storeu_pd(d+i, _mm_mul_pd(_mm_loadu_pd(a+i), _mm_loadu_pd(b+i)));
#endif
   for (; i < n; i++) d[i] = a[i]*b[i];
}

/* fl_lpc_ls's sums psi[i] = sum wt[t]*x[t-1-i]*x[t] and phi[i][j] = sum
   wt[t]*x[t-1-i]*x[t-1-j] (j <= i), t = order..n-1, in blocks of FL_WCOV_BLOCK samples (wx:
   wt[t]*x[t-1-i] of the block). Each sum is added in 4 lanes (t-order mod 4) and then as
   (0+1)+(2+3), so the C and AVX2 code give the same results. */
/* wx for the block of len samples from t0, zeros up to L: wt[t]*x[t-1-i] for each i < order. */
static void fl_wcov_window(const double *x, const double *wt, int t0, int len, int L, int order, double *wx) {
   int i, m;
   for (i = 0; i < order; i++) {
      double *r = wx+i*FL_WCOV_BLOCK;
      fl_mul(r, wt+t0, x+t0-1-i, len);
      for (m = len; m < L; m++) r[m] = 0;
   }
}

#ifdef FL_FLAC_AVX2
static FL_AVX2_FN void fl_wcov_avx2(const double *x, const double *wt, int n, int order, double *wx,
                                    double phi[][FL_FLAC_MAX_ORDER], double *psi) {
   __m256d ap[FL_FLAC_MAX_ORDER*(FL_FLAC_MAX_ORDER+1)/2], aq[FL_FLAC_MAX_ORDER];
   int i, j, k, t0, m;
   for (i = 0; i < order; i++) aq[i] = _mm256_setzero_pd();
   for (k = 0; k < order*(order+1)/2; k++) ap[k] = _mm256_setzero_pd();
   for (t0 = order; t0 < n; t0 += FL_WCOV_BLOCK) {
      int len = FL_MIN(FL_WCOV_BLOCK, n-t0), L = (len+3)&~3;
      fl_wcov_window(x, wt, t0, len, L, order, wx);
      for (i = 0, k = 0; i < order; i++) {
         const double *r = wx+i*FL_WCOV_BLOCK;
         __m256d q = aq[i];
         for (m = 0; m < L; m += 4) q = _mm256_add_pd(q, _mm256_mul_pd(_mm256_loadu_pd(r+m), _mm256_loadu_pd(x+t0+m)));
         aq[i] = q;
         /* four sums at a time: each addition waits for the one before it in the same sum */
         for (j = 0; j+3 <= i; j += 4, k += 4) {
            const double *xj = x+t0-1-j;
            __m256d a0 = ap[k], a1 = ap[k+1], a2 = ap[k+2], a3 = ap[k+3];
            for (m = 0; m < L; m += 4) {
               __m256d v = _mm256_loadu_pd(r+m);
               a0 = _mm256_add_pd(a0, _mm256_mul_pd(v, _mm256_loadu_pd(xj+m)));
               a1 = _mm256_add_pd(a1, _mm256_mul_pd(v, _mm256_loadu_pd(xj+m-1)));
               a2 = _mm256_add_pd(a2, _mm256_mul_pd(v, _mm256_loadu_pd(xj+m-2)));
               a3 = _mm256_add_pd(a3, _mm256_mul_pd(v, _mm256_loadu_pd(xj+m-3)));
            }
            ap[k] = a0;
            ap[k+1] = a1;
            ap[k+2] = a2;
            ap[k+3] = a3;
         }
         for (; j <= i; j++, k++) {
            const double *xj = x+t0-1-j;
            __m256d a = ap[k];
            for (m = 0; m < L; m += 4) a = _mm256_add_pd(a, _mm256_mul_pd(_mm256_loadu_pd(r+m), _mm256_loadu_pd(xj+m)));
            ap[k] = a;
         }
      }
   }
   for (i = 0, k = 0; i < order; i++) {
      double t4[4];
      _mm256_storeu_pd(t4, aq[i]);
      psi[i] = (t4[0]+t4[1])+(t4[2]+t4[3]);
      for (j = 0; j <= i; j++, k++) {
         _mm256_storeu_pd(t4, ap[k]);
         phi[i][j] = (t4[0]+t4[1])+(t4[2]+t4[3]);
      }
   }
}
#endif

static void fl_wcov(const double *x, const double *wt, int n, int order, double *wx, double phi[][FL_FLAC_MAX_ORDER],
                    double *psi, int avx2) {
   double ap[FL_FLAC_MAX_ORDER*(FL_FLAC_MAX_ORDER+1)/2][4], aq[FL_FLAC_MAX_ORDER][4];
   int i, j, k, l, t0, m;
#ifdef FL_FLAC_AVX2
   if (avx2) {
      fl_wcov_avx2(x, wt, n, order, wx, phi, psi);
      return;
   }
#else
   (void)avx2;
#endif
   memset(ap, 0, sizeof(ap[0])*(order*(order+1)/2));
   memset(aq, 0, sizeof(aq[0])*order);
   for (t0 = order; t0 < n; t0 += FL_WCOV_BLOCK) {
      int len = FL_MIN(FL_WCOV_BLOCK, n-t0), L = (len+3)&~3;
      fl_wcov_window(x, wt, t0, len, L, order, wx);
      for (i = 0, k = 0; i < order; i++) {
         const double *r = wx+i*FL_WCOV_BLOCK;
         for (m = 0; m < L; m += 4)
            for (l = 0; l < 4; l++) aq[i][l] += r[m+l]*x[t0+m+l];
         for (j = 0; j <= i; j++, k++) {
            const double *xj = x+t0-1-j;
            double a0 = ap[k][0], a1 = ap[k][1], a2 = ap[k][2], a3 = ap[k][3];
            for (m = 0; m < L; m += 4) {
               a0 += r[m]*xj[m];
               a1 += r[m+1]*xj[m+1];
               a2 += r[m+2]*xj[m+2];
               a3 += r[m+3]*xj[m+3];
            }
            ap[k][0] = a0;
            ap[k][1] = a1;
            ap[k][2] = a2;
            ap[k][3] = a3;
         }
      }
   }
   for (i = 0, k = 0; i < order; i++) {
      psi[i] = (aq[i][0]+aq[i][1])+(aq[i][2]+aq[i][3]);
      for (j = 0; j <= i; j++, k++) phi[i][j] = (ap[k][0]+ap[k][1])+(ap[k][2]+ap[k][3]);
   }
}

/* Weighted covariance-method LPC of the given order (weights wt); wx: work space of
   FL_FLAC_MAX_ORDER*FL_WCOV_BLOCK doubles. x is read up to 3 entries past n. */
static int fl_lpc_ls(const double *x, const double *wt, int n, int order, double *a, double *wx, int avx2) {
   double phi[FL_FLAC_MAX_ORDER][FL_FLAC_MAX_ORDER], psi[FL_FLAC_MAX_ORDER];
   int i, j;
   if (n <= order*2) return 0;
   fl_wcov(x, wt, n, order, wx, phi, psi, avx2);
   for (i = 0; i < order; i++)
      for (j = i+1; j < order; j++) phi[i][j] = phi[j][i];
   return fl_cholesky_solve(phi, psi, order, a);
}

/* Unweighted covariance method for every order up to P: phi_ij = sum x[t-1-i]x[t-1-j],
   t = P..n-1, built from its first row with the shift recursion. a[o-1] gets order o.
   Returns the highest order solved. */
static int fl_lpc_ls_all(const double *x, int n, int P, double a[][FL_FLAC_MAX_ORDER]) {
   double phi[FL_FLAC_MAX_ORDER][FL_FLAC_MAX_ORDER], psi[FL_FLAC_MAX_ORDER];
   int i, j, t, o, got = 0;
   if (n <= P*2) return 0;
   for (j = 0; j < P; j++) {
      double s0 = 0, s1 = 0;
      for (t = P; t < n; t++) {
         s0 += x[t-1]*x[t-1-j];
         s1 += x[t]*x[t-1-j];
      }
      phi[0][j] = s0;
      psi[j] = s1;
   }
   for (i = 1; i < P; i++)
      for (j = i; j < P; j++)
         phi[i][j] = phi[i-1][j-1]+x[P-1-i]*x[P-1-j]-x[n-1-i]*x[n-1-j];
   for (i = 0; i < P; i++)
      for (j = 0; j < i; j++) phi[i][j] = phi[j][i];
   for (o = 1; o <= P; o++)
      if (fl_cholesky_solve(phi, psi, o, a[o-1])) got = o;
      else break;
   return got;
}

/* ---- Prefix sums for the block size search ----
   Rectangular-window autocorrelations of any block come from prefix sums over the
   segment: P[k][i] = sum over m < i of y[m]*y[m-k], y = x scaled to at most 20 bits. Rice
   estimates of the fixed residuals come from U[o][i] = sum over m < i of fu[o][m]. */
#define FL_DP_ORDER 12  /* order limit of the quick estimate; fl_prefix_p_avx2 assumes 12 */
#define FL_DP_SLOT (2*FL_DP_ORDER+1)

typedef struct {
   /* P only within FL_DP_ORDER of the block boundaries (multiples of step, and len): one
      slot of FL_DP_SLOT entries per boundary, see fl_prefix_slot */
   fl_i64 *P[FL_DP_ORDER+1];
   fl_u64 *U[5];
   fl_i64 *y;   /* y after 16 zeros */
   int cap, has_u, avx2, len, nb;
   int base;    /* position of the segment in the batch: index i here is base+i there */
   /* quick estimate: the samples in 16-bit parts (fl_fill_x16), and per step the OR of the
      samples, the first sample and whether all are equal */
   fl_i16 *x16, *x16l;
   fl_i32 *sor, *sfirst;
   char *seq;
   fl_i16 *x16d;   /* 17-27 bits: the samples as 16 bits, valid where fits16 */
   char *fits16;   /* per step: 17-27 bits, all samples fit in 16 bits */
   int step;
} fl_prefix;

/* Index in P[k] of position c, a block boundary; positions c-FL_DP_ORDER..c+FL_DP_ORDER
   follow in order. */
static size_t fl_prefix_slot(const fl_prefix *pf, int c) {
   return (size_t)(c == pf->len ? pf->nb-1 : c/pf->step)*FL_DP_SLOT+FL_DP_ORDER;
}

/* Positions lo..m-1 of slot b that the window of slot b-1 has passed (the last two
   boundaries can be close): copied from slot b-1. */
static void fl_prefix_overlap(fl_prefix *pf, int b, int lo, int m) {
   int k, i, c = FL_MIN(b*pf->step, pf->len), c0 = (b-1)*pf->step;
   for (k = 0; k <= FL_DP_ORDER; k++)
      for (i = lo; i < m; i++) pf->P[k][(size_t)b*FL_DP_SLOT+FL_DP_ORDER+i-c] = pf->P[k][(size_t)(b-1)*FL_DP_SLOT+FL_DP_ORDER+i-c0];
}

#ifdef FL_FLAC_AVX2
/* fl_prefix_p with AVX2 (exact 64-bit sums: the same entries). a0, a1 and a2 hold the
   lags 3..0, 7..4 and 11..8 in load order, without lane permutes; lag 12 is a scalar sum. */
static FL_AVX2_FN void fl_prefix_p_avx2(fl_prefix *pf) {
   __m256i a0 = _mm256_setzero_si256(), a1 = a0, a2 = a0;
   const fl_i64 *y = pf->y+16;
   fl_i64 t[12], a12 = 0;
   int k, m = 0, b;
   size_t q;
#define FL_PREFIX_STEP(m) do { \
      __m256i ym = _mm256_set1_epi64x(y[m]); \
      a0 = _mm256_add_epi64(a0, _mm256_mul_epi32(ym, _mm256_loadu_si256((const __m256i*)(y+(m)-3)))); \
      a1 = _mm256_add_epi64(a1, _mm256_mul_epi32(ym, _mm256_loadu_si256((const __m256i*)(y+(m)-7)))); \
      a2 = _mm256_add_epi64(a2, _mm256_mul_epi32(ym, _mm256_loadu_si256((const __m256i*)(y+(m)-11)))); \
      a12 += y[m]*y[(m)-12]; \
   } while (0)
#define FL_PREFIX_STORE(j) do { \
      _mm256_storeu_si256((__m256i*)t, a0); \
      _mm256_storeu_si256((__m256i*)(t+4), a1); \
      _mm256_storeu_si256((__m256i*)(t+8), a2); \
      for (k = 0; k < 12; k++) pf->P[k][q+(j)] = t[(k&~3)+3-(k&3)]; \
      pf->P[12][q+(j)] = a12; \
   } while (0)
   /* the same windows as fl_prefix_p */
   for (b = 0; b < pf->nb; b++) {
      int c = FL_MIN(b*pf->step, pf->len), lo = FL_MAX(c-FL_DP_ORDER, 0), hi = FL_MIN(c+FL_DP_ORDER, pf->len);
      q = (size_t)b*FL_DP_SLOT+FL_DP_ORDER-c;
      if (m > lo) fl_prefix_overlap(pf, b, lo, m);
      for (; m < lo; m++) FL_PREFIX_STEP(m);
      if (m <= hi) FL_PREFIX_STORE(m);
      for (; m < hi; m++) {
         FL_PREFIX_STEP(m);
         FL_PREFIX_STORE(m+1);
      }
   }
#undef FL_PREFIX_STEP
#undef FL_PREFIX_STORE
}
#endif

/* P at the positions within FL_DP_ORDER of each block boundary. The zeros before y make
   P[k][j] = 0 for j <= k. */
static void fl_prefix_p(fl_prefix *pf) {
   const fl_i64 *y = pf->y+16;
   fl_i64 a[FL_DP_ORDER+1];
   int k, m = 0, b;
#ifdef FL_FLAC_AVX2
   if (pf->avx2) {
      fl_prefix_p_avx2(pf);
      return;
   }
#endif
   for (k = 0; k <= FL_DP_ORDER; k++) a[k] = 0;
   for (b = 0; b < pf->nb; b++) {
      int c = FL_MIN(b*pf->step, pf->len), lo = FL_MAX(c-FL_DP_ORDER, 0), hi = FL_MIN(c+FL_DP_ORDER, pf->len);
      fl_i64 *q[FL_DP_ORDER+1];
      for (k = 0; k <= FL_DP_ORDER; k++) q[k] = pf->P[k]+(size_t)b*FL_DP_SLOT+FL_DP_ORDER-c;
      if (m > lo) fl_prefix_overlap(pf, b, lo, m);
      for (; m < lo; m++)
         for (k = 0; k <= FL_DP_ORDER; k++) a[k] += y[m]*y[m-k];
      for (k = 0; k <= FL_DP_ORDER && m <= hi; k++) q[k][m] = a[k];
      for (; m < hi; m++)
         for (k = 0; k <= FL_DP_ORDER; k++) q[k][m+1] = a[k] += y[m]*y[m-k];
   }
}

/* fu: the segment's fixed residuals of this channel (see fl_flac_sink) or NULL. quick: P and
   U[2] (quick estimate); light: U of every order (light search). An encoder always passes
   the same flags. Blocks start and end at multiples of step or at len. */
static int fl_prefix_build(fl_prefix *pf, const fl_i32 *x, fl_u32 *const *fu, int len, int bps, int quick, int light, int step) {
   int k, i, m, sh = bps > 20 ? bps-20 : 0;
   if (len+1 > pf->cap) {
      size_t slots = (size_t)((len+step-1)/step+1)*FL_DP_SLOT;
      for (k = 0; k <= FL_DP_ORDER && quick; k++) {
         free(pf->P[k]);
         if (!(pf->P[k] = (fl_i64*)malloc(sizeof(fl_i64)*slots))) return -1;
      }
      for (k = 0; k < 5; k++) {
         free(pf->U[k]);
         pf->U[k] = NULL;
         if ((light || k == 2) && !(pf->U[k] = (fl_u64*)malloc(sizeof(fl_u64)*(len+1)))) return -1;
      }
      free(pf->y);
      if (!(pf->y = (fl_i64*)malloc(sizeof(fl_i64)*(len+16)))) return -1;
      if (quick) {
         int ns = len/step+2;
         free(pf->x16);
         free(pf->x16l);
         free(pf->sor);
         free(pf->sfirst);
         free(pf->seq);
         free(pf->x16d);
         free(pf->fits16);
         pf->x16d = (fl_i16*)calloc(len+FL_SLACK, sizeof(fl_i16));
         pf->fits16 = (char*)malloc(ns);
         if (!pf->x16d || !pf->fits16) return -1;
         pf->x16 = (fl_i16*)calloc(len+FL_SLACK, sizeof(fl_i16));
         pf->x16l = (fl_i16*)calloc(len+FL_SLACK, sizeof(fl_i16));
         pf->sor = (fl_i32*)malloc(sizeof(fl_i32)*ns);
         pf->sfirst = (fl_i32*)malloc(sizeof(fl_i32)*ns);
         pf->seq = (char*)malloc(ns);
         if (!pf->x16 || !pf->x16l || !pf->sor || !pf->sfirst || !pf->seq) return -1;
      }
      pf->cap = len+1;
   }
   pf->len = len;
   pf->step = step;
   pf->nb = (len+step-1)/step+1;
   if (quick) {
      /* once per segment instead of once per block */
      fl_fill_x16_parts(pf->x16, pf->x16l, x, len, bps);
      if (bps > 16 && bps <= 27) fl_fill_x16_parts(pf->x16d, NULL, x, len, 16);
      for (k = 0, i = 0; i < len; k++, i += step) {
         int end = FL_MIN(len, i+step);
         fl_i32 o = 0, v = x[i], lo = 0, hi = 0;
         char eq = 1;
         for (m = i; m < end; m++) {
            o |= x[m];
            eq &= x[m] == v;
            lo = FL_MIN(lo, x[m]);
            hi = FL_MAX(hi, x[m]);
         }
         pf->fits16[k] = bps > 16 && bps <= 27 && lo >= -32768 && hi <= 32767;
         pf->sor[k] = o;
         pf->sfirst[k] = v;
         pf->seq[k] = eq;
      }
   }
   pf->has_u = fu != NULL;
   for (k = 0; k < 5 && fu; k++) {
      if (!pf->U[k]) continue;
      pf->U[k][0] = 0;
      for (i = 0; i+k < len; i++) pf->U[k][i+1] = pf->U[k][i]+fu[k][i];
   }
   if (quick) {
      for (m = 0; m < 16; m++) pf->y[m] = 0;
      for (m = 0; m < len; m++) pf->y[m+16] = x[m]>>sh;
      fl_prefix_p(pf);
   }
   return 0;
}

static void fl_prefix_free(fl_prefix *pf) {
   int k;
   for (k = 0; k <= FL_DP_ORDER; k++) free(pf->P[k]);
   for (k = 0; k < 5; k++) free(pf->U[k]);
   free(pf->y);
   free(pf->x16);
   free(pf->x16l);
   free(pf->sor);
   free(pf->sfirst);
   free(pf->seq);
   free(pf->x16d);
   free(pf->fits16);
}

/* ---- Subframe search ---- */
typedef struct {
   const fl_flac_cfg *cfg;
   fl_ws *ws;
   fl_wcache *wc;
   int bps, n;
   const fl_i32 *x;
   const fl_i16 *x16, *x16l;  /* x in 16-bit parts (see fl_fill_x16) */
   int abps;           /* bits for fl_lpc_mode: 16 if all samples fit in 16 bits, else bps */
   fl_u64 best_bits;   /* estimated */
   fl_sf best;
   int cap;            /* LPC estimates are only compared with best_bits (see fl_est_limit) */
   int porder;         /* partition order limit of the estimates */
   /* per precision, what the last fl_try_lpc_float got (0: not tried, ~0: not usable), and
      the same for the best LPC candidate so far */
   fl_u64 tried[16], best_tried[16];
} fl_search;

/* Highest coefficient precision that keeps 32-bit decoding for <= 17 bits (libFLAC rule). */
static int fl_max_prec(int bps, int order) {
   int p = 15;
   if (bps <= 17) p = FL_MIN(p, 32-bps-fl_bitlen(order)+1);
   return FL_MAX(p, 5);
}

/* As flac: by block size, and 13-15 for samples above 17 bits (the side of 16-bit audio has
   17). */
static int fl_default_prec(int n, int bps) {
   if (bps > 17) return n <= 384 ? 13 : n <= 1152 ? 14 : 15;
   return n <= 192 ? 7 : n <= 384 ? 8 : n <= 576 ? 9 : n <= 1152 ? 10 : n <= 2304 ? 11 : n <= 4608 ? 12 : 13;
}

/* Evaluates quantized coefficients; keeps them if they beat the best estimate. */
static fl_u64 fl_try_lpc(fl_search *s, const fl_i32 *q, int order, int prec, int shift) {
   fl_ws *w = s->ws;
   fl_u64 bits = 8+(fl_u64)order*s->bps+4+5+(fl_u64)order*prec;
   int mode = fl_lpc_mode(s->abps, prec, order);
#ifdef FL_FLAC_AVX2
   if (w->avx2 && mode >= 3 && shift >= 1) fl_lpc_pairs_avx2(s->x16, s->x16l, s->n, q, order, mode, NULL, s->x, shift, w->u);
   else
#endif
   {
      fl_lpc_sums(s->x, w->xd, s->x16, s->x16l, s->n, q, order, mode, w->acc, w->avx2);
      if (!fl_lpc_residual(s->x, s->n, order, shift, mode, w->acc, w->u, w->avx2)) return ~(fl_u64)0;
   }
   bits += fl_rice_estimate(&w->rws, w->u, s->n, order, s->porder, s->bps > 16 ? 30 : 14,
                            s->cap ? fl_est_limit(s->best_bits, bits) : ~(fl_u64)0);
   if (bits < s->best_bits) {
      s->best_bits = bits;
      s->best.type = 3;
      s->best.order = order;
      s->best.prec = prec;
      s->best.shift = shift;
      memcpy(s->best.coef, q, sizeof(fl_i32)*order);
   }
   return bits;
}

/* Quantizes at precision prec and evaluates; returns 1 if the result is below *best. A
   precision in known (fl_search.best_tried of the same coefficients) is not evaluated
   again: fl_try_lpc would return min(known, max(best_bits, header)), as estimates stop at
   best_bits. */
static int fl_try_lpc_prec(fl_search *s, const double *lp, int order, int prec, fl_u64 *best, const fl_u64 *known) {
   fl_i32 q[FL_FLAC_MAX_ORDER];
   int shift;
   fl_u64 b;
   if (known && known[prec]) {
      fl_u64 h = 8+(fl_u64)order*s->bps+4+5+(fl_u64)order*prec;
      if (known[prec] == ~(fl_u64)0) return 0;
      b = FL_MIN(known[prec], FL_MAX(s->best_bits, h));
   } else if (!fl_quantize(lp, order, prec, q, &shift)) {
      s->tried[prec] = ~(fl_u64)0;
      return 0;
   } else s->tried[prec] = b = fl_try_lpc(s, q, order, prec, shift);
   if (b >= *best) return 0;
   *best = b;
   return 1;
}

/* Quantizes at the default precision and nearby ones and evaluates. range 99: outward
   from the default, each way until two precisions in a row bring nothing. */
static fl_u64 fl_try_lpc_float_known(fl_search *s, const double *lp, int order, int range, const fl_u64 *known) {
   int p0 = FL_MIN(fl_default_prec(s->n, s->bps), fl_max_prec(s->bps, order)), prec, miss;
   fl_u64 best = ~(fl_u64)0;
   int pmax = fl_max_prec(s->bps, order);
   memset(s->tried, 0, sizeof(s->tried));
   if (range < 99) {
      for (prec = FL_MAX(5, p0-range); prec <= FL_MIN(pmax, p0+range); prec++) fl_try_lpc_prec(s, lp, order, prec, &best, known);
      return best;
   }
   for (prec = p0, miss = 0; prec <= pmax && miss < 2; prec++) miss = fl_try_lpc_prec(s, lp, order, prec, &best, known) ? 0 : miss+1;
   for (prec = p0-1, miss = 0; prec >= 5 && miss < 2; prec--) miss = fl_try_lpc_prec(s, lp, order, prec, &best, known) ? 0 : miss+1;
   return best;
}

static fl_u64 fl_try_lpc_float(fl_search *s, const double *lp, int order, int range) {
   return fl_try_lpc_float_known(s, lp, order, range, NULL);
}

#ifdef FL_FLAC_AVX2
static FL_AVX2_FN void fl_change_coef_avx2(const fl_i64 *acc, const fl_i32 *h, int n, int d, fl_i64 *out) {
   __m256i dv = _mm256_set1_epi64x(d);
   int i;
   for (i = 0; i < n; i += 4) {
      __m256i v = _mm256_mul_epi32(_mm256_cvtepi32_epi64(_mm_loadu_si128((const __m128i*)(h+i))), dv);
      _mm256_storeu_si256((__m256i*)(out+i), _mm256_add_epi64(_mm256_loadu_si256((const __m256i*)(acc+i)), v));
   }
}
#endif

/* The prediction sums acc after adding d to the coefficient of the samples h. */
static void fl_change_coef(const fl_i64 *acc, const fl_i32 *h, int n, int d, fl_i64 *out, int avx2) {
   int i;
#ifdef FL_FLAC_AVX2
   if (avx2) {
      fl_change_coef_avx2(acc, h, n, d, out);
      return;
   }
#else
   (void)avx2;
#endif
   for (i = 0; i < n; i++) out[i] = acc[i]+(fl_i64)d*h[i];
}

/* Hill climb on the quantized coefficients of the current best LPC candidate. */
static void fl_climb(fl_search *s, int passes) {
   fl_ws *w = s->ws;
   int order = s->best.order, prec = s->best.prec, shift = s->best.shift, n = s->n, pass, j, d;
   int qmax, qmin, kmax = s->bps > 16 ? 30 : 14, mode = fl_lpc_mode(s->abps, prec, order);
   fl_i32 q[FL_FLAC_MAX_ORDER];
   const fl_i32 *x = s->x;
   fl_u64 cur;
   if (s->best.type != 3) return;
   qmax = (1<<(prec-1))-1;
   qmin = -qmax-1;
   memcpy(q, s->best.coef, sizeof(q[0])*order);
   fl_lpc_sums(x, w->xd, s->x16, s->x16l, n, q, order, mode, w->acc, w->avx2);
   cur = s->best_bits;
   for (pass = 0; pass < passes; pass++) {
      int improved = 0;
      for (j = 0; j < order; j++) {
         for (d = -1; d <= 1; d += 2) {
            fl_u64 bits;
            if (q[j]+d > qmax || q[j]+d < qmin) continue;
            fl_change_coef(w->acc+order, x+order-1-j, n-order, d, w->acc2+order, w->avx2);
            if (!fl_lpc_residual(x, n, order, shift, mode, w->acc2, w->u, w->avx2)) continue;
            bits = 8+(fl_u64)order*s->bps+4+5+(fl_u64)order*prec;
            bits += fl_rice_estimate(&w->rws, w->u, n, order, s->porder, kmax, fl_est_limit(cur, bits));
            if (bits < cur) {
               cur = bits;
               q[j] += d;
               memcpy(w->acc+order, w->acc2+order, sizeof(fl_i64)*(n-order));
               improved = 1;
               break;
            }
         }
      }
      if (!improved) break;
   }
   if (cur < s->best_bits) {
      s->best_bits = cur;
      memcpy(s->best.coef, q, sizeof(q[0])*order);
   }
}

/* The absolute residual e[i] of the float predictor for i = order..n-1. */
static void fl_float_residual(const double *x, int n, const double *a, int order, double *e) {
   int i = order, j;
#ifdef FL_FLAC_SSE2
   const __m128d sign = _mm_set1_pd(-0.0);
   for (; i+3 < n; i += 4) {
      __m128d p = _mm_setzero_pd(), q = p;
      for (j = 0; j < order; j++) {
         __m128d c = _mm_set1_pd(a[j]);
         p = _mm_add_pd(p, _mm_mul_pd(c, _mm_loadu_pd(x+i-1-j)));
         q = _mm_add_pd(q, _mm_mul_pd(c, _mm_loadu_pd(x+i+1-j)));
      }
      _mm_storeu_pd(e+i, _mm_andnot_pd(sign, _mm_sub_pd(_mm_loadu_pd(x+i), p)));
      _mm_storeu_pd(e+i+2, _mm_andnot_pd(sign, _mm_sub_pd(_mm_loadu_pd(x+i+2), q)));
   }
#endif
   for (; i < n; i++) {
      double p = 0;
      for (j = 0; j < order; j++) p += a[j]*x[i-1-j];
      e[i] = fabs(x[i]-p);
   }
}

/* Partition-aware IRLS: weights 1/(|e| * mean |e| of its neighbourhood) approximate the
   Rice cost, starting from the given coefficients. Stops after two iterations that bring
   nothing. */
static void fl_irls(fl_search *s, const double *start, int order, int iters) {
   fl_ws *w = s->ws;
   int n = s->n, it, i, seg = FL_MAX(32, n>>4), miss = 0;
   double a[FL_FLAC_MAX_ORDER];
   memcpy(a, start, sizeof(double)*order);
   for (it = 0; it < iters && miss < 2; it++) {
      fl_u64 before = s->best_bits;
      fl_float_residual(w->xd, n, a, order, w->e);
      for (i = order; i < n; i += seg) {
         int end = FL_MIN(n, i+seg), k;
         double m = 0;
         for (k = i; k < end; k++) m += w->e[k];
         m = m/(end-i)+0.5;
         k = i;
#ifdef FL_FLAC_SSE2
         for (; k+1 < end; k += 2) {
            __m128d v = _mm_mul_pd(_mm_add_pd(_mm_loadu_pd(w->e+k), _mm_set1_pd(0.5)), _mm_set1_pd(m));
            _mm_storeu_pd(w->wt+k, _mm_div_pd(_mm_set1_pd(1.0), v));
         }
#endif
         for (; k < end; k++) w->wt[k] = 1.0/((w->e[k]+0.5)*m);
      }
      if (!fl_lpc_ls(w->xd, w->wt, n, order, a, w->wcov, w->avx2)) return;
      fl_try_lpc_float(s, a, order, s->cfg->prec_range >= 99 ? 99 : 1);
      miss = s->best_bits < before ? 0 : miss+1;
   }
}

#ifdef FL_FLAC_AVX2
/* fl_dot for n >= 4: the same lanes and sums. */
static FL_AVX2_FN double fl_dot_avx2(const double *a, const double *b, int n) {
   __m256d s = _mm256_setzero_pd();
   double t[4];
   int i;
   for (i = 0; i+3 < n; i += 4) s = _mm256_add_pd(s, _mm256_mul_pd(_mm256_loadu_pd(a+i), _mm256_loadu_pd(b+i)));
   _mm256_storeu_pd(t, s);
   for (; i < n; i++) t[0] += a[i]*b[i];
   return (t[0]+t[1])+(t[2]+t[3]);
}
#endif

/* Sum of a[i]*b[i] in 4 lanes (i mod 4, the last n%4 products in lane 0), added as
   (0+1)+(2+3). */
static double fl_dot(const double *a, const double *b, int n, int avx2) {
   double s0 = 0, s1 = 0, s2 = 0, s3 = 0;
   int i;
#ifdef FL_FLAC_AVX2
   if (avx2 && n >= 4) return fl_dot_avx2(a, b, n);
#else
   (void)avx2;
#endif
   for (i = 0; i+3 < n; i += 4) {
      s0 += a[i]*b[i];
      s1 += a[i+1]*b[i+1];
      s2 += a[i+2]*b[i+2];
      s3 += a[i+3]*b[i+3];
   }
   for (; i < n; i++) s0 += a[i]*b[i];
   return (s0+s1)+(s2+s3);
}

/* Covariance matrices of (x[t], x[t-1], ..., x[t-P]) over FL_SCREEN_PARTS parts of t =
   P..n-1 (P+1 by P+1, row stride P+1), from the first row with the shift recursion. */
static void fl_screen_cov(const double *x, int n, int P, double *A, int avx2) {
   int p, i, j, m = P+1;
   for (p = 0; p < FL_SCREEN_PARTS; p++, A += m*m) {
      int a = P+(n-P)*p/FL_SCREEN_PARTS, b = P+(n-P)*(p+1)/FL_SCREEN_PARTS;
      for (j = 0; j <= P; j++) A[j] = fl_dot(x+a, x+a-j, b-a, avx2);
      for (i = 1; i <= P; i++)
         for (j = i; j <= P; j++) A[i*m+j] = A[(i-1)*m+j-1]+x[a-i]*x[a-j]-x[b-i]*x[b-j];
      for (i = 1; i <= P; i++)
         for (j = 0; j < i; j++) A[i*m+j] = A[j*m+i];
   }
}

/* Estimated bits of LPC coefficients lp of order o: from the prediction error energy in
   each part of the block (see fl_screen_cov), as the order estimates of the windows. */
static double fl_screen_est(const double *A, int n, int P, const double *lp, int o, int bps) {
   double c[FL_FLAC_MAX_ORDER+1], est = o*(bps+fl_default_prec(n, bps));
   int p, i, j, m = P+1;
   c[0] = 1;
   for (i = 0; i < o; i++) c[i+1] = -lp[i];
   for (p = 0; p < FL_SCREEN_PARTS; p++, A += m*m) {
      int len = P+(n-P)*(p+1)/FL_SCREEN_PARTS-(P+(n-P)*p/FL_SCREEN_PARTS);
      double e = 0;
      if (len == 0) continue;
      for (i = 0; i <= o; i++) {
         double r = 0;
         for (j = 0; j <= o; j++) r += A[i*m+j]*c[j];
         e += c[i]*r;
      }
      est += len*0.5*fl_log(FL_MAX(e, 0)/len+1e-9)/FL_LN2;
   }
   return est;
}

/* Full search for one channel of one block. Writes the best subframe to *out (exact bits).
   fu: the segment's fixed residuals of this channel (see fl_flac_sink) or NULL; the block
   starts at segment position off. kbuf (or NULL): room for the Rice plan of the winner,
   1<<cfg->max_porder entries. */
static void fl_search_subframe(const fl_flac_cfg *cfg, fl_ws *ws, fl_wcache *wc, const fl_i32 *x0, int n, int bps,
                               fl_u32 *const *fu, const fl_prefix *pf, int off, fl_sf *out, int *kbuf) {
   fl_search s;
   fl_i32 orv = 0, *x = ws->x;
   int i, wasted = 0, order, max_order, abps;
   fl_u64 bits;
   for (i = 1; i < n && x0[i] == x0[0]; i++);
   out->k = NULL;
   if (i == n) {
      out->type = 0;
      out->wasted = 0;
      out->bits = 8+bps;
      out->coef[0] = x0[0];
      return;
   }
   i = 0;
#ifdef FL_FLAC_SSE2
   {
      __m128i vo = _mm_setzero_si128();
      for (; i+3 < n; i += 4) vo = _mm_or_si128(vo, _mm_loadu_si128((const __m128i*)(x0+i)));
      vo = _mm_or_si128(vo, _mm_shuffle_epi32(vo, _MM_SHUFFLE(1, 0, 3, 2)));
      vo = _mm_or_si128(vo, _mm_shuffle_epi32(vo, _MM_SHUFFLE(2, 3, 0, 1)));
      orv = _mm_cvtsi128_si32(vo);
   }
#endif
   for (; i < n; i++) orv |= x0[i];
   while (!(orv&1) && wasted < bps-1) {
      orv >>= 1;
      wasted++;
   }
   i = 0;
#ifdef FL_FLAC_SSE2
   {
      __m128i sh = _mm_cvtsi32_si128(wasted);
      for (; i+3 < n; i += 4) {
         __m128i v = _mm_sra_epi32(_mm_loadu_si128((const __m128i*)(x0+i)), sh);
         _mm_storeu_si128((__m128i*)(x+i), v);
         _mm_storeu_pd(ws->xd+i, _mm_cvtepi32_pd(v));
         _mm_storeu_pd(ws->xd+i+2, _mm_cvtepi32_pd(_mm_shuffle_epi32(v, _MM_SHUFFLE(1, 0, 3, 2))));
      }
   }
#endif
   for (; i < n; i++) {
      x[i] = x0[i]>>wasted;
      ws->xd[i] = x[i];
   }
   bps -= wasted;
   /* 16-bit sums for samples that fit, such as most side channels: the same results */
   abps = bps;
   if (bps > 16 && bps <= 27) {
      fl_i32 lo = 0, hi = 0;
      for (i = 0; i < n; i++) {
         lo = FL_MIN(lo, x[i]);
         hi = FL_MAX(hi, x[i]);
      }
      if (lo >= -32768 && hi <= 32767) abps = 16;
   }
   fl_fill_x16(ws, x, n, abps);
   memset(&s, 0, sizeof(s));
   s.cfg = cfg;
   s.ws = ws;
   s.wc = wc;
   s.bps = bps;
   s.abps = abps;
   s.n = n;
   s.x = x;
   s.x16 = ws->x16;
   s.x16l = ws->x16l;
   s.porder = FL_MIN(cfg->max_porder, FL_SEARCH_PORDER);
   /* the LPC candidates' own estimates matter only for the refinements */
   s.cap = !(cfg->ls || cfg->prec_range > 0 || cfg->irls || cfg->climb);
   /* verbatim */
   s.best.type = 1;
   s.best_bits = 8+(fl_u64)n*bps;
   /* fixed predictors */
   for (order = 0; order <= 4 && order < n; order++) {
      const fl_u32 *u = ws->u;
      bits = 8+(fl_u64)order*bps;
      if (pf && pf->has_u && !wasted) {
         /* block size search: from the prefix sums */
         bits += fl_rice_estimate_sums(&ws->rws, pf->U[order]+off-pf->base, 0, n, order, s.porder, bps > 16 ? 30 : 14,
                                       fl_est_limit(s.best_bits, bits));
         if (bits < s.best_bits) {
            s.best_bits = bits;
            s.best.type = 2;
            s.best.order = order;
         }
         continue;
      }
      if (fu && !wasted) u = fu[order]+off;
      else if (!fl_fixed_residual(x, n, order, bps, ws->res, ws->u, ws->avx2)) continue;
      bits += fl_rice_estimate(&ws->rws, u, n, order, s.porder, bps > 16 ? 30 : 14, fl_est_limit(s.best_bits, bits));
      if (bits < s.best_bits) {
         s.best_bits = bits;
         s.best.type = 2;
         s.best.order = order;
      }
   }
   /* LPC */
   max_order = FL_MIN(cfg->max_order, n/2-1);
   if (max_order >= 1) {
      double R[FL_FLAC_MAX_ORDER+1], lpc[FL_FLAC_MAX_ORDER][FL_FLAC_MAX_ORDER], err[FL_FLAC_MAX_ORDER+1];
      double best_lp[FL_FLAC_MAX_ORDER];
      int win, best_order = 0;
      fl_u64 best_lp_bits = ~(fl_u64)0;
      double Rroot[FL_FLAC_MAX_ORDER+1];
      int nw = 1, d = 1, c = 0, k, ncand = 0, screen, cand_order[FL_MAX_CAND];
      double cand_est[FL_MAX_CAND];
      for (k = 2; k <= cfg->subdiv; k++) nw += k == 2 ? 2 : 2*k;
      /* with more candidates than cfg->screen, only the best by an energy estimate are tried */
      screen = cfg->screen && nw*FL_MIN(cfg->picks, 3) > cfg->screen;
      if (screen) fl_screen_cov(ws->xd, n, max_order, ws->scov, ws->avx2);
      for (win = 0; win < nw; win++) {
         double est[FL_FLAC_MAX_ORDER+1];
         int got, o, pick[3] = {0, 0, 0};
         if (win == 0) {
            const double *wv = fl_window_get(wc, n, cfg->subdiv);
            if (!wv) break;  /* out of memory: no LPC candidates */
            i = 0;
#ifdef FL_FLAC_SSE2
            for (; i+1 < n; i += 2) _mm_storeu_pd(ws->wx+i, _mm_mul_pd(_mm_loadu_pd(ws->xd+i), _mm_loadu_pd(wv+i)));
#endif
            for (; i < n; i++) ws->wx[i] = ws->xd[i]*wv[i];
            fl_autocorr(ws->wx, n, max_order, R, ws->avx2);
            memcpy(Rroot, R, sizeof(double)*(max_order+1));
         } else {
            /* subdivide_tukey: part c of d parts with the whole block's tapers, or (d > 2, odd
               steps) the whole block without that part */
            if (win == 1 || (c == (d == 2 ? 1 : 2*d-1))) {
               d++;
               c = 0;
            } else c++;
            if (d == 2 || c%2 == 0) {
               const double *wv = fl_window_get(wc, n, cfg->subdiv);
               int m = n/d, st = (d == 2 ? c : c/2)*m, h = m/2;
               if (m <= 2*max_order+2 || !wv) continue;
               fl_mul(ws->wx, ws->xd+st, wv, h);
               fl_mul(ws->wx+h, ws->xd+st+h, wv+n-m+h, m-h);
               fl_autocorr(ws->wx, m, max_order, R, ws->avx2);
            } else {
               if (n/d <= 2*max_order+2) continue;
               for (k = 0; k <= max_order; k++) R[k] = Rroot[k]-R[k];
            }
         }
         if (R[0] <= 0) continue;
         R[0] *= 1.0+1e-10;
         got = fl_levinson(R, max_order, lpc, err);
         if (got < 1) continue;
         /* the orders with the lowest estimated cost from the prediction error */
         for (o = 1; o <= got; o++) {
            double e = err[o] > 0 ? err[o]/n : 1e-9;
            est[o] = (n-o)*0.5*fl_log(e+1e-9)/FL_LN2+o*(bps+fl_default_prec(n, bps));
         }
         for (k = 0; k < FL_MIN(cfg->picks, 3); k++) {
            double bv = 1e300;
            for (o = 1; o <= got; o++)
               if (o != pick[0] && o != pick[1] && est[o] < bv) {
                  bv = est[o];
                  pick[k] = o;
               }
         }
         /* the default precision here, the others for the best candidate below */
         for (k = 0; k < 3; k++) {
            fl_u64 b;
            if (!pick[k]) continue;
            if (screen) {
               cand_order[ncand] = pick[k];
               cand_est[ncand] = fl_screen_est(ws->scov, n, max_order, lpc[pick[k]-1], pick[k], bps);
               memcpy(ws->cand+ncand++*FL_FLAC_MAX_ORDER, lpc[pick[k]-1], sizeof(double)*pick[k]);
               continue;
            }
            b = fl_try_lpc_float(&s, lpc[pick[k]-1], pick[k], 0);
            if (b < best_lp_bits) {
               best_lp_bits = b;
               best_order = pick[k];
               memcpy(best_lp, lpc[pick[k]-1], sizeof(double)*pick[k]);
               memcpy(s.best_tried, s.tried, sizeof(s.tried));
            }
         }
      }
      for (k = 0; k < cfg->screen && screen; k++) {
         int j, m = -1;
         fl_u64 b;
         for (j = 0; j < ncand; j++)
            if (cand_order[j] && (m < 0 || cand_est[j] < cand_est[m])) m = j;
         if (m < 0) break;
         b = fl_try_lpc_float(&s, ws->cand+m*FL_FLAC_MAX_ORDER, cand_order[m], 0);
         if (b < best_lp_bits) {
            best_lp_bits = b;
            best_order = cand_order[m];
            memcpy(best_lp, ws->cand+m*FL_FLAC_MAX_ORDER, sizeof(double)*best_order);
            memcpy(s.best_tried, s.tried, sizeof(s.tried));
         }
         cand_order[m] = 0;
      }
      if (cfg->ls && n > 64) {
         /* exact least squares for the best order and its neighbours */
         int lo = FL_MAX(1, (best_order ? best_order : max_order)-2), hi = FL_MIN(max_order, (best_order ? best_order : max_order)+2), o, got;
         double als[FL_FLAC_MAX_ORDER][FL_FLAC_MAX_ORDER];
         got = fl_lpc_ls_all(ws->xd, n, hi, als);
         for (o = lo; o <= got; o++) {
            double *a = als[o-1];
            fl_u64 b;
            b = fl_try_lpc_float(&s, a, o, FL_MIN(cfg->prec_range, 1));
            if (b < best_lp_bits) {
               best_lp_bits = b;
               best_order = o;
               memcpy(best_lp, a, sizeof(double)*o);
               memcpy(s.best_tried, s.tried, sizeof(s.tried));
            }
         }
      }
      s.cap = 1;
      if (best_order) {
         if (cfg->prec_range > 0) fl_try_lpc_float_known(&s, best_lp, best_order, cfg->prec_range, s.best_tried);
         if (cfg->irls && n > 64) fl_irls(&s, best_lp, best_order, cfg->irls);
         if (cfg->climb) fl_climb(&s, cfg->climb);
      }
   }
   /* exact size of the winner */
   *out = s.best;
   out->wasted = wasted;
   out->k = NULL;
   if (cfg->estimate) out->bits = s.best_bits;
   else if (s.best.type == 1) out->bits = 8+(fl_u64)n*bps;
   else {
      int ord = s.best.order;
      if (s.best.type == 2) fl_fixed_residual(x, n, ord, bps, ws->res, ws->u, ws->avx2);
      else {
         fl_lpc_sums(x, ws->xd, ws->x16, ws->x16l, n, s.best.coef, ord, fl_lpc_mode(abps, s.best.prec, ord), ws->acc, ws->avx2);
         fl_lpc_residual(x, n, ord, s.best.shift, fl_lpc_mode(abps, s.best.prec, ord), ws->acc, ws->u, ws->avx2);
      }
      out->bits = 8+(fl_u64)ord*bps+(s.best.type == 3 ? 9+(fl_u64)ord*s.best.prec : 0)+
                  fl_rice_exact(&ws->plan, ws->ktmp, ws->rl, ws->rlor, ws->u, n, ord, cfg->max_porder, bps > 14);
      if (out->bits >= 8+(fl_u64)n*bps) {
         out->type = 1;
         out->bits = 8+(fl_u64)n*bps;
      } else if (kbuf) {
         /* kept for fl_write_subframe, which would find the same plan */
         out->porder = ws->plan.porder;
         out->method = ws->plan.method;
         memcpy(kbuf, ws->plan.k, sizeof(int)<<ws->plan.porder);
         out->k = kbuf;
      }
   }
   if (wasted) out->bits += wasted;
}

/* d[i] = x[i]>>sh. */
static void fl_shift(fl_i32 *d, const fl_i32 *x, int n, int sh) {
   int i = 0;
#ifdef FL_FLAC_SSE2
   __m128i s = _mm_cvtsi32_si128(sh);
   for (; i+3 < n; i += 4) _mm_storeu_si128((__m128i*)(d+i), _mm_sra_epi32(_mm_loadu_si128((const __m128i*)(x+i)), s));
#endif
   for (; i < n; i++) d[i] = x[i]>>sh;
}

/* Writes a subframe chosen by fl_search_subframe. */
static void fl_write_subframe(fl_bw *w, const fl_flac_cfg *cfg, fl_ws *ws, const fl_i32 *x0, int n, int bps, const fl_sf *sf) {
   int i, wasted = sf->wasted, order = sf->order, mode;
   fl_i32 *x = ws->x;
   if (sf->type == 0) {
      fl_bw_put(w, 0, 8);
      fl_bw_put_signed(w, sf->coef[0], bps);
      return;
   }
   fl_shift(x, x0, n, wasted);
   bps -= wasted;
   fl_bw_put(w, sf->type == 1 ? 1 : sf->type == 2 ? 8+order : 31+order, 7);
   if (wasted) {
      fl_bw_put(w, 1, 1);
      fl_bw_zeros(w, (fl_u32)wasted-1);
      fl_bw_put(w, 1, 1);
   } else fl_bw_put(w, 0, 1);
   if (sf->type == 1) {
      for (i = 0; i < n; i++) fl_bw_put_signed(w, x[i], bps);
      return;
   }
   for (i = 0; i < order; i++) fl_bw_put_signed(w, x[i], bps);
   if (sf->type == 2) fl_fixed_residual(x, n, order, bps, ws->res, ws->u, ws->avx2);
   else {
      fl_bw_put(w, sf->prec-1, 4);
      fl_bw_put(w, sf->shift, 5);
      for (i = 0; i < order; i++) fl_bw_put_signed(w, sf->coef[i], sf->prec);
      /* only the copies of x that this mode reads, and u only for a new plan */
      mode = fl_lpc_mode(bps, sf->prec, order);
      if (mode == 1)
         for (i = 0; i < n; i++) ws->xd[i] = x[i];
      else if (mode >= 3) fl_fill_x16(ws, x, n, bps);
      fl_lpc_sums(x, ws->xd, ws->x16, ws->x16l, n, sf->coef, order, mode, ws->acc, ws->avx2);
      if (!sf->k) fl_lpc_residual(x, n, order, sf->shift, mode, ws->acc, ws->u, ws->avx2);
      for (i = order; i < n; i++) ws->res[i] = (fl_i32)(x[i]-(ws->acc[i]>>sf->shift));
   }
   if (sf->k) {
      fl_rice_plan plan;
      plan.porder = sf->porder;
      plan.method = sf->method;
      plan.k = (int*)sf->k;
      fl_rice_write(w, &plan, ws->res, n, order);
   } else {
      fl_rice_exact(&ws->plan, ws->ktmp, ws->rl, ws->rlor, ws->u, n, order, cfg->max_porder, bps > 14);
      fl_rice_write(w, &ws->plan, ws->res, n, order);
   }
}

/* ---- Quick cost estimate for the block size search ----
   energy: the LPC is costed from its residual energy alone, without a pass over the block
   (the first pass of the search). */
static fl_u64 fl_estimate_channel(const fl_flac_cfg *cfg, fl_ws *ws, const fl_prefix *pf, const fl_i32 *seg, int off,
                                  int n, int bps, int energy) {
   const fl_i32 *x = seg+off;
   int po = off-pf->base;  /* off in pf */
   fl_u64 best, b;
   fl_i32 orv = 0;
   int i, max_order = FL_MIN(FL_MIN(cfg->max_order, FL_DP_ORDER), n/2-1), wasted = 0, kmax, eq = 1;
   int sh = bps > 20 ? bps-20 : 0;  /* the scaling of the prefix sums (fl_prefix_build) */
   int porder = FL_MIN(cfg->max_porder, FL_EST_PORDER), k0 = po/pf->step, k1 = (po+n+pf->step-1)/pf->step;
   /* from the steps of fl_prefix_build: blocks start and end at a step or at the end */
   for (i = k0; i < k1; i++) {
      orv |= pf->sor[i];
      eq &= pf->seq[i] && pf->sfirst[i] == pf->sfirst[k0];
   }
   if (eq) return 8+bps;
   while (!(orv&1) && wasted < bps-1) {
      orv >>= 1;
      wasted++;
   }
   if (wasted) {
      fl_shift(ws->x, x, n, wasted);
      x = ws->x;
      bps -= wasted;
   }
   kmax = bps > 16 ? 30 : 14;
   best = 8+(fl_u64)n*bps;
   if (pf->has_u || fl_fixed_residual(x, n, 2, bps, ws->res, ws->u, ws->avx2)) {
      b = 8+2*(fl_u64)bps;
      if (pf->has_u) b += fl_rice_estimate_sums(&ws->rws, pf->U[2]+po, wasted, n, 2, porder, kmax, fl_est_limit(best, b));
      else b += fl_rice_estimate(&ws->rws, ws->u, n, 2, porder, kmax, fl_est_limit(best, b));
      if (b < best) best = b;
   }
   if (max_order >= 1 && n > 2*max_order) {
      /* covariance method from the prefix sums: phi_ij = sum y[t-1-i]*y[t-1-j] and
         psi_i = sum y[t]*y[t-1-i] over t = off+P..off+n-1; one Cholesky factor gives the
         residual energy of every order */
      double phi[FL_FLAC_MAX_ORDER][FL_FLAC_MAX_ORDER], psi[FL_FLAC_MAX_ORDER], y[FL_FLAC_MAX_ORDER];
      double lp[FL_FLAC_MAX_ORDER], e, ridge = 0, bv = 1e300;
      int P = max_order, o, j, k, bo = 0;
      size_t t0 = fl_prefix_slot(pf, po)+max_order, t1 = fl_prefix_slot(pf, po+n);  /* P[.][po+max_order], P[.][po+n] */
      for (i = 0; i < P; i++) {
         psi[i] = (double)(pf->P[i+1][t1]-pf->P[i+1][t0]);
         for (j = 0; j <= i; j++) phi[i][j] = (double)(pf->P[i-j][t1-j-1]-pf->P[i-j][t0-j-1]);
         ridge += phi[i][i];
      }
      ridge = ridge/P*1e-5+1e-9;  /* steadier coefficients for quantization */
      e = (double)(pf->P[0][t1]-pf->P[0][t0]);
      for (i = 0; i < P; i++) {
         /* row i of the factor (stored in phi's lower triangle) */
         for (j = 0; j <= i; j++) {
            double v = phi[i][j]+(i == j ? ridge : 0);
            for (k = 0; k < j; k++) v -= phi[i][k]*phi[j][k];
            if (i == j) {
               if (!(v > 0)) break;
               phi[i][i] = sqrt(v);
            } else phi[i][j] = v/phi[j][j];
         }
         if (j <= i) break;
         y[i] = psi[i];
         for (k = 0; k < i; k++) y[i] -= phi[i][k]*y[k];
         y[i] /= phi[i][i];
         e -= y[i]*y[i];
         o = i+1;
         {
            double est = (n-o)*0.5*fl_log(FL_MAX(e, 0)/(n-P)+1e-9)/FL_LN2+o*(bps+fl_default_prec(n, bps));
            if (est < bv) {
               bv = est;
               bo = o;
            }
         }
      }
      if (bo && energy) {
         /* bv has half the log2 of the residual energy per sample (scaled); a Laplacian
            residual takes about 2 bits more. 17 header bits */
         double bits = bv+(n-bo)*(sh-wasted+2.0)+17;
         if (bits < n-bo) bits = n-bo;
         return FL_MIN(best, (fl_u64)bits)+wasted;
      }
      for (i = bo-1; i >= 0; i--) {
         double v = y[i];
         for (k = i+1; k < bo; k++) v -= phi[k][i]*lp[k];
         lp[i] = v/phi[i][i];
      }
      if (bo) {
         fl_search s;
         int prec = FL_MIN(fl_default_prec(n, bps), fl_max_prec(bps, bo));
         memset(&s, 0, sizeof(s));
         s.cfg = cfg;
         s.ws = ws;
         s.bps = s.abps = bps;
         s.n = n;
         s.x = x;
         s.x16 = wasted ? ws->x16 : pf->x16+po;
         s.x16l = wasted ? ws->x16l : pf->x16l+po;
         if (!wasted && bps > 16 && bps <= 27) {
            int f16 = 1;
            for (i = k0; i < k1; i++) f16 &= pf->fits16[i];
            if (f16) {
               s.abps = 16;
               s.x16 = pf->x16d+po;
            }
         }
         s.best_bits = best;
         s.cap = 1;
         s.porder = porder;
         /* xd is only read by the double sums (mode 1) */
         if (fl_lpc_mode(s.abps, prec, bo) == 1)
            for (i = 0; i < n; i++) ws->xd[i] = x[i];
         if (wasted) fl_fill_x16(ws, x, n, bps);
         fl_try_lpc_float(&s, lp, bo, 0);
         best = s.best_bits;
      }
   }
   return best+wasted;
}

/* ---- Encoder sink ---- */

/* Per-thread state. */
typedef struct {
   fl_ws ws;
   int *plans;        /* Rice plans of the frame's subframes, 8 of 1<<max_porder entries */
   fl_wcache wc;
   fl_flac_dec dec;   /* verification (only with verify) */
   fl_bw bw;          /* frames encoded by this thread in the current segment */
} fl_worker;

/* A frame of the current segment. */
typedef struct {
   int off, len, worker, err;
   size_t pos, bytes;  /* location in the worker's bit writer */
} fl_frame_job;

typedef struct {
   fl_sink base;
   fl_out *f;
   fl_flac_cfg cfg;
   fl_flac_cfg dcfg;    /* search used for block costs when cfg.dp_search > 0 */
   int level, lax, nthreads;
   fl_pool pool;
   int C, bits, rate, variable, stereo;
   fl_i32 *buf[8];      /* deinterleaved input not yet encoded */
   int have;            /* samples per channel in buf */
   fl_i32 *side, *mid;
   int *side_bad;     /* 32-bit audio: side samples beyond 32 bits before each position */
   fl_u32 *fu[8][5];    /* zigzag fixed residuals of the segment per source and order: fu[v][o][i-o]
                           for sample i >= o; computed once instead of per block (bits <= 26) */
   fl_i32 *fres[8];     /* per source: the residuals fl_fixed_residual also writes */
   int fu_ok;
   int prep_prefix, prep_quick, prep_light, prep_step, prep_md5, prep_fail[FL_FLAC_BATCH*8];  /* for fl_source_job */
   int batch;           /* segments encoded at a time, at most FL_FLAC_BATCH */
   fl_u64 sample_pos, frame_no;
   fl_u32 min_frame, max_frame;
   int min_block, max_block, last_block;
   fl_md5 md5;
   long info_pos;
   fl_worker *wk;
   fl_u64 *cost;        /* block costs: cost[(g*FL_FLAC_SEGMENT/unit+i)*K+k-1] for k units from unit i
                           of segment g of the batch (~0 = none) */
   int dp_energy;       /* the quick estimate costs by the residual energy (first pass) */
   int *cand, ncand;    /* blocks to cost next, as indexes into cost */
   char *around;        /* units near a block boundary (refinement) */
   fl_u64 *dp_cost;
   int *dp_from;
   fl_i64 *pre, *rest;  /* per unit: see fl_dp_rest */
   fl_prefix pf[FL_FLAC_BATCH][8];  /* per segment of the batch and source */
   fl_frame_job *jobs;
   int njobs, seg_len;  /* seg_len: samples of the batch */
   int padding, want_seek, frame_api, verify;
   const char *cuesheet;  /* fl_options.cuesheet */
   int avx2;              /* the CPU has AVX2 */
   int nseek, seek_k, seek_fill;  /* seek points (one per 10 s), next target, points known */
   fl_u64 *seek;          /* per point: first sample, frame offset and samples of its frame */
   fl_u64 frame_bytes;    /* bytes of the frames so far */
   long seek_pos;         /* file offset of the SEEKTABLE points */
} fl_flac_sink;

static void fl_flac_streaminfo(fl_flac_sink *s, unsigned char *p, fl_u64 total, const unsigned char *md5) {
   int minb = s->min_block ? s->min_block : s->max_block;
   p[0] = (unsigned char)(minb>>8);
   p[1] = (unsigned char)minb;
   p[2] = (unsigned char)(s->max_block>>8);
   p[3] = (unsigned char)s->max_block;
   p[4] = (unsigned char)(s->min_frame>>16);
   p[5] = (unsigned char)(s->min_frame>>8);
   p[6] = (unsigned char)s->min_frame;
   p[7] = (unsigned char)(s->max_frame>>16);
   p[8] = (unsigned char)(s->max_frame>>8);
   p[9] = (unsigned char)s->max_frame;
   p[10] = (unsigned char)(s->rate>>12);
   p[11] = (unsigned char)(s->rate>>4);
   p[12] = (unsigned char)((s->rate&15)<<4|(s->C-1)<<1|((s->bits-1)>>4));
   p[13] = (unsigned char)(((s->bits-1)&15)<<4|(int)((total>>32)&15));
   p[14] = (unsigned char)(total>>24);
   p[15] = (unsigned char)(total>>16);
   p[16] = (unsigned char)(total>>8);
   p[17] = (unsigned char)total;
   memcpy(p+18, md5, 16);
}

static void fl_put_be24(unsigned char *p, fl_u32 v) {
   p[0] = (unsigned char)(v>>16);
   p[1] = (unsigned char)(v>>8);
   p[2] = (unsigned char)v;
}

/* What happens to a source tag in the FLAC file: 0 dropped, 1 comment, 2 PICTURE block.
   Tags describing an Opus encoding (encoder, R128 gains already applied) are dropped. */
static int fl_flac_tag_kind(const fl_format *f, const char *t) {
   if (strncmp(t, "METADATA_BLOCK_PICTURE=", 23) == 0) return 2;
   if (f->opus_family >= 0 && (fl_tag_is(t, "ENCODER") || fl_tag_is(t, "ENCODER_OPTIONS") ||
                               fl_tag_is(t, "R128_TRACK_GAIN") || fl_tag_is(t, "R128_ALBUM_GAIN"))) return 0;
   return 1;
}

/* Writes a metadata block header. */
static void fl_block_header(fl_flac_sink *s, int type, int last, fl_u32 len) {
   unsigned char h4[4];
   h4[0] = (unsigned char)(type|(last ? 0x80 : 0));
   fl_put_be24(h4+1, len);
   fl_out_write(s->f, h4, 4);
   s->base.out_bytes += 4+len;
}

/* ---- Cue sheets (fl_options.cuesheet), read as flac --cuesheet reads them ---- */

typedef struct {
   fl_u64 offset;
   int number, type, pre, first, n;  /* first, n: its index points in the index array */
   char isrc[13];
} fl_cue_track;

typedef struct {
   fl_u64 offset;  /* from the track's offset */
   int number;
} fl_cue_index;

/* 1 for a CD-DA stream, whose cue sheet follows the CD rules. */
static int fl_cue_is_cd(int channels, int bits, int rate) { return channels <= 2 && bits == 16 && rate == 44100; }

static int fl_cue_is(const char *a, const char *b) {
   size_t n = strlen(b);
   return fl_same_ci(a, b, n) && !a[n];
}

/* The next field of the line at *s (with quotes: a quoted one may hold spaces), ended with a
   zero byte; NULL if there is none. */
static char *fl_cue_field(char **s, int quotes) {
   char *p;
   while (**s && strchr(" \t\r", **s)) (*s)++;
   if (!**s) return NULL;
   if (quotes && **s == '"') {
      p = ++*s;
      if (!(*s = strchr(p, '"'))) {
         *s = p+strlen(p);
         return NULL;
      }
      *(*s)++ = 0;
      return p;
   }
   p = *s;
   while (**s && !strchr(" \t\r", **s)) (*s)++;
   if (**s) *(*s)++ = 0;
   return p;
}

/* Digits only, or -1. */
static fl_i64 fl_cue_int(const char *s) {
   fl_i64 v = 0;
   if (!*s) return -1;
   for (; *s; s++) {
      if (*s < '0' || *s > '9' || v > ((fl_i64)1<<58)) return -1;
      v = v*10+(*s-'0');
   }
   return v;
}

/* MM:SS:FF (seconds below 60, CD frames below 75) as a sample number, or -1. Minutes
   stop below 2^36: the sample number fits in 63 bits. */
static fl_i64 fl_cue_msf(const char *p, int rate) {
   fl_i64 m = 0;
   int k, sec = 0, fr = 0;
   for (k = 0; *p >= '0' && *p <= '9' && m < ((fl_i64)1<<32); p++, k++) m = m*10+(*p-'0');
   if (!k || *p++ != ':') return -1;
   for (k = 0; k < 2 && *p >= '0' && *p <= '9'; p++, k++) sec = sec*10+(*p-'0');
   if (!k || *p++ != ':' || sec >= 60) return -1;
   for (k = 0; k < 2 && *p >= '0' && *p <= '9'; p++, k++) fr = fr*10+(*p-'0');
   if (!k || *p || fr >= 75) return -1;
   return (m*60+sec)*rate+(fl_i64)fr*(rate/75);
}

/* MM:SS.ss (outside CD-DA) as a sample number, or -1. */
static fl_i64 fl_cue_ms(const char *p, int rate) {
   fl_i64 m = 0, sec = 0;
   double frac = 0, scale = 1;
   int k;
   for (k = 0; *p >= '0' && *p <= '9' && m < ((fl_i64)1<<32); p++, k++) m = m*10+(*p-'0');
   if (!k || *p++ != ':') return -1;
   for (k = 0; *p >= '0' && *p <= '9' && sec < 60; p++, k++) sec = sec*10+(*p-'0');
   if (*p == '.')
      for (p++; *p >= '0' && *p <= '9'; p++, k++) frac += (*p-'0')*(scale /= 10);
   if (!k || *p || sec >= 60) return -1;
   return (m*60+sec)*rate+(fl_i64)(frac*rate);
}

/* 1 if track t has the index points it needs: at least one, and on a CD an INDEX 01. */
static int fl_cue_track_ok(const fl_cue_track *t, const fl_cue_index *idx, int is_cd) {
   return t->n > 0 && (!is_cd || idx[t->first].number == 1 || (t->n >= 2 && idx[t->first+1].number == 1));
}

/* The CUESHEET block of the cue sheet text for frames samples per channel, with flac's
   rules: on a CD (fl_cue_is_cd) a lead-in of 2 s and the lead-out track 170, else 255.
   Returns FL_OK with the block in *blk (*len bytes; free it), FL_ERR_ALLOC, or
   FL_ERR_BAD_ARG with the line number and the reason. */
static int fl_cuesheet_block(const char *text, int rate, int is_cd, fl_i64 frames, unsigned char **blk, int *len,
                             int *line, const char **why) {
   fl_cue_track tr[256];
   fl_cue_index *idx = NULL, *ni2;
   char *buf, *ln, *next, *f, catalog[129];
   int nt = 0, ni = 0, cap = 0, in_index = -1, has_cat = 0, has_flags = 0, has_isrc = 0, files = 0, i, ret = FL_ERR_BAD_ARG;
   int out_num = is_cd ? 170 : 255;
   fl_u64 lead_in = is_cd ? 2*44100 : 0;
   fl_i64 x;
   unsigned char *p;
   *blk = NULL;
   *len = *line = 0;
   *why = NULL;
   catalog[0] = 0;
   if (!(buf = (char*)malloc(strlen(text)+1))) return FL_ERR_ALLOC;
   strcpy(buf, text);
   for (ln = buf; ln; ln = next) {
      fl_cue_track *t = nt ? &tr[nt-1] : NULL;
      if ((next = strchr(ln, '\n'))) *next++ = 0;
      ++*line;
      if (!(f = fl_cue_field(&ln, 0))) continue;
      if (fl_cue_is(f, "CATALOG")) {
         if (has_cat) {
            *why = "found multiple CATALOG commands";
            goto done;
         }
         if (!(f = fl_cue_field(&ln, 1))) {
            *why = "CATALOG is missing catalog number";
            goto done;
         }
         if (strlen(f) >= sizeof(catalog) || (is_cd && (strlen(f) != 13 || strspn(f, "0123456789") != 13))) {
            *why = is_cd ? "CD-DA CATALOG number must be 13 decimal digits" : "CATALOG number is too long";
            goto done;
         }
         strcpy(catalog, f);
         has_cat = 1;
      } else if (fl_cue_is(f, "FLAGS")) {
         if (has_flags) {
            *why = "found multiple FLAGS commands";
            goto done;
         }
         if (!t || in_index >= 0) {
            *why = "FLAGS command must come after TRACK but before INDEX";
            goto done;
         }
         while ((f = fl_cue_field(&ln, 0)))
            if (fl_cue_is(f, "PRE")) t->pre = 1;
         has_flags = 1;
      } else if (fl_cue_is(f, "INDEX")) {
         if (!t) {
            *why = "found INDEX before any TRACK";
            goto done;
         }
         if (!(f = fl_cue_field(&ln, 0)) || (x = fl_cue_int(f)) < 0 || x > 255) {
            *why = f ? "INDEX has invalid index number" : "INDEX is missing index number";
            goto done;
         }
         in_index = (int)x;
         if (t->n == 0 ? in_index > 1 : in_index != idx[ni-1].number+1) {
            *why = t->n == 0 ? "first INDEX number of a TRACK must be 0 or 1" : "INDEX numbers must be sequential";
            goto done;
         }
         if (is_cd && in_index > 99) {
            *why = "CD-DA INDEX number must be between 0 and 99, inclusive";
            goto done;
         }
         if (!(f = fl_cue_field(&ln, 0))) {
            *why = "INDEX is missing an offset after the index number";
            goto done;
         }
         if ((x = fl_cue_msf(f, rate)) < 0) {
            if (is_cd) {
               *why = "illegal INDEX offset (not of the form MM:SS:FF)";
               goto done;
            }
            if ((x = fl_cue_ms(f, rate)) < 0 && (x = fl_cue_int(f)) < 0) {
               *why = "illegal INDEX offset";
               goto done;
            }
         } else if (rate%75 && x) {
            *why = "illegal INDEX offset (MM:SS:FF form not allowed if sample rate is not a multiple of 75)";
            goto done;
         }
         if (is_cd && nt == 1 && t->n == 0 && x != 0) {
            *why = "first INDEX of first TRACK must have an offset of 00:00:00";
            goto done;
         }
         if (t->n == 0) t->offset = (fl_u64)x;
         if (is_cd && ((t->n > 0 && (fl_u64)x <= t->offset+idx[ni-1].offset) ||
                       (t->n == 0 && nt > 1 && (fl_u64)x <= tr[nt-2].offset+idx[ni-1].offset))) {
            *why = "CD-DA INDEX offsets must increase in time";
            goto done;
         }
         if (x >= frames) {
            *why = "INDEX is beyond the end of the audio";
            goto done;
         }
         if (ni == cap) {
            cap = 2*cap+16;
            if (!(ni2 = (fl_cue_index*)realloc(idx, sizeof(*idx)*cap))) {
               ret = FL_ERR_ALLOC;
               goto done;
            }
            idx = ni2;
         }
         idx[ni].offset = (fl_u64)x-t->offset;
         idx[ni++].number = in_index;
         t->n++;
      } else if (fl_cue_is(f, "ISRC")) {
         char *l, *r;
         if (has_isrc) {
            *why = "found multiple ISRC commands";
            goto done;
         }
         if (!t || in_index >= 0) {
            *why = "ISRC command must come after TRACK but before INDEX";
            goto done;
         }
         if (!(f = fl_cue_field(&ln, 1))) {
            *why = "ISRC is missing ISRC number";
            goto done;
         }
         for (l = r = f; *r; r++)
            if (*r != '-') *l++ = *r;  /* without dashes */
         *l = 0;
         if (strlen(f) != 12 || strspn(f, "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") < 5 || strspn(f+5, "0123456789") != 7) {
            *why = "invalid ISRC number";
            goto done;
         }
         strcpy(t->isrc, f);
         has_isrc = 1;
      } else if (fl_cue_is(f, "TRACK")) {
         if (t && !fl_cue_track_ok(t, idx, is_cd)) {
            *why = is_cd ? "previous TRACK must specify at least one INDEX 01" : "previous TRACK must specify at least one INDEX";
            goto done;
         }
         if (!(f = fl_cue_field(&ln, 0)) || (x = fl_cue_int(f)) < 0) {
            *why = f ? "TRACK has invalid track number" : "TRACK is missing track number";
            goto done;
         }
         if (x == 0 || (is_cd && x > 99) || (!is_cd && x >= 255)) {
            *why = x == 0 ? "TRACK number must be greater than 0" : is_cd ? "CD-DA TRACK number must be between 1 and 99, inclusive" :
                   x == 255 ? "TRACK number 255 is reserved for the lead-out" : "TRACK number must be between 1 and 254, inclusive";
            goto done;
         }
         if (nt == 254) {
            *why = "more than 254 TRACK commands";
            goto done;
         }
         if (is_cd && t && x != t->number+1) {
            *why = "CD-DA TRACK numbers must be sequential";
            goto done;
         }
         if (!(f = fl_cue_field(&ln, 0))) {
            *why = "TRACK is missing a track type after the track number";
            goto done;
         }
         memset(&tr[nt], 0, sizeof(tr[nt]));
         tr[nt].number = (int)x;
         tr[nt].type = !fl_cue_is(f, "AUDIO");
         tr[nt++].first = ni;
         in_index = -1;
         has_flags = has_isrc = 0;
      } else if (fl_cue_is(f, "REM")) {
         if (!(f = fl_cue_field(&ln, 0))) continue;
         if (strcmp(f, "FLAC__lead-in") == 0) {
            if (!(f = fl_cue_field(&ln, 0)) || (x = fl_cue_int(f)) < 0 || (is_cd && x%588)) {
               *why = !f ? "FLAC__lead-in is missing offset" : x < 0 ? "illegal FLAC__lead-in offset" :
                      "illegal CD-DA FLAC__lead-in offset, must be even multiple of 588 samples";
               goto done;
            }
            lead_in = (fl_u64)x;
         } else if (strcmp(f, "FLAC__lead-out") == 0) {
            fl_i64 num;
            if (!(f = fl_cue_field(&ln, 0)) || (num = fl_cue_int(f)) < 0 || num > 255) {
               *why = f ? "illegal FLAC__lead-out track number" : "FLAC__lead-out is missing track number";
               goto done;
            }
            if (!(f = fl_cue_field(&ln, 0)) || (x = fl_cue_int(f)) < 0 || x != frames) {
               *why = !f ? "FLAC__lead-out is missing offset" : x < 0 ? "illegal FLAC__lead-out offset" :
                      "FLAC__lead-out offset does not match end-of-stream offset";
               goto done;
            }
            out_num = (int)num;
         }
      } else if (fl_cue_is(f, "FILE") && ++files > 1) {
         /* the offsets would start again in each file */
         *why = "a cue sheet for more than one FILE is not supported";
         goto done;
      }
   }
   if (nt == 0 || !fl_cue_track_ok(&tr[nt-1], idx, is_cd)) {
      *why = nt == 0 ? "there must be at least one TRACK command" : is_cd ? "previous TRACK must specify at least one INDEX 01" :
             "previous TRACK must specify at least one INDEX";
      goto done;
   }
   if (out_num == 0) {
      *why = "cue sheet may not have a track number 0";
      goto done;
   }
   /* the block: catalog, lead-in, CD flag, tracks with their index points, the lead-out */
   *len = 396+36*(nt+1)+12*ni;
   if (!(p = *blk = (unsigned char*)calloc(*len, 1))) {
      ret = FL_ERR_ALLOC;
      goto done;
   }
   memcpy(p, catalog, strlen(catalog));
   fl_put_be64(p+128, lead_in);
   p[136] = (unsigned char)(is_cd ? 0x80 : 0);
   p[395] = (unsigned char)(nt+1);
   p += 396;
   for (i = 0; i <= nt; i++) {
      fl_cue_track *t = &tr[i];
      int j;
      if (i == nt) {
         memset(t, 0, sizeof(*t));
         t->offset = (fl_u64)frames;
         t->number = out_num;
      }
      fl_put_be64(p, t->offset);
      p[8] = (unsigned char)t->number;
      memcpy(p+9, t->isrc, strlen(t->isrc));
      p[21] = (unsigned char)(t->type<<7|t->pre<<6);
      p[35] = (unsigned char)t->n;
      p += 36;
      for (j = 0; j < t->n; j++, p += 12) {
         fl_put_be64(p, idx[t->first+j].offset);
         p[8] = (unsigned char)idx[t->first+j].number;
      }
   }
   ret = FL_OK;
done:
   free(buf);
   free(idx);
   return ret;
}

/* Metadata: STREAMINFO, SEEKTABLE, VORBIS_COMMENT, PICTURE, kept APPLICATION/CUESHEET
   blocks (the CUESHEET of fl_options.cuesheet instead of the input's), PADDING. */
static int fl_flac_metadata_out(fl_flac_sink *s, const fl_format *f) {
   unsigned char hdr[4+4+34], zero[16], **pics = NULL, *cue = NULL;
   int i, k, npic = 0, ntag = 0, nblk = f->nblocks, *plen = NULL, cue_len = 0, ret = FL_OK;
   const char *vendor = "flapus";
   fl_u64 clen = 4+strlen(vendor)+4;  /* VORBIS_COMMENT length */
   char mask_tag[64];
   mask_tag[0] = 0;
   if (f->channel_mask) sprintf(mask_tag, "WAVEFORMATEXTENSIBLE_CHANNEL_MASK=0x%04X", (unsigned)f->channel_mask);
   for (i = 0; i < f->ntags; i++)
      if (fl_flac_tag_kind(f, f->tags[i]) == 1) {
         ntag++;
         clen += 4+strlen(f->tags[i]);
      }
   if (mask_tag[0]) {
      ntag++;
      clen += 4+strlen(mask_tag);
   }
   /* a block length has 24 bits: refuse what does not fit rather than lose it */
   if (ntag && clen > 0xFFFFFF) return FL_ERR_TOO_LARGE;
   for (i = 0; i < f->nblocks; i++)
      if (f->blocks[i].len > 0xFFFFFF) return FL_ERR_TOO_LARGE;
   if (s->cuesheet) {
      /* it needs the exact length for the lead-out */
      int line;
      const char *why;
      if (fl_exact_frames(f) <= 0) return FL_ERR_BAD_ARG;
      if ((ret = fl_cuesheet_block(s->cuesheet, f->rate, fl_cue_is_cd(f->channels, f->bits, f->rate), f->frames, &cue, &cue_len,
                                   &line, &why)) != FL_OK)
         return ret;
      for (i = 0, nblk = 1; i < f->nblocks; i++) nblk += f->blocks[i].type != 5;
   }
   /* pictures that decode to a valid block */
   pics = (unsigned char**)calloc(f->ntags+1, sizeof(*pics));
   plen = (int*)calloc(f->ntags+1, sizeof(int));
   if (!pics || !plen) {
      ret = FL_ERR_ALLOC;
      goto done;
   }
   for (i = 0; i < f->ntags; i++)
      if (strncmp(f->tags[i], "METADATA_BLOCK_PICTURE=", 23) == 0) {
         const char *b64 = f->tags[i]+23;
         int l = (int)strlen(b64), got;
         if (!(pics[npic] = (unsigned char*)malloc(l/4*3+3))) {
            ret = FL_ERR_ALLOC;
            goto done;
         }
         got = fl_base64_decode(b64, l, pics[npic]);
         if (got > 0xFFFFFF) {
            ret = FL_ERR_TOO_LARGE;
            npic++;
            goto done;
         }
         if (got > 0) plen[npic++] = got;
         else {
            free(pics[npic]);
            pics[npic] = NULL;
         }
      }
   /* a seek point every 10 s, filled in at the end (needs the length and a seekable file) */
   if (s->want_seek && s->f->seekable && f->frames > 0) {
      fl_u64 every = (fl_u64)s->rate*10;
      fl_u64 n = ((fl_u64)f->frames-1)/every+1;
      s->nseek = (int)FL_MIN(n, (1<<24)/18-1);
      if (!(s->seek = (fl_u64*)calloc((size_t)s->nseek*3, sizeof(fl_u64)))) {
         ret = FL_ERR_ALLOC;
         goto done;
      }
   }
   memcpy(hdr, "fLaC", 4);
   hdr[4] = (unsigned char)(!s->nseek && !ntag && !npic && !nblk && !s->padding ? 0x80 : 0);
   fl_put_be24(hdr+5, 34);
   memset(zero, 0, 16);
   fl_flac_streaminfo(s, hdr+8, !s->f->seekable && fl_exact_frames(f) > 0 ? (fl_u64)f->frames : 0, zero);
   if (fl_out_write(s->f, hdr, sizeof(hdr)) != sizeof(hdr)) {
      ret = FL_ERR_IO;
      goto done;
   }
   s->info_pos = 8;
   s->base.out_bytes = sizeof(hdr);
   if (s->nseek) {
      /* placeholders for now */
      unsigned char pt[18];
      memset(pt, 0, 18);
      memset(pt, 0xFF, 8);
      fl_block_header(s, 3, !ntag && !npic && !nblk && !s->padding, (fl_u32)s->nseek*18);
      s->seek_pos = (long)s->base.out_bytes-s->nseek*18;
      for (i = 0; i < s->nseek; i++) fl_out_write(s->f, pt, 18);
   }
   if (ntag) {
      unsigned char n4[4];
      fl_block_header(s, 4, !npic && !nblk && !s->padding, (fl_u32)clen);
      fl_put_le32(n4, (fl_u32)strlen(vendor));
      fl_out_write(s->f, n4, 4);
      fl_out_write(s->f, vendor, strlen(vendor));
      fl_put_le32(n4, ntag);
      fl_out_write(s->f, n4, 4);
      for (i = 0; i < f->ntags; i++)
         if (fl_flac_tag_kind(f, f->tags[i]) == 1) {
            fl_put_le32(n4, (fl_u32)strlen(f->tags[i]));
            fl_out_write(s->f, n4, 4);
            fl_out_write(s->f, f->tags[i], strlen(f->tags[i]));
         }
      if (mask_tag[0]) {
         fl_put_le32(n4, (fl_u32)strlen(mask_tag));
         fl_out_write(s->f, n4, 4);
         fl_out_write(s->f, mask_tag, strlen(mask_tag));
      }
   }
   for (i = 0; i < npic; i++) {
      fl_block_header(s, 6, i == npic-1 && !nblk && !s->padding, (fl_u32)plen[i]);
      fl_out_write(s->f, pics[i], plen[i]);
   }
   for (i = k = 0; i < f->nblocks; i++) {
      if (cue && f->blocks[i].type == 5) continue;
      fl_block_header(s, f->blocks[i].type, ++k == nblk && !s->padding, (fl_u32)f->blocks[i].len);
      fl_out_write(s->f, f->blocks[i].data, f->blocks[i].len);
   }
   if (cue) {
      fl_block_header(s, 5, !s->padding, (fl_u32)cue_len);
      fl_out_write(s->f, cue, cue_len);
   }
   if (s->padding) {
      unsigned char z[256];
      int left = s->padding;
      memset(z, 0, sizeof(z));
      fl_block_header(s, 1, 1, (fl_u32)s->padding);
      while (left > 0) {
         fl_out_write(s->f, z, FL_MIN(left, 256));
         left -= 256;
      }
   }
   ret = s->f->err ? FL_ERR_IO : FL_OK;
done:
   if (pics)
      for (i = 0; i < npic; i++) free(pics[i]);
   free(pics);
   free(plen);
   free(cue);
   return ret;
}

/* Frame header code of the sample rate (0 = only in STREAMINFO) and its extra bytes. */
static int fl_rate_code(int rate, int *extra) {
   static const int rate_codes[12] = {0, 88200, 176400, 192000, 8000, 16000, 22050, 24000, 32000, 44100, 48000, 96000};
   int i;
   *extra = 0;
   for (i = 1; i < 12; i++)
      if (rate_codes[i] == rate) return i;
   if (rate%1000 == 0 && rate/1000 <= 255) { *extra = 1; return 12; }
   if (rate <= 65535) { *extra = 2; return 13; }
   if (rate%10 == 0 && rate/10 <= 65535) { *extra = 2; return 14; }
   return 0;
}

/* Frame header code of the bit depth (0 = only in STREAMINFO). */
static int fl_bits_code(int bits) {
   switch (bits) {
   case 8: return 1;
   case 12: return 2;
   case 16: return 4;
   case 20: return 5;
   case 24: return 6;
   case 32: return 7;
   default: return 0;
   }
}

static int fl_flacenc_start(fl_sink *sk, const fl_format *f) {
   fl_flac_sink *s = (fl_flac_sink*)sk;
   int c, t, slen, extra;
   if (f->is_float) return FL_ERR_UNSUPPORTED;  /* FLAC is integer PCM only */
   if (f->channels < 1 || f->channels > 8 || f->bits < 4 || f->bits > 32 || f->rate < 1 || f->rate > FL_MAX_RATE) return FL_ERR_UNSUPPORTED;
   /* the subset needs the bit depth and rate in the frame headers (the frame API leaves
      the subset to the caller) */
   if (!s->lax && !s->frame_api && (!fl_bits_code(f->bits) || !fl_rate_code(f->rate, &extra))) return FL_ERR_NOT_SUBSET;
   s->C = f->channels;
   s->bits = f->bits;
   s->rate = f->rate;
   s->stereo = s->C == 2;
   fl_flac_level(&s->cfg, s->level, s->lax, s->rate);
   if (s->frame_api) {
      /* fl_flac_frame_encode(): the caller's block sizes */
      s->cfg.unit = 0;
      s->cfg.dp_search = 0;
      s->cfg.one_mode = 0;  /* no prefix sums */
      s->cfg.max_block = FL_FLAC_MAX_BLOCK;
   }
   if (s->cfg.dp_search) {
      fl_flac_level(&s->dcfg, 0, s->lax, s->rate);
      s->dcfg.max_porder = FL_MIN(s->cfg.max_porder, FL_EST_PORDER);
      s->dcfg.picks = 1;  /* level 0 tries 3 orders; one is enough to compare blocks */
      s->dcfg.max_order = s->cfg.max_order;
      s->dcfg.estimate = 1;
   }
   s->variable = s->cfg.unit > 0;
   fl_pool_init(&s->pool, s->nthreads);
   s->nthreads = s->pool.size;
   /* with many threads, several segments at a time give them enough blocks and frames */
   s->batch = FL_MAX(1, FL_MIN(FL_FLAC_BATCH, (s->nthreads+2)/4));
   if (s->cfg.unit) {
      int M = FL_FLAC_SEGMENT/s->cfg.unit, K = s->cfg.max_block/s->cfg.unit, n = s->batch*M+1;
      s->dp_cost = (fl_u64*)malloc(sizeof(fl_u64)*(M+1));
      s->dp_from = (int*)malloc(sizeof(int)*(M+1));
      s->cost = (fl_u64*)malloc(sizeof(fl_u64)*s->batch*M*K);
      s->cand = (int*)malloc(sizeof(int)*s->batch*M*K);
      s->around = (char*)malloc(n);
      s->pre = (fl_i64*)malloc(sizeof(fl_i64)*n);
      s->rest = (fl_i64*)malloc(sizeof(fl_i64)*n);
      if (!s->dp_cost || !s->dp_from || !s->cost || !s->cand || !s->around || !s->pre || !s->rest) return FL_ERR_ALLOC;
   }
   s->jobs = (fl_frame_job*)malloc(sizeof(fl_frame_job)*s->batch*(FL_FLAC_SEGMENT/16+2));
   s->wk = (fl_worker*)calloc(s->nthreads, sizeof(fl_worker));
   if (!s->jobs || !s->wk) return FL_ERR_ALLOC;
   fl_md5_init(&s->md5);
   slen = s->batch*FL_FLAC_SEGMENT+s->cfg.max_block+FL_SLACK;
   for (c = 0; c < s->C; c++)
      if (!(s->buf[c] = (fl_i32*)calloc(slen, sizeof(fl_i32)))) return FL_ERR_ALLOC;
   s->side = (fl_i32*)calloc(slen, sizeof(fl_i32));
   s->mid = (fl_i32*)calloc(slen, sizeof(fl_i32));
   if (!s->side || !s->mid) return FL_ERR_ALLOC;
   if (s->stereo && s->bits == 32 && !(s->side_bad = (int*)calloc(slen+1, sizeof(int)))) return FL_ERR_ALLOC;
   s->fu_ok = s->bits <= 26;
   if (s->fu_ok) {
      int ns = s->stereo ? 4 : s->C, o;
      for (c = 0; c < ns; c++) {
         if (!(s->fres[c] = (fl_i32*)malloc(sizeof(fl_i32)*slen))) return FL_ERR_ALLOC;
         for (o = 0; o < 5; o++)
            if (!(s->fu[c][o] = (fl_u32*)malloc(sizeof(fl_u32)*slen))) return FL_ERR_ALLOC;
      }
   }
   s->avx2 = fl_cpu_avx2();
   for (c = 0; c < FL_FLAC_BATCH*8; c++) s->pf[c/8][c%8].avx2 = s->avx2;
   for (t = 0; t < s->nthreads; t++) {
      fl_worker *w = &s->wk[t];
      w->dec.si.channels = s->C;
      w->dec.si.bits = s->bits;
      w->dec.si.rate = s->rate;
      if (fl_ws_alloc(&w->ws, s->cfg.max_block, s->cfg.max_porder) < 0 || (s->verify && fl_flac_dec_alloc(&w->dec, s->cfg.max_block) < 0) ||
          !(w->plans = (int*)malloc(sizeof(int)*8<<s->cfg.max_porder)))
         return FL_ERR_ALLOC;
      w->ws.avx2 = s->avx2;
   }
   if (!s->f->seekable) {
      /* stdout cannot seek back: STREAMINFO is final now, with the block size limits
         and unknown frame sizes and MD5 (like flac) */
      s->min_block = s->cfg.unit ? s->cfg.unit : s->cfg.fixed_block;
      s->max_block = s->cfg.unit ? s->cfg.max_block : s->cfg.fixed_block;
   } else s->min_frame = 0xFFFFFF;
   return fl_flac_metadata_out(s, f);
}

/* Frame header for frame/sample number num; returns its length in bytes. */
static int fl_frame_header(fl_flac_sink *s, unsigned char *h, int bs, int assignment, fl_u64 num) {
   int pos = 4, bcode, rcode, scode, i, extra_b = 0, extra_r;
   if (bs == 192) bcode = 1;
   else if (bs == 576 || bs == 1152 || bs == 2304 || bs == 4608) bcode = 2+fl_ilog(bs/576)-1;
   else if (bs >= 256 && bs <= 32768 && (bs&(bs-1)) == 0) bcode = 8+fl_ilog(bs/256)-1;
   else if (bs <= 256) { bcode = 6; extra_b = 1; }
   else { bcode = 7; extra_b = 2; }
   rcode = fl_rate_code(s->rate, &extra_r);
   scode = fl_bits_code(s->bits);
   h[0] = 0xFF;
   h[1] = (unsigned char)(0xF8|s->variable);
   h[2] = (unsigned char)(bcode<<4|rcode);
   h[3] = (unsigned char)(assignment<<4|scode<<1);
   if (num < 0x80) h[pos++] = (unsigned char)num;
   else {
      int len = 1;
      while (len < 6 && num >= ((fl_u64)1<<(5*len+6))) len++;
      h[pos++] = (unsigned char)(((0xFF<<(7-len))&0xFF)|(num>>(6*len)));
      for (i = len-1; i >= 0; i--) h[pos++] = (unsigned char)(0x80|((num>>(6*i))&0x3F));
   }
   if (extra_b == 1) h[pos++] = (unsigned char)(bs-1);
   else if (extra_b == 2) {
      h[pos++] = (unsigned char)((bs-1)>>8);
      h[pos++] = (unsigned char)(bs-1);
   }
   if (extra_r == 1) h[pos++] = (unsigned char)(s->rate/1000);
   else if (extra_r == 2) {
      int v = rcode == 13 ? s->rate : s->rate/10;
      h[pos++] = (unsigned char)(v>>8);
      h[pos++] = (unsigned char)v;
   }
   h[pos] = (unsigned char)fl_crc8(h, pos);
   return pos+1;
}

/* Header bits for the block size search (sample number assumed 4 bytes). */
static int fl_frame_header_bits(int bs) {
   int extra = 0;
   if (!(bs == 192 || bs == 576 || bs == 1152 || bs == 2304 || bs == 4608 || (bs >= 256 && bs <= 32768 && (bs&(bs-1)) == 0)))
      extra = bs <= 256 ? 8 : 16;
   return (4+4+1)*8+extra+16+4;
}

#define FL_FU(s, v) ((s)->fu_ok ? (fl_u32 *const*)(s)->fu[v] : NULL)

/* Stereo decorrelation for the block: always below 32 bits; with 32-bit audio only if the
   33-bit side channel fits in 32 bits there. */
static int fl_use_stereo(const fl_flac_sink *s, int off, int bs) {
   return s->stereo && (!s->side_bad || s->side_bad[off+bs] == s->side_bad[off]);
}

/* Prefix sums of source v for the block at batch position off. */
static fl_prefix *fl_pf(fl_flac_sink *s, int v, int off) { return &s->pf[off/FL_FLAC_SEGMENT][v]; }

/* The sources of a stereo frame, as fl_pf numbers them: left, right, side, mid. */
static void fl_stereo_src(const fl_flac_sink *s, const fl_i32 **src) {
   src[0] = s->buf[0];
   src[1] = s->buf[1];
   src[2] = s->side;
   src[3] = s->mid;
}

/* Encodes one frame into the worker's bit writer and (with verify) checks it by decoding. */
static int fl_encode_frame(fl_flac_sink *s, fl_worker *wk, fl_frame_job *job, fl_u64 num) {
   fl_sf sf[8], sfx[4];
   fl_bw *w = &wk->bw;
   const fl_i32 *ch[8];
   int c, i, assignment, hl, n, off = job->off, bs = job->len;
   size_t start, flen;
   unsigned char h[16];
   for (c = 0; c < s->C; c++) ch[c] = s->buf[c]+off;
   assignment = s->C-1;
   if (fl_use_stereo(s, off, bs)) {
      /* compare left/right, left/side, side/right and mid/side */
      const fl_i32 *src[4];
      fl_u64 costs[4];
      static const int asg[4] = {1, 8, 9, 10}, use[4][2] = {{0, 1}, {0, 2}, {2, 1}, {3, 2}};
      int m = 0, v;
      fl_stereo_src(s, src);
      if (s->cfg.one_mode) {
         for (v = 0; v < 4; v++) sfx[v].bits = fl_estimate_channel(&s->cfg, &wk->ws, fl_pf(s, v, off), src[v], off, bs, s->bits+(v == 2), 0);
         for (i = 0; i < 4; i++) costs[i] = sfx[use[i][0]].bits+sfx[use[i][1]].bits;
         for (i = 1; i < 4; i++)
            if (costs[i] < costs[m]) m = i;
      }
      for (v = 0; v < 4; v++)
         if (!s->cfg.one_mode || v == use[m][0] || v == use[m][1])
            fl_search_subframe(&s->cfg, &wk->ws, &wk->wc, src[v]+off, bs, s->bits+(v == 2), FL_FU(s, v), NULL, off, &sfx[v],
                               wk->plans+((size_t)v<<s->cfg.max_porder));
      if (!s->cfg.one_mode) {
         for (i = 0; i < 4; i++) costs[i] = sfx[use[i][0]].bits+sfx[use[i][1]].bits;
         for (i = 1; i < 4; i++)
            if (costs[i] < costs[m]) m = i;
      }
      assignment = asg[m];
      sf[0] = m == 2 ? sfx[2] : m == 3 ? sfx[3] : sfx[0];
      sf[1] = m == 0 || m == 2 ? sfx[1] : sfx[2];
      if (m >= 2) ch[0] = src[m == 2 ? 2 : 3]+off;
      if (m == 1 || m == 3) ch[1] = src[2]+off;
   } else {
      for (c = 0; c < s->C; c++)
         fl_search_subframe(&s->cfg, &wk->ws, &wk->wc, ch[c], bs, s->bits, FL_FU(s, c), NULL, off, &sf[c],
                            wk->plans+((size_t)c<<s->cfg.max_porder));
   }
   hl = fl_frame_header(s, h, bs, assignment, num);
   {
      size_t bound = 16+2;
      for (c = 0; c < s->C; c++) bound += (size_t)bs*33/8+64;
      if (fl_bw_reserve(w, bound) < 0) return FL_ERR_ALLOC;
   }
   start = w->len;
   memcpy(w->buf+w->len, h, hl);
   w->len += hl;
   for (c = 0; c < s->C; c++) {
      int side = (assignment == 8 && c == 1) || (assignment == 9 && c == 0) || (assignment == 10 && c == 1);
      fl_write_subframe(w, &s->cfg, &wk->ws, ch[c], bs, s->bits+side, &sf[c]);
   }
   fl_bw_align(w);
   {
      unsigned crc = fl_crc16(w->buf+start, w->len-start);
      w->buf[w->len++] = (unsigned char)(crc>>8);
      w->buf[w->len++] = (unsigned char)crc;
   }
   flen = w->len-start;
   /* decode the frame again and compare with the input */
   if (s->verify) {
      if (fl_flac_decode_frame(&wk->dec, w->buf+start, flen, &n) != flen || n != bs) return FL_ERR_INTERNAL;
      for (c = 0; c < s->C; c++) {
         const fl_i32 *x = s->buf[c]+off;
         for (i = 0; i < bs; i++)
            if (wk->dec.out[i*s->C+c] != x[i]) return FL_ERR_INTERNAL;
      }
   }
   job->pos = start;
   job->bytes = flen;
   return FL_OK;
}

/* Estimated cost of a block for the block size search. */
static fl_u64 fl_block_cost(fl_flac_sink *s, fl_worker *wk, int off, int bs) {
   fl_u64 cost = fl_frame_header_bits(bs);
   int c, en = s->dp_energy;
   if (s->cfg.dp_search) {
      fl_sf sf;
      fl_u64 v[4];
      if (fl_use_stereo(s, off, bs)) {
         const fl_i32 *src[4];
         fl_stereo_src(s, src);
         for (c = 0; c < 4; c++) {
            fl_search_subframe(&s->dcfg, &wk->ws, &wk->wc, src[c]+off, bs, s->bits+(c == 2), FL_FU(s, c), fl_pf(s, c, off), off, &sf, NULL);
            v[c] = sf.bits;
         }
         return cost+FL_MIN(FL_MIN(v[0]+v[1], v[0]+v[2]), FL_MIN(v[2]+v[1], v[3]+v[2]));
      }
      for (c = 0; c < s->C; c++) {
         fl_search_subframe(&s->dcfg, &wk->ws, &wk->wc, s->buf[c]+off, bs, s->bits, FL_FU(s, c), fl_pf(s, c, off), off, &sf, NULL);
         cost += sf.bits;
      }
      return cost;
   }
   if (fl_use_stereo(s, off, bs) && fl_pf(s, 0, off)->has_u && bs > 2) {
      /* the channel pair (left/right, left/side, side/right, mid/side) with the smallest
         order 2 fixed residual sums, then the estimates of its two channels only */
      static const int use[4][2] = {{0, 1}, {0, 2}, {2, 1}, {3, 2}};
      const fl_i32 *src[4];
      fl_u64 f2[4];
      int v, m = 0;
      fl_stereo_src(s, src);
      for (v = 0; v < 4; v++) {
         const fl_prefix *pf = fl_pf(s, v, off);
         f2[v] = pf->U[2][off-pf->base+bs-2]-pf->U[2][off-pf->base];
      }
      for (v = 1; v < 4; v++)
         if (f2[use[v][0]]+f2[use[v][1]] < f2[use[m][0]]+f2[use[m][1]]) m = v;
      for (c = 0; c < 2; c++) {
         v = use[m][c];
         cost += fl_estimate_channel(&s->cfg, &wk->ws, fl_pf(s, v, off), src[v], off, bs, s->bits+(v == 2), en);
      }
   } else if (fl_use_stereo(s, off, bs)) {
      fl_u64 a = fl_estimate_channel(&s->cfg, &wk->ws, fl_pf(s, 0, off), s->buf[0], off, bs, s->bits, en);
      fl_u64 b = fl_estimate_channel(&s->cfg, &wk->ws, fl_pf(s, 1, off), s->buf[1], off, bs, s->bits, en);
      fl_u64 sc = fl_estimate_channel(&s->cfg, &wk->ws, fl_pf(s, 2, off), s->side, off, bs, s->bits+1, en);
      fl_u64 m = fl_estimate_channel(&s->cfg, &wk->ws, fl_pf(s, 3, off), s->mid, off, bs, s->bits, en);
      cost += FL_MIN(FL_MIN(a+b, a+sc), FL_MIN(sc+b, m+sc));
   } else {
      for (c = 0; c < s->C; c++) cost += fl_estimate_channel(&s->cfg, &wk->ws, fl_pf(s, c, off), s->buf[c], off, bs, s->bits, en);
   }
   return cost;
}

/* Blocks of the first search: k = 2^a units from every k/2-th unit, k = 3*2^a units from
   every 2^a-th unit, and the longest blocks (K units) from every (K&-K)-th unit. With a
   refinement to follow, every K/3-th longest block is enough if 3 divides K (they still
   chain), and with thin the 3*2^a blocks are left to the refinement. */
static int fl_dp_first(int K, int i, int k, int refine, int thin) {
   int low = k&-k;
   if (k != K && k != low && (k != 3*low || thin)) return 0;
   if (k == K && refine && K%3 == 0) return i%(K/3) == 0;
   return i%(k == low && k > 1 ? k/2 : low) == 0;
}

/* Thread body: costs of the candidates that have none yet. */
static void fl_cost_job(void *ctx, int t, int nt) {
   fl_flac_sink *s = (fl_flac_sink*)ctx;
   int u = s->cfg.unit, K = s->cfg.max_block/u, j;
   (void)nt;
   while ((j = fl_pool_next(&s->pool)) < s->ncand) {
      int x = s->cand[j], off = x/K*u, end = FL_MIN(off/FL_FLAC_SEGMENT*FL_FLAC_SEGMENT+FL_FLAC_SEGMENT, s->seg_len);
      int bs = FL_MIN((x%K+1)*u, end-off);
      if (s->cost[x] == ~(fl_u64)0) s->cost[x] = fl_block_cost(s, &s->wk[t], off, bs);
   }
}

/* Cheapest chain of costed blocks over the M units of segment g of the batch: dp_from[i] is
   where the block ending at unit i starts. */
static void fl_dp_path(fl_flac_sink *s, int g, int M, int K) {
   const fl_u64 *cost = s->cost+(size_t)g*(FL_FLAC_SEGMENT/s->cfg.unit)*K;
   fl_u64 *best = s->dp_cost;
   int i, k;
   best[0] = 0;
   for (i = 1; i <= M; i++) best[i] = ~(fl_u64)0;
   for (i = 0; i < M; i++)
      for (k = 1; k <= K && i+k <= M; k++) {
         fl_u64 c = cost[(size_t)i*K+k-1], cst;
         if (c == ~(fl_u64)0 || best[i] == ~(fl_u64)0) continue;
         if ((cst = best[i]+c) < best[i+k]) {
            best[i+k] = cst;
            s->dp_from[i+k] = i;
         }
      }
}

/* After fl_dp_path, along the cheapest chains: rest[i] = cost from unit i to the end of the
   segment, pre[i] = cost from its start to unit i minus that of the whole segment. A block
   with cost c makes the segment pre[i]+c+rest[i+k] dearer. */
static void fl_dp_rest(fl_flac_sink *s, int g, int M, int K) {
   int i, k, base = g*(FL_FLAC_SEGMENT/s->cfg.unit);
   const fl_u64 *cost = s->cost+(size_t)base*K;
   fl_i64 *rest = s->rest+base;
   for (i = M-1; i >= 0; i--) {
      s->pre[base+i] = (fl_i64)(s->dp_cost[i]-s->dp_cost[M]);
      rest[i] = (fl_i64)1<<60;
      for (k = 1; k <= K && i+k <= M; k++) {
         fl_u64 c = cost[(size_t)i*K+k-1];
         if (c != ~(fl_u64)0) rest[i] = FL_MIN(rest[i], (fl_i64)c+(i+k < M ? rest[i+k] : 0));
      }
   }
}

/* Thread body: the frames of the batch. */
static void fl_frame_job_run(void *ctx, int t, int nt) {
   fl_flac_sink *s = (fl_flac_sink*)ctx;
   int j;
   (void)nt;
   while ((j = fl_pool_next(&s->pool)) < s->njobs) {
      fl_frame_job *job = &s->jobs[j];
      fl_u64 num = s->variable ? s->sample_pos+job->off : s->frame_no+j;
      job->worker = t;
      job->err = fl_encode_frame(s, &s->wk[t], job, num);
   }
}

/* Adds the first len buffered samples to the MD5. */
static void fl_flac_md5(fl_flac_sink *s, int len) {
   fl_i32 tmp[4096];
   int i, j, k, c, C = s->C;
   for (i = 0; i < len; i += k) {
      k = FL_MIN(len-i, 4096/C);
      for (c = 0; c < C; c++)
         for (j = 0; j < k; j++) tmp[j*C+c] = s->buf[c][i+j];
      fl_md5_samples(&s->md5, tmp, (size_t)k*C, s->bits);
   }
}

/* Thread body: per segment of the batch and source, the side or mid samples, the fixed
   residuals and (with prep_prefix) the prefix sums; item 0 is the MD5 (with prep_md5). */
static void fl_source_job(void *ctx, int t, int nt) {
   fl_flac_sink *s = (fl_flac_sink*)ctx;
   int ns = s->stereo ? 4 : s->C, nseg = (s->seg_len+FL_FLAC_SEGMENT-1)/FL_FLAC_SEGMENT, j, i, o;
   (void)t;
   (void)nt;
   while ((j = fl_pool_next(&s->pool)-s->prep_md5) < nseg*ns) {
      int g = j/ns, v = j%ns, base = g*FL_FLAC_SEGMENT, len = FL_MIN(FL_FLAC_SEGMENT, s->seg_len-base), bps;
      fl_i32 *src;
      fl_u32 *fu[5];
      if (j < 0) {
         fl_flac_md5(s, s->seg_len);
         continue;
      }
      src = (!s->stereo || v < 2 ? s->buf[v] : v == 2 ? s->side : s->mid)+base;
      bps = s->bits+(s->stereo && v == 2);
      if (s->stereo && v >= 2 && !s->side_bad) {
         const fl_i32 *l = s->buf[0]+base, *r = s->buf[1]+base;
         if (v == 2)
            for (i = 0; i < len; i++) src[i] = l[i]-r[i];
         else
            for (i = 0; i < len; i++) src[i] = (fl_i32)(((fl_i64)l[i]+r[i])>>1);
      }
      for (o = 0; o < 5 && s->fu_ok; o++) fu[o] = s->fu[v][o]+base;
      for (o = 0; o <= 4 && o < len && s->fu_ok; o++)
         fl_fixed_residual(src, len, o, bps, s->avx2 && bps <= 27 ? NULL : s->fres[v]+base, fu[o], s->avx2);
      s->pf[g][v].base = base;
      s->prep_fail[j] = s->prep_prefix &&
                        fl_prefix_build(&s->pf[g][v], src, s->fu_ok ? fu : NULL, len, bps, s->prep_quick, s->prep_light, s->prep_step) < 0;
   }
}

/* Side, mid, the fixed residuals of the first len buffered samples, (with prefix) their
   prefix sums and the MD5, in parallel. Returns 0 or -1. */
static int fl_flac_segment_prep(fl_flac_sink *s, int len, int prefix) {
   int i, n = (len+FL_FLAC_SEGMENT-1)/FL_FLAC_SEGMENT*(s->stereo ? 4 : s->C);
   s->seg_len = len;
   if (s->side_bad) {
      /* 32-bit stereo: side and mid here, to count the side samples beyond 32 bits */
      const fl_i32 *l = s->buf[0], *r = s->buf[1];
      for (i = 0; i < len; i++) {
         fl_i64 d = (fl_i64)l[i]-r[i];
         s->side[i] = (fl_i32)FL_MAX(-0x7FFFFFFF, FL_MIN(0x7FFFFFFF, d));
         s->mid[i] = (fl_i32)(((fl_i64)l[i]+r[i])>>1);
         s->side_bad[i+1] = s->side_bad[i]+(d != s->side[i]);
      }
   }
   s->prep_prefix = prefix;
   s->prep_md5 = !s->frame_api;
   fl_pool_run(&s->pool, fl_source_job, s, n+s->prep_md5);
   for (i = 0; i < n; i++)
      if (s->prep_fail[i]) return -1;
   return 0;
}

/* Encodes the first 'len' buffered samples and shifts the rest down. */
static int fl_flac_process(fl_flac_sink *s, int len) {
   int ret = FL_OK, c, i, j, pos = 0;
   if (len <= 0) return FL_OK;
   s->njobs = 0;
   /* prefix sums for the block costs and quick estimates */
   s->prep_light = s->cfg.unit && s->cfg.dp_search;
   s->prep_quick = !s->prep_light || (s->cfg.one_mode && s->stereo);
   s->prep_step = s->cfg.unit ? s->cfg.unit : s->cfg.fixed_block;
   if (fl_flac_segment_prep(s, len, s->cfg.unit || (s->cfg.one_mode && s->stereo)) < 0) return FL_ERR_ALLOC;
   if (!s->cfg.unit) {
      for (pos = 0; pos < len; pos += s->cfg.fixed_block) {
         s->jobs[s->njobs].off = pos;
         s->jobs[s->njobs++].len = FL_MIN(s->cfg.fixed_block, len-pos);
      }
   } else {
      /* block sizes by dynamic programming over a grid of 'unit' samples, per segment of the
         batch: first with a sparse set of blocks, then with every block whose ends lie near
         a boundary of the first result */
      int u = s->cfg.unit, K = s->cfg.max_block/u, S = FL_FLAC_SEGMENT/u, k, ncut, r = s->cfg.refine, d, g;
      int nseg = (len+FL_FLAC_SEGMENT-1)/FL_FLAC_SEGMENT, *from = s->dp_from, *cuts = (int*)malloc(sizeof(int)*(S+1));
      if (!cuts) return FL_ERR_ALLOC;
      s->ncand = 0;
      for (g = 0; g < nseg; g++) {
         int M = (FL_MIN(FL_FLAC_SEGMENT, len-g*FL_FLAC_SEGMENT)+u-1)/u;
         for (i = 0; i < M; i++)
            for (k = 1; k <= K && i+k <= M; k++) {
               int x = (g*S+i)*K+k-1;
               s->cost[x] = ~(fl_u64)0;
               if (fl_dp_first(K, i, k, r, s->cfg.thin) || i+k == M) s->cand[s->ncand++] = x;
            }
      }
      /* with a refinement to follow, the quick estimate costs the first pass from the
         residual energy */
      s->dp_energy = r && !s->cfg.dp_search;
      fl_pool_run(&s->pool, fl_cost_job, s, s->ncand);
      if (r) {
         s->ncand = 0;
         for (g = 0; g < nseg; g++) {
            int M = (FL_MIN(FL_FLAC_SEGMENT, len-g*FL_FLAC_SEGMENT)+u-1)/u;
            char *around = s->around+g*S;
            fl_dp_path(s, g, M, K);
            memset(around, 0, M+1);
            for (i = M; ; i = from[i]) {
               for (d = -r; d <= r; d++)
                  if (i+d >= 0 && i+d <= M) around[i+d] = 1;
               if (!i) break;
            }
            for (i = 0; i < M; i++)
               for (k = 1; k <= K && i+k <= M && around[i]; k++)
                  if (around[i+k]) s->cand[s->ncand++] = (g*S+i)*K+k-1;
            if (s->dp_energy) fl_dp_rest(s, g, M, K);
         }
         if (s->dp_energy) {
            /* the energy of these blocks too: those that make the segment dearer by more than
               1/16 of their own cost are left out, the others are costed anew */
            fl_pool_run(&s->pool, fl_cost_job, s, s->ncand);
            for (i = j = 0; i < s->ncand; i++) {
               int x = s->cand[i], b = x/K, e = b+x%K+1;
               fl_i64 more = s->pre[b]+(fl_i64)s->cost[x]+(e%S && e*u < len ? s->rest[e] : 0);
               if (more <= (fl_i64)(s->cost[x]>>4)) s->cand[j++] = x;
            }
            s->ncand = j;
            memset(s->cost, 0xFF, sizeof(fl_u64)*((len+u-1)/u)*K);
            s->dp_energy = 0;
         }
         fl_pool_run(&s->pool, fl_cost_job, s, s->ncand);
      }
      for (g = 0; g < nseg; g++) {
         int M = (FL_MIN(FL_FLAC_SEGMENT, len-g*FL_FLAC_SEGMENT)+u-1)/u, base = g*FL_FLAC_SEGMENT;
         fl_dp_path(s, g, M, K);
         for (ncut = 0, i = M; i > 0; i = from[i]) cuts[ncut++] = i;
         for (k = ncut-1; k >= 0; k--) {
            int end = FL_MIN(base+cuts[k]*u, len);
            s->jobs[s->njobs].off = pos;
            s->jobs[s->njobs++].len = end-pos;
            pos = end;
         }
      }
      free(cuts);
   }
   fl_pool_run(&s->pool, fl_frame_job_run, s, s->njobs);
   /* write the frames in order */
   for (j = 0; j < s->njobs && ret == FL_OK; j++) {
      fl_frame_job *job = &s->jobs[j];
      fl_u32 flen = (fl_u32)job->bytes;
      if ((ret = job->err) != FL_OK) break;
      if (s->seek_k < s->nseek) {
         /* the frame holding the next target (every 10 s) becomes a seek point; further
            targets in the same frame leave placeholders at the end of the table */
         fl_u64 first = s->sample_pos+job->off, every = (fl_u64)s->rate*10;
         if ((fl_u64)s->seek_k*every < first+job->len) {
            fl_u64 *pt = s->seek+3*s->seek_fill++;
            pt[0] = first;
            pt[1] = s->frame_bytes;
            pt[2] = (fl_u64)job->len;
            while (s->seek_k < s->nseek && (fl_u64)s->seek_k*every < first+job->len) s->seek_k++;
         }
      }
      s->frame_bytes += flen;
      if (fl_out_write(s->f, s->wk[job->worker].bw.buf+job->pos, flen) != flen) ret = FL_ERR_IO;
      s->base.out_bytes += flen;
      if (flen < s->min_frame) s->min_frame = flen;
      if (flen > s->max_frame) s->max_frame = flen;
      if (job->len > s->max_block) s->max_block = job->len;
      if (s->last_block && (s->min_block == 0 || s->last_block < s->min_block)) s->min_block = s->last_block;
      s->last_block = job->len;
   }
   for (i = 0; i < s->nthreads; i++) s->wk[i].bw.len = 0;
   s->sample_pos += len;
   s->frame_no += s->njobs;
   s->base.out_frames = (fl_i64)s->sample_pos;
   for (c = 0; c < s->C; c++) memmove(s->buf[c], s->buf[c]+len, sizeof(fl_i32)*(s->have-len));
   s->have -= len;
   return ret;
}

static int fl_flacenc_write(fl_sink *sk, const fl_i32 *pcm, int n) {
   fl_flac_sink *s = (fl_flac_sink*)sk;
   int C = s->C, i, c, shift = 32-s->bits;
   for (i = 0; i < n*C; i++) {
      /* samples must fit in the declared bits */
      if (shift && (fl_i32)((fl_u32)pcm[i]<<shift)>>shift != pcm[i]) return FL_ERR_BAD_FILE;
   }
   while (n > 0) {
      int k = FL_MIN(n, s->batch*FL_FLAC_SEGMENT-s->have), ret;
      for (c = 0; c < C; c++) {
         fl_i32 *d = s->buf[c]+s->have;
         for (i = 0; i < k; i++) d[i] = pcm[i*C+c];
      }
      s->have += k;
      pcm += (size_t)k*C;
      n -= k;
      if (s->have == s->batch*FL_FLAC_SEGMENT &&
          (ret = fl_flac_process(s, s->batch*(s->cfg.unit ? FL_FLAC_SEGMENT : FL_FLAC_SEGMENT/s->cfg.fixed_block*s->cfg.fixed_block))) != FL_OK)
         return ret;
   }
   return FL_OK;
}

static int fl_flacenc_finish(fl_sink *sk) {
   fl_flac_sink *s = (fl_flac_sink*)sk;
   unsigned char info[34], md5[16];
   int ret = fl_flac_process(s, s->have);
   if (ret != FL_OK) return ret;
   if (!s->f->seekable) goto done;  /* STREAMINFO was written in start() */
   fl_md5_final(&s->md5, md5);
   if (s->frame_no == 0) s->min_frame = 0;
   if (!s->cfg.unit) {
      s->min_block = s->max_block = s->cfg.fixed_block;
   } else {
      if (s->min_block == 0) s->min_block = s->last_block;
      if (s->max_block < 16) s->max_block = 16;
      if (s->min_block < 16) s->min_block = 16;
   }
   fl_flac_streaminfo(s, info, s->sample_pos, md5);
   if (fl_out_seek(s->f, s->info_pos) != 0 || fl_out_write(s->f, info, 34) != 34) return FL_ERR_IO;
   if (s->nseek) {
      unsigned char pt[18];
      int i;
      if (fl_out_seek(s->f, s->seek_pos) != 0) return FL_ERR_IO;
      for (i = 0; i < s->nseek; i++) {
         memset(pt, 0, 18);
         if (i < s->seek_fill) {
            fl_put_be64(pt, s->seek[3*i]);
            fl_put_be64(pt+8, s->seek[3*i+1]);
            pt[16] = (unsigned char)(s->seek[3*i+2]>>8);
            pt[17] = (unsigned char)s->seek[3*i+2];
         } else memset(pt, 0xFF, 8);
         if (fl_out_write(s->f, pt, 18) != 18) return FL_ERR_IO;
      }
   }
done:
   ret = fl_out_close(s->f);
   s->f = NULL;
   return ret;
}

static void fl_flacenc_destroy(fl_sink *sk) {
   fl_flac_sink *s = (fl_flac_sink*)sk;
   int c;
   fl_pool_free(&s->pool);
   fl_out_close(s->f);
   for (c = 0; c < 8; c++) {
      int o, g;
      free(s->buf[c]);
      for (g = 0; g < FL_FLAC_BATCH; g++) fl_prefix_free(&s->pf[g][c]);
      for (o = 0; o < 5; o++) free(s->fu[c][o]);
      free(s->fres[c]);
   }
   free(s->side);
   free(s->side_bad);
   free(s->seek);
   free(s->mid);
   free(s->cost);
   free(s->cand);
   free(s->around);
   free(s->pre);
   free(s->rest);
   free(s->dp_cost);
   free(s->dp_from);
   free(s->jobs);
   if (s->wk)
      for (c = 0; c < s->nthreads; c++) {
         fl_ws_free(&s->wk[c].ws);
         free(s->wk[c].plans);
         fl_wcache_free(&s->wk[c].wc);
         fl_flac_dec_free(&s->wk[c].dec);
         free(s->wk[c].bw.buf);
      }
   free(s->wk);
   free(s);
}

static fl_sink *fl_flac_sink_create(fl_out *out, const fl_options *opt, int *err) {
   fl_flac_sink *s = (fl_flac_sink*)calloc(1, sizeof(*s));
   if (!s) {
      *err = FL_ERR_ALLOC;
      return NULL;
   }
   /* the configuration is completed in start(), when the rate is known */
   s->level = opt->flac_level;
   s->lax = opt->flac_lax;
   s->padding = opt->padding;
   s->want_seek = opt->flac_seektable;
   s->verify = opt->flac_verify;
   s->cuesheet = opt->cuesheet;
   s->nthreads = opt->threads > 0 ? opt->threads : opt->threads == 0 ? fl_cpu_count() : 1;
   if (s->nthreads > FL_MAX_THREADS) s->nthreads = FL_MAX_THREADS;
   if (s->nthreads < 1) s->nthreads = 1;
   s->base.start = fl_flacenc_start;
   s->base.write = fl_flacenc_write;
   s->base.finish = fl_flacenc_finish;
   s->base.destroy = fl_flacenc_destroy;
   s->f = out;
   return &s->base;
}

/* ---- Public FLAC frame encoder ---- */
struct fl_flac_frame_encoder {
   fl_flac_sink *s;
   fl_md5 md5;
   fl_u64 total;
   fl_u32 min_frame, max_frame;
   int min_block, max_block, last_block;  /* min_block: without the last block, as STREAMINFO counts */
};

static size_t fl_null_write(void *user, const void *p, size_t n) {
   (void)user;
   (void)p;
   return n;
}

FLDEF fl_flac_frame_encoder *fl_flac_frame_encoder_create(int channels, int rate, int bits, const fl_options *opt_in, int *error) {
   static const fl_io null_io = {NULL, NULL, fl_null_write, NULL};
   fl_flac_frame_encoder *e;
   fl_options opt;
   fl_format f;
   fl_out *out;
   int err = FL_ERR_BAD_ARG;
   if (opt_in) opt = *opt_in;
   else fl_options_init(&opt);
   if (error) *error = FL_ERR_BAD_ARG;
   if (fl_check_options(&opt) != FL_OK || channels < 1 || channels > 8 || bits < 4 || bits > 32 || rate < 1 || rate > FL_MAX_RATE)
      return NULL;
   opt.padding = 0;
   opt.flac_seektable = 0;
   if (!(e = (fl_flac_frame_encoder*)calloc(1, sizeof(*e))) || !(out = fl_out_from_io(&null_io))) {
      free(e);
      if (error) *error = FL_ERR_ALLOC;
      return NULL;
   }
   if (!(e->s = (fl_flac_sink*)fl_flac_sink_create(out, &opt, &err))) {
      fl_out_close(out);
      free(e);
      if (error) *error = err;
      return NULL;
   }
   e->s->frame_api = 1;
   e->s->nthreads = 1;
   fl_format_init(&f);
   f.channels = channels;
   f.rate = rate;
   f.bits = f.container_bits = bits;
   if ((err = e->s->base.start(&e->s->base, &f)) != FL_OK) {
      fl_flac_frame_encoder_destroy(e);
      if (error) *error = err;
      return NULL;
   }
   e->s->variable = 1;  /* frames carry sample numbers */
   fl_md5_init(&e->md5);
   e->min_frame = 0xFFFFFF;
   if (error) *error = FL_OK;
   return e;
}

FLDEF int fl_flac_frame_encode(fl_flac_frame_encoder *e, const int *pcm, int frames, unsigned char *out, int max_bytes) {
   fl_flac_sink *s = e->s;
   fl_frame_job job;
   int C = s->C, shift = 32-s->bits, c, i, ret;
   if (frames < 1 || frames > FL_FLAC_MAX_BLOCK || !out) return FL_ERR_BAD_ARG;
   for (i = 0; i < frames*C; i++)
      if (shift && (fl_i32)((fl_u32)pcm[i]<<shift)>>shift != pcm[i]) return FL_ERR_BAD_ARG;  /* beyond bits */
   for (c = 0; c < C; c++)
      for (i = 0; i < frames; i++) s->buf[c][i] = pcm[i*C+c];
   fl_flac_segment_prep(s, frames, 0);
   memset(&job, 0, sizeof(job));
   job.len = frames;
   s->wk[0].bw.len = 0;
   if ((ret = fl_encode_frame(s, &s->wk[0], &job, e->total)) != FL_OK) return ret;
   if (job.bytes > (size_t)max_bytes) return FL_ERR_BAD_ARG;
   memcpy(out, s->wk[0].bw.buf+job.pos, job.bytes);
   fl_md5_samples(&e->md5, pcm, (size_t)frames*C, s->bits);
   e->total += frames;
   if (job.bytes < e->min_frame) e->min_frame = (fl_u32)job.bytes;
   if (job.bytes > e->max_frame) e->max_frame = (fl_u32)job.bytes;
   if (e->last_block && (!e->min_block || e->last_block < e->min_block)) e->min_block = e->last_block;
   e->last_block = frames;
   if (frames > e->max_block) e->max_block = frames;
   return (int)job.bytes;
}

FLDEF void fl_flac_frame_encoder_streaminfo(const fl_flac_frame_encoder *e, unsigned char info[34]) {
   fl_flac_sink *s = e->s;
   fl_md5 m = e->md5;
   unsigned char md5[16];
   fl_md5_final(&m, md5);
   s->min_block = FL_MAX(16, e->min_block ? e->min_block : e->last_block);
   s->max_block = FL_MAX(16, e->max_block);
   s->min_frame = e->total ? e->min_frame : 0;
   s->max_frame = e->max_frame;
   fl_flac_streaminfo(s, info, e->total, md5);
}

FLDEF void fl_flac_frame_encoder_destroy(fl_flac_frame_encoder *e) {
   if (!e) return;
   if (e->s) e->s->base.destroy(&e->s->base);
   free(e);
}
