/* ---- Common types and helpers ---- */
/* Linux with -std=c99 and the like declares only ISO C: ask for POSIX (lstat) too, before
   the first system header. */
#if defined(__linux__) && defined(__STRICT_ANSI__) && !defined(_POSIX_C_SOURCE) && !defined(_XOPEN_SOURCE) && \
    !defined(_DEFAULT_SOURCE) && !defined(_GNU_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <limits.h>
#include <locale.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <process.h>
#elif defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <utime.h>
#include <sys/types.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <sys/attr.h>
#endif
#endif
#include <time.h>

typedef signed char fl_i8;
typedef unsigned char fl_u8;
typedef short fl_i16;
typedef unsigned short fl_u16;
typedef int fl_i32;
typedef unsigned int fl_u32;
typedef long long fl_i64;
typedef unsigned long long fl_u64;

#define FL_MIN(a,b) ((a) < (b) ? (a) : (b))
#define FL_MAX(a,b) ((a) > (b) ? (a) : (b))
#define FL_MAX_RATE 1048575  /* highest sample rate (FLAC STREAMINFO limit) */

/* UTF-8 paths on Windows. A path that is valid UTF-8 is opened with the wide API, so
   names outside the ANSI code page work. Anything else (a path in the ANSI code page,
   as argv gives it) goes to fopen/remove unchanged, as before. */
#ifdef _WIN32
/* The path as UTF-16 (free it), or NULL if it is not valid UTF-8. */
static wchar_t *fl_widen(const char *path) {
   int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
   wchar_t *w;
   if (n <= 0 || !(w = (wchar_t*)malloc(sizeof(wchar_t)*(size_t)n))) return NULL;
   MultiByteToWideChar(CP_UTF8, 0, path, -1, w, n);
   return w;
}
#endif

/* The path "-" is stdin for input and stdout for output. */
static int fl_is_std(const char *path) { return path[0] == '-' && path[1] == 0; }

static FILE *fl_fopen(const char *path, const char *mode) {
#ifdef _WIN32
   wchar_t *w;
#endif
   if (fl_is_std(path)) {
      FILE *f = mode[0] == 'r' ? stdin : stdout;
#ifdef _WIN32
      _setmode(_fileno(f), _O_BINARY);
#endif
      return f;
   }
#ifdef _WIN32
   w = fl_widen(path);
   if (w) {
      wchar_t wmode[8];
      FILE *f;
      int i;
      for (i = 0; mode[i] && i < 7; i++) wmode[i] = (wchar_t)(unsigned char)mode[i];
      wmode[i] = 0;
      f = _wfopen(w, wmode);
      free(w);
      return f;
   }
#endif
   return fopen(path, mode);
}

/* fclose, but stdin and stdout stay open (stdout is only flushed). */
static int fl_fclose(FILE *f) {
   if (f == stdin) return 0;
   return f == stdout ? fflush(f) : fclose(f);
}

static int fl_remove(const char *path) {
#ifdef _WIN32
   wchar_t *w;
#endif
   if (fl_is_std(path)) return 0;  /* nothing to remove */
#ifdef _WIN32
   w = fl_widen(path);
   if (w) {
      int r = _wremove(w);
      free(w);
      return r;
   }
#endif
   return remove(path);
}

/* A 32-bit number that differs between calls, processes and runs (for Ogg serials). */
static fl_u32 fl_random32(const void *salt) {
   static fl_u32 counter;
   fl_u64 x = (fl_u64)time(NULL);
#ifdef _WIN32
   x ^= (fl_u64)_getpid()<<32;
#elif defined(__unix__) || defined(__APPLE__)
   x ^= (fl_u64)getpid()<<32;
#endif
   x ^= (fl_u64)clock()<<16^(fl_u64)(size_t)salt^(fl_u64)(size_t)&x<<8^(fl_u64)++counter<<48;
   /* splitmix64 finalizer */
   x = (x^(x>>30))*0xbf58476d1ce4e5b9ULL;
   x = (x^(x>>27))*0x94d049bb133111ebULL;
   return (fl_u32)((x^(x>>31))>>32);
}

/* 1 if something exists at path, also a file that cannot be read or a dangling link. */
static int fl_file_exists(const char *path) {
#ifdef _WIN32
   wchar_t *w;
   HANDLE h;
   DWORD e;
#elif defined(__unix__) || defined(__APPLE__)
   struct stat st;
#else
   FILE *f;
#endif
   if (fl_is_std(path)) return 0;
#ifdef _WIN32
   /* no access rights needed: only whether it can be found */
   if ((w = fl_widen(path))) {
      h = CreateFileW(w, 0, FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
      free(w);
   } else h = CreateFileA(path, 0, FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
   if (h != INVALID_HANDLE_VALUE) {
      CloseHandle(h);
      return 1;
   }
   e = GetLastError();
   return e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION;
#elif defined(__unix__) || defined(__APPLE__)
   return lstat(path, &st) == 0;
#else
   if ((f = fl_fopen(path, "rb"))) fclose(f);
   return f != NULL;
#endif
}

/* Creates path as a new empty file, never opening an existing one (or a link). Returns 1,
   0 if path exists, or -1 on another error. */
static int fl_create_new(const char *path) {
#ifdef _WIN32
   wchar_t *w;
   HANDLE h;
   DWORD e;
   if ((w = fl_widen(path))) {
      h = CreateFileW(w, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
      free(w);
   } else h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
   if (h == INVALID_HANDLE_VALUE) {
      e = GetLastError();
      return e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS ? 0 : -1;
   }
   CloseHandle(h);
   return 1;
#elif defined(__unix__) || defined(__APPLE__)
   int fd = open(path, O_WRONLY|O_CREAT|O_EXCL, 0666);
   if (fd < 0) return errno == EEXIST ? 0 : -1;
   close(fd);
   return 1;
#else
   FILE *f;
   if (fl_file_exists(path)) return 0;
   if (!(f = fl_fopen(path, "wb"))) return -1;
   fclose(f);
   return 1;
#endif
}

/* Creates a new empty file next to path ("path.1a2b3c4d.tmp") and returns its name (free
   it), or NULL. */
static char *fl_temp_path(const char *path) {
   size_t n = strlen(path);
   char *t = (char*)malloc(n+14);
   int tries, r;
   if (!t) return NULL;
   for (tries = 0; tries < 100; tries++) {
      sprintf(t, "%s.%08x.tmp", path, (unsigned)fl_random32(t));
      if ((r = fl_create_new(t)) > 0) return t;
      if (r < 0) break;
   }
   free(t);
   return NULL;
}

/* 1 if path is a symbolic link (any reparse point on Windows) or a file with several hard
   links: replacing it would cut the link instead of changing the file. */
static int fl_is_link(const char *path) {
#ifdef _WIN32
   wchar_t *w = fl_widen(path);
   DWORD share = FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE, flags = FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_BACKUP_SEMANTICS;
   BY_HANDLE_FILE_INFORMATION info;
   HANDLE h;
   int link;
   if (w) {
      h = CreateFileW(w, 0, share, NULL, OPEN_EXISTING, flags, NULL);
      free(w);
   } else h = CreateFileA(path, 0, share, NULL, OPEN_EXISTING, flags, NULL);
   if (h == INVALID_HANDLE_VALUE) return 0;
   link = GetFileInformationByHandle(h, &info) && ((info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT) || info.nNumberOfLinks > 1);
   CloseHandle(h);
   return link;
#elif defined(__unix__) || defined(__APPLE__)
   struct stat st;
   return lstat(path, &st) == 0 && (S_ISLNK(st.st_mode) || st.st_nlink > 1);
#else
   (void)path;
   return 0;
#endif
}

/* Copies the file from into the file to (through a link) and removes from. Returns 0, or -1
   with from kept if to may have been changed. */
static int fl_copy_over(const char *from, const char *to) {
   FILE *a = fl_fopen(from, "rb"), *b = a ? fl_fopen(to, "wb") : NULL;
   char *buf = (char*)malloc(1<<20);
   size_t n;
   int ok = a && b && buf;
   while (ok && (n = fread(buf, 1, 1<<20, a)) > 0) ok = fwrite(buf, 1, n, b) == n;
   if (a && ferror(a)) ok = 0;
   if (a) fclose(a);
   if (b && fclose(b) != 0) ok = 0;
   free(buf);
   if (ok) fl_remove(from);
   return ok ? 0 : -1;
}

/* Moves from over to (replacing it). Keeps the permissions of a replaced file, and copies
   into a link (fl_is_link) instead of replacing it. Returns 0, -1 if to is unchanged or -2
   if from is kept because to may have been changed. */
static int fl_rename_over(const char *from, const char *to) {
#ifdef _WIN32
   wchar_t *wf, *wt;
   int ok;
#elif defined(__unix__) || defined(__APPLE__)
   struct stat st;
#endif
   if (fl_is_link(to)) return fl_copy_over(from, to) == 0 ? 0 : -2;
#ifdef _WIN32
   wf = fl_widen(from);
   wt = fl_widen(to);
   if (wf && wt) ok = MoveFileExW(wf, wt, MOVEFILE_REPLACE_EXISTING) != 0;
   else ok = MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) != 0;
   free(wf);
   free(wt);
   return ok ? 0 : -1;
#else
#if defined(__unix__) || defined(__APPLE__)
   if (stat(to, &st) == 0) chmod(from, st.st_mode&07777);
#endif
   return rename(from, to);
#endif
}

/* Creates (create 1) or removes an empty (0) folder. Returns 0 on success. */
static int fl_dir_op(const char *path, int create) {
#ifdef _WIN32
   wchar_t *w = fl_widen(path);
   int ok;
   if (w) ok = create ? CreateDirectoryW(w, NULL) : RemoveDirectoryW(w);
   else ok = create ? CreateDirectoryA(path, NULL) : RemoveDirectoryA(path);
   free(w);
   return ok ? 0 : -1;
#elif defined(__unix__) || defined(__APPLE__)
   return create ? mkdir(path, 0777) : rmdir(path);
#else
   (void)path;
   (void)create;
   return -1;
#endif
}

static int fl_is_sep(char c) {
#ifdef _WIN32
   if (c == '\\') return 1;
#endif
   return c == '/';
}

/* Calls f(d cut after the folder name, its length, u) for each folder of the path d (n
   bytes) below the root ("/", "C:\", "\\server\share\"), outermost first (last_first:
   innermost first), until f returns nonzero; returns that, or 0. */
static int fl_each_dir(char *d, size_t n, int last_first, int (*f)(char *d, size_t at, void *u), void *u) {
   size_t start = 0, i, k;
   int r;
   if (n >= 2 && fl_is_sep(d[0]) && fl_is_sep(d[1]))
      for (k = 0; start < n && k < 4; start++) k += fl_is_sep(d[start]);
   for (k = 0; k < n; k++) {
      char c;
      i = last_first ? n-1-k : k;
      if (i < start || i == 0 || !fl_is_sep(d[i]) || fl_is_sep(d[i-1])) continue;
#ifdef _WIN32
      if (d[i-1] == ':') continue;  /* a drive such as "C:" */
#endif
      c = d[i];
      d[i] = 0;
      r = f(d, i, u);
      d[i] = c;
      if (r) return r;
   }
   return 0;
}

/* 1 if path is a folder (or a link to one). */
static int fl_is_dir(const char *path) {
#ifdef _WIN32
   wchar_t *w = fl_widen(path);
   DWORD a = w ? GetFileAttributesW(w) : GetFileAttributesA(path);
   free(w);
   return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
#elif defined(__unix__) || defined(__APPLE__)
   struct stat st;
   return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#else
   (void)path;
   return 1;
#endif
}

/* u: where the first folder created ends, and where the last one looked at ends. */
static int fl_make_one(char *d, size_t at, void *u) {
   size_t *st = (size_t*)u;
   st[1] = at;
   if (fl_file_exists(d)) return fl_is_dir(d) ? 0 : -2;
   if (fl_dir_op(d, 1) != 0) return -1;
   if (!st[0]) st[0] = at;
   return 0;
}

static int fl_remove_one(char *d, size_t at, void *u) {
   if (at >= *(size_t*)u) fl_dir_op(d, 0);
   return 0;
}

/* Removes the folders that fl_make_dirs(path) created (first: its result), as far as they
   are empty. */
static void fl_remove_dirs(const char *path, size_t first) {
   size_t n = strlen(path);
   char *d = (char*)malloc(n+1);
   if (!d || !first) {
      free(d);
      return;
   }
   memcpy(d, path, n+1);
   fl_each_dir(d, n, 1, fl_remove_one, &first);
   free(d);
}

/* Creates the missing folders of the folder that holds the file path. Returns where the
   first folder created ends in path (0 if none was needed), or -1 if a folder cannot be
   created and -2 if it is a file; then *bad is where that folder ends in path, and the
   folders created are removed again. */
static long fl_make_dirs(const char *path, size_t *bad) {
   size_t n = strlen(path), st[2] = {0, 0};
   char *d = (char*)malloc(n+1);
   int r;
   *bad = 0;
   if (!d) return -1;
   memcpy(d, path, n+1);
   r = fl_each_dir(d, n, 0, fl_make_one, st);
   free(d);
   if (!r) return (long)st[0];
   fl_remove_dirs(path, st[0]);
   *bad = st[1];
   return r;
}

static fl_u32 fl_get_be32(const unsigned char *p) { return (fl_u32)p[0]<<24|(fl_u32)p[1]<<16|(fl_u32)p[2]<<8|p[3]; }

static void fl_put_be32(unsigned char *p, fl_u32 v) {
   p[0] = (unsigned char)(v>>24);
   p[1] = (unsigned char)(v>>16);
   p[2] = (unsigned char)(v>>8);
   p[3] = (unsigned char)v;
}

static void fl_put_be64(unsigned char *p, fl_u64 v) {
   fl_put_be32(p, (fl_u32)(v>>32));
   fl_put_be32(p+4, (fl_u32)v);
}

/* 1 if s (n bytes) is valid UTF-8. */
static int fl_is_utf8(const unsigned char *s, size_t n) {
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

/* 1 if the first n bytes of a and b are the same but for the case of ASCII letters (b has
   no zero byte among them). */
static int fl_same_ci(const char *a, const char *b, size_t n) {
   size_t i;
   for (i = 0; i < n; i++) {
      int x = (unsigned char)a[i], y = (unsigned char)b[i];
      if (x >= 'a' && x <= 'z') x -= 32;
      if (y >= 'a' && y <= 'z') y -= 32;
      if (x != y) return 0;
   }
   return 1;
}

/* "image/png", "image/gif" or "image/jpeg" from the first bytes of a picture, else NULL. */
static const char *fl_picture_mime(const unsigned char *p, size_t n) {
   return n >= 8 && memcmp(p, "\x89PNG\r\n\x1a\n", 8) == 0 ? "image/png" :
          n >= 6 && (memcmp(p, "GIF87a", 6) == 0 || memcmp(p, "GIF89a", 6) == 0) ? "image/gif" :
          n >= 2 && memcmp(p, "\xFF\xD8", 2) == 0 ? "image/jpeg" : NULL;
}

/* Width, height, depth and colors of a PNG, JPEG or GIF picture, as flac reads them.
   Returns 0 if they cannot be read. */
static int fl_picture_size(const char *mime, const unsigned char *p, size_t n, fl_u32 *dim) {
   size_t i;
   if (strcmp(mime, "image/png") == 0) {
      int palette = 0;
      for (i = 8; n >= 8 && i+12 < n; ) {
         fl_u32 len = fl_get_be32(p+i);
         if (len > n-i-12) return 0;
         if (memcmp(p+i+4, "IHDR", 4) == 0 && len == 13) {
            static const int samples[7] = {1, 0, 3, 0, 2, 0, 4};
            dim[0] = fl_get_be32(p+i+8);
            dim[1] = fl_get_be32(p+i+12);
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

/* Number of bits needed to represent x (0 for x==0). */
static int fl_ilog(fl_u32 x) {
   int r = 0;
   while (x) { r++; x >>= 1; }
   return r;
}

/* Float to int with round-to-nearest-even (matches lrintf). */
static int fl_float2int(float x) { return (int)lrintf(x); }
