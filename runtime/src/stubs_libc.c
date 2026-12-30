#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "orbis_libc.h"
#include "orbis_kernel.h"
#include "wd2_runtime.h"
#include "wd2_split_file.h"

#include <ctype.h>
#include <errno.h>
#include <malloc.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

/*
 * Host-side libc shim.
 *
 * FILE handles returned by wd2_libc_fopen() are opaque Wd2CFile objects so that
 * read-only streams also go through wd2_split_file: a FAT32-split archive can
 * be read with fopen/fread/fseek just like with Fios2. Write modes use host
 * stdio directly.
 */

typedef struct Wd2CFile {
    uint32_t magic;
    int kind; /* 0 = Wd2SplitFile, 1 = host FILE* */
    Wd2SplitFile sf;
    FILE* fp;
    int eof;
    int err;
    int ungot;
} Wd2CFile;

#define WD2_CFILE_MAGIC 0x57443246u

static int g_errno = 0;
static int g_rand_seed = 1;
static char* g_strtok_state = NULL;

int* wd2_libc_error(void) {
    return &g_errno;
}

/* ------------------------------------------------------------------ */
/* memory                                                              */
/* ------------------------------------------------------------------ */

void* wd2_libc_malloc(size_t size) {
    return malloc(size ? size : 1);
}

void* wd2_libc_calloc(size_t count, size_t size) {
    if (count && size > (size_t)-1 / count) return NULL;
    return calloc(count ? count : 1, size ? size : 1);
}

void* wd2_libc_realloc(void* ptr, size_t size) {
    return realloc(ptr, size ? size : 1);
}

void wd2_libc_free(void* ptr) {
    free(ptr);
}

void* wd2_libc_memalign(size_t align, size_t size) {
    if (align < sizeof(void*)) align = sizeof(void*);
    size_t p = 1;
    while (p < align) p <<= 1;
    void* mem = NULL;
#if defined(_WIN32) && !defined(__CYGWIN__)
    mem = _aligned_malloc(size ? size : 1, p);
#elif defined(__SWITCH__)
    mem = memalign(p, size ? size : 1);
#else
    if (posix_memalign(&mem, p, size ? size : 1) != 0) return NULL;
#endif
    return mem;
}

/* ------------------------------------------------------------------ */
/* string / memory                                                     */
/* ------------------------------------------------------------------ */

void* wd2_libc_memcpy(void* dst, const void* src, size_t n) {
    return memcpy(dst, src, n);
}
void* wd2_libc_memmove(void* dst, const void* src, size_t n) {
    return memmove(dst, src, n);
}
void* wd2_libc_memset(void* dst, int c, size_t n) {
    return memset(dst, c, n);
}
int wd2_libc_memcmp(const void* a, const void* b, size_t n) {
    return memcmp(a, b, n);
}
void* wd2_libc_memchr(const void* s, int c, size_t n) {
    return memchr(s, c, n);
}
size_t wd2_libc_strlen(const char* s) {
    return s ? strlen(s) : 0;
}
char* wd2_libc_strcpy(char* dst, const char* src) {
    return strcpy(dst, src ? src : "");
}
char* wd2_libc_strncpy(char* dst, const char* src, size_t n) {
    return strncpy(dst, src ? src : "", n);
}
char* wd2_libc_strcat(char* dst, const char* src) {
    return strcat(dst, src ? src : "");
}
char* wd2_libc_strncat(char* dst, const char* src, size_t n) {
    return strncat(dst, src ? src : "", n);
}
int wd2_libc_strcmp(const char* a, const char* b) {
    if (!a) a = "";
    if (!b) b = "";
    return strcmp(a, b);
}
int wd2_libc_strncmp(const char* a, const char* b, size_t n) {
    if (!a) a = "";
    if (!b) b = "";
    return strncmp(a, b, n);
}
int wd2_libc_strcasecmp(const char* a, const char* b) {
    if (!a) a = "";
    if (!b) b = "";
    return strcasecmp(a, b);
}
int wd2_libc_strncasecmp(const char* a, const char* b, size_t n) {
    if (!a) a = "";
    if (!b) b = "";
    return strncasecmp(a, b, n);
}
char* wd2_libc_strchr(const char* s, int c) {
    return s ? strchr(s, c) : NULL;
}
char* wd2_libc_strrchr(const char* s, int c) {
    return s ? strrchr(s, c) : NULL;
}
char* wd2_libc_strstr(const char* hay, const char* needle) {
    if (!hay || !needle) return NULL;
    return strstr(hay, needle);
}
size_t wd2_libc_strcspn(const char* s, const char* reject) {
    if (!s || !reject) return 0;
    return strcspn(s, reject);
}
char* wd2_libc_strpbrk(const char* s, const char* accept) {
    if (!s || !accept) return NULL;
    return strpbrk(s, accept);
}
char* wd2_libc_strdup(const char* s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char* p = (char*)wd2_libc_malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}
char* wd2_libc_strtok(char* s, const char* delim) {
    if (s) g_strtok_state = s;
    if (!g_strtok_state || !delim) return NULL;
    char* p = g_strtok_state;
    p += strspn(p, delim);
    if (*p == '\0') {
        g_strtok_state = NULL;
        return NULL;
    }
    char* end = p + strcspn(p, delim);
    if (*end) {
        *end = '\0';
        g_strtok_state = end + 1;
    } else {
        g_strtok_state = NULL;
    }
    return p;
}
char* wd2_libc_strerror(int errnum) {
    return strerror(errnum);
}

/* wchar_t has 2 bytes on Orbis and 4 on Switch, so the C library's wide functions cannot be used. */
static const Wd2WChar empty_w[1] = {0};

size_t wd2_libc_wcslen(const Wd2WChar* s) {
    size_t n = 0;
    if (s) while (s[n]) n++;
    return n;
}
int wd2_libc_wcscmp(const Wd2WChar* a, const Wd2WChar* b) {
    if (!a) a = empty_w;
    if (!b) b = empty_w;
    while (*a && *a == *b) a++, b++;
    return (int)*a - (int)*b;
}
Wd2WChar* wd2_libc_wcscpy(Wd2WChar* dst, const Wd2WChar* src) {
    if (!src) src = empty_w;
    return memcpy(dst, src, (wd2_libc_wcslen(src) + 1) * sizeof *src);
}
Wd2WChar* wd2_libc_wcsncpy(Wd2WChar* dst, const Wd2WChar* src, size_t n) {
    size_t i = 0;
    if (src) for (; i < n && src[i]; i++) dst[i] = src[i];
    for (; i < n; i++) dst[i] = 0;
    return dst;
}
Wd2WChar* wd2_libc_wmemcpy(Wd2WChar* dst, const Wd2WChar* src, size_t n) {
    return memcpy(dst, src, n * sizeof *src);
}
Wd2WChar* wd2_libc_wmemmove(Wd2WChar* dst, const Wd2WChar* src, size_t n) {
    return memmove(dst, src, n * sizeof *src);
}
Wd2WChar* wd2_libc_wmemset(Wd2WChar* dst, Wd2WChar c, size_t n) {
    for (size_t i = 0; i < n; i++) dst[i] = c;
    return dst;
}
Wd2WChar* wd2_libc_wcschr(const Wd2WChar* s, Wd2WChar c) {
    if (!s) return NULL;
    for (; *s != c; s++) if (!*s) return NULL;
    return (Wd2WChar*)s;
}
Wd2WChar* wd2_libc_wcsstr(const Wd2WChar* hay, const Wd2WChar* needle) {
    if (!hay || !needle) return NULL;
    const size_t n = wd2_libc_wcslen(needle);
    for (;; hay++) {
        size_t i = 0;
        while (i < n && hay[i] == needle[i]) i++;
        if (i == n) return (Wd2WChar*)hay;
        if (!*hay) return NULL;
    }
}

/* ------------------------------------------------------------------ */
/* stdlib                                                              */
/* ------------------------------------------------------------------ */

int wd2_libc_abs(int x) { return x < 0 ? -x : x; }
void wd2_libc_srand(unsigned int seed) { g_rand_seed = (int)(seed ? seed : 1); }
int wd2_libc_rand(void) {
    g_rand_seed = g_rand_seed * 1103515245 + 12345;
    return (g_rand_seed >> 16) & 0x7fff;
}
long wd2_libc_strtol(const char* s, char** end, int base) {
    return strtol(s, end, base);
}
double wd2_libc_strtod(const char* s, char** end) {
    return strtod(s, end);
}
unsigned long long wd2_libc_strtoull(const char* s, char** end, int base) {
    return strtoull(s, end, base);
}

/* Stable bottom-up merge sort. The comparator is guest code, so the call goes
 * through a hook supplied by the CPU backend. */
static Wd2GuestCall2 g_guest_call2;
void wd2_libc_set_guest_call2(Wd2GuestCall2 fn) { g_guest_call2 = fn; }

int wd2_libc_qsort(void* base, size_t n, size_t size, uint64_t cmp) {
    if (n < 2 || !size) return 0;
    if (!base || !cmp || !g_guest_call2 || n > (size_t)-1 / size) return -1;
    char* src = (char*)base;
    char* tmp = (char*)malloc(n * size);
    if (!tmp) return -1;
    char* dst = tmp;
    for (size_t w = 1; w < n; w *= 2) {
        for (size_t lo = 0; lo < n; lo += 2 * w) {
            size_t mid = lo + w < n ? lo + w : n;
            size_t hi = lo + 2 * w < n ? lo + 2 * w : n;
            size_t a = lo, b = mid, o = lo;
            while (a < mid && b < hi) {
                int c = (int)g_guest_call2(cmp, (uint64_t)(uintptr_t)(src + a * size),
                                           (uint64_t)(uintptr_t)(src + b * size));
                memcpy(dst + o++ * size, src + (c <= 0 ? a++ : b++) * size, size);
            }
            memcpy(dst + o * size, src + a * size, (mid - a) * size);
            o += mid - a;
            memcpy(dst + o * size, src + b * size, (hi - b) * size);
        }
        char* s = src; src = dst; dst = s;
    }
    if (src != (char*)base) memcpy(base, src, n * size);
    free(tmp);
    return 0;
}

/* ------------------------------------------------------------------ */
/* character classification tables                                     */
/* ------------------------------------------------------------------ */

static uint16_t g_tolower_table[256];
static int g_tolower_ready = 0;

uint16_t* wd2_libc_tolower_table(void) {
    if (!g_tolower_ready) {
        for (int i = 0; i < 256; i++) {
            if (i >= 'A' && i <= 'Z') g_tolower_table[i] = (uint16_t)(i + ('a' - 'A'));
            else g_tolower_table[i] = (uint16_t)i;
        }
        g_tolower_ready = 1;
    }
    return g_tolower_table;
}

static uint16_t g_toupper_table[256];
static int g_toupper_ready = 0;

uint16_t* wd2_libc_toupper_table(void) {
    if (!g_toupper_ready) {
        for (int i = 0; i < 256; i++) {
            if (i >= 'a' && i <= 'z') g_toupper_table[i] = (uint16_t)(i - ('a' - 'A'));
            else g_toupper_table[i] = (uint16_t)i;
        }
        /* 0xff is used as a signed -1 sentinel by the locale compare loops. */
        g_toupper_table[0xff] = 0xffffu;
        g_toupper_ready = 1;
    }
    return g_toupper_table;
}

static uint16_t g_ctype_table[256];
static int g_ctype_ready = 0;

const uint16_t* wd2_libc_ctype_table(void) {
    if (!g_ctype_ready) {
        for (int i = 0; i < 256; i++) {
            unsigned v = 0;
            int upper = (i >= 'A' && i <= 'Z');
            int lower = (i >= 'a' && i <= 'z');
            int digit = (i >= '0' && i <= '9');
            int space = (i == ' ' || i == '\t' || i == '\n' || i == '\r' ||
                         i == '\v' || i == '\f');
            int hex = digit || (i >= 'A' && i <= 'F') || (i >= 'a' && i <= 'f');
            if (hex) v |= 0x001;
            if (upper) v |= 0x002 | 0x200;
            if (lower) v |= 0x010 | 0x200;
            if (digit) v |= 0x020;
            if (space) v |= 0x144;
            if (i < 0x20 || i == 0x7f || i >= 0x80) v |= 0x080;
            if (i >= 0x21 && i <= 0x7e && !upper && !lower && !digit) v |= 0x008;
            g_ctype_table[i] = (uint16_t)v;
        }
        g_ctype_ready = 1;
    }
    return g_ctype_table;
}

/* ------------------------------------------------------------------ */
/* libm wrappers                                                       */
/* ------------------------------------------------------------------ */

float wd2_libc_acosf(float x) { return acosf(x); }
float wd2_libc_asinf(float x) { return asinf(x); }
float wd2_libc_atanf(float x) { return atanf(x); }
float wd2_libc_atan2f(float y, float x) { return atan2f(y, x); }
float wd2_libc_expf(float x) { return expf(x); }
float wd2_libc_exp2f(float x) { return exp2f(x); }
float wd2_libc_fmodf(float x, float y) { return fmodf(x, y); }
float wd2_libc_powf(float x, float y) { return powf(x, y); }
float wd2_libc_sinf(float x) { return sinf(x); }
float wd2_libc_cosf(float x) { return cosf(x); }
float wd2_libc_tanf(float x) { return tanf(x); }
float wd2_libc_tanhf(float x) { return tanhf(x); }
float wd2_libc_ldexpf(float x, int exp) { return ldexpf(x, exp); }
float wd2_libc_modff(float x, float* iptr) { return modff(x, iptr); }
float wd2_libc_frexpf(float x, int* exp) { return frexpf(x, exp); }
double wd2_libc_acos(double x) { return acos(x); }
double wd2_libc_asin(double x) { return asin(x); }
double wd2_libc_atan(double x) { return atan(x); }
double wd2_libc_atan2(double y, double x) { return atan2(y, x); }
double wd2_libc_exp(double x) { return exp(x); }
double wd2_libc_exp2(double x) { return exp2(x); }
double wd2_libc_log(double x) { return log(x); }
double wd2_libc_log10(double x) { return log10(x); }
double wd2_libc_log2(double x) { return log2(x); }
double wd2_libc_sin(double x) { return sin(x); }
double wd2_libc_cos(double x) { return cos(x); }
double wd2_libc_sinh(double x) { return sinh(x); }
double wd2_libc_cosh(double x) { return cosh(x); }
double wd2_libc_pow(double x, double y) { return pow(x, y); }
double wd2_libc_tan(double x) { return tan(x); }
double wd2_libc_fmod(double x, double y) { return fmod(x, y); }
double wd2_libc_fmin(double x, double y) { return fmin(x, y); }
double wd2_libc_frexp(double x, int* exp) { return frexp(x, exp); }
double wd2_libc_modf(double x, double* iptr) { return modf(x, iptr); }
long long wd2_libc_wcstoll(const Wd2WChar* s, Wd2WChar** end, int base) {
    /* Numbers are ASCII: convert that prefix and count the characters used. */
    char t[128], *e;
    size_t n = 0;
    while (n < sizeof t - 1 && s[n] && s[n] < 0x80) t[n] = (char)s[n], n++;
    t[n] = '\0';
    const long long v = strtoll(t, &e, base);
    if (end) *end = (Wd2WChar*)s + (e - t);
    return v;
}
long wd2_libc_wcstol(const Wd2WChar* s, Wd2WChar** end, int base) {
    return (long)wd2_libc_wcstoll(s, end, base);
}
/* UTF-8, as in the locale the game runs with. A character that does not fit is not written in part. */
size_t wd2_libc_mbstowcs(Wd2WChar* dst, const char* src, size_t n) {
    size_t out = 0;
    for (const unsigned char* p = (const unsigned char*)src; !dst || out < n;) {
        uint32_t c = *p++;
        int more = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
        if (more < 0) return (size_t)-1;
        if (more) c &= 0x3Fu >> more;
        for (; more; more--, p++) {
            if ((*p & 0xC0) != 0x80) return (size_t)-1;
            c = c << 6 | (*p & 0x3F);
        }
        if (c >= 0x10000) {
            if (dst && out + 2 > n) break;
            if (dst) dst[out] = (Wd2WChar)(0xD7C0 + (c >> 10)), dst[out + 1] = (Wd2WChar)(0xDC00 | (c & 0x3FF));
            out += 2;
            continue;
        }
        if (dst) dst[out] = (Wd2WChar)c;
        if (!c) break;
        out++;
    }
    return out;
}
size_t wd2_libc_wcstombs(char* dst, const Wd2WChar* src, size_t n) {
    size_t out = 0;
    for (;;) {
        uint32_t c = *src++;
        if (c >= 0xD800 && c < 0xDC00 && *src >= 0xDC00 && *src < 0xE000) c = ((c - 0xD7C0) << 10) + (*src++ - 0xDC00);
        else if (c >= 0xD800 && c < 0xE000) return (size_t)-1;
        const size_t len = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (dst && out + len > n) return out;
        if (dst) {
            static const unsigned char lead[5] = {0, 0, 0xC0, 0xE0, 0xF0};
            for (size_t i = len; i-- > 1; c >>= 6) dst[out + i] = (char)(0x80 | (c & 0x3F));
            dst[out] = (char)(lead[len] | c);
        }
        if (len == 1 && !c) return out;
        out += len;
    }
}
size_t wd2_libc_wcsrtombs(char* dst, const Wd2WChar** src, size_t n, void* ps) {
    (void)ps;
    if (!src || !*src) return 0;
    size_t used = 0;
    while (**src && used < n) {
        Wd2WChar wc = **src;
        if (wc > 0x7f) break;
        if (dst) dst[used] = (char)wc;
        used++;
        (*src)++;
    }
    if (dst && used < n) dst[used] = '\0';
    return used;
}

/* ------------------------------------------------------------------ */
/* stdio                                                               */
/* ------------------------------------------------------------------ */

static bool libc_resolve(const char* path, char* out, size_t out_sz) {
    if (!path || !path[0]) return false;
    return wd2_vfs_resolve(path, out, out_sz) != NULL;
}

static Wd2CFile* as_cfile(void* f) {
    Wd2CFile* cf = (Wd2CFile*)f;
    if (!cf) return NULL;
    /* Only dereference if it looks like our own heap object. */
    if (cf->magic != WD2_CFILE_MAGIC) return NULL;
    return cf;
}

static int cfile_getc(Wd2CFile* cf) {
    if (cf->ungot >= 0) {
        int c = cf->ungot;
        cf->ungot = -1;
        return c;
    }
    unsigned char ch = 0;
    if (cf->kind == 0) {
        int64_t r = wd2_split_read(&cf->sf, &ch, 1);
        if (r <= 0) {
            if (r < 0) cf->err = 1;
            cf->eof = 1;
            return -1;
        }
        return ch;
    }
    int c = fgetc(cf->fp);
    if (c == EOF) {
        if (ferror(cf->fp)) cf->err = 1;
        cf->eof = 1;
        return -1;
    }
    return c;
}

void* wd2_libc_fopen(const char* path, const char* mode) {
    char resolved[WD2_SPLIT_PATH_MAX];
    if (!path || !mode) return NULL;
    int read_only = strpbrk(mode, "+wa") == NULL;
    if (!(read_only ? libc_resolve(path, resolved, sizeof(resolved))
                    : wd2_vfs_resolve_write(path, resolved, sizeof(resolved)) != NULL)) return NULL;
    Wd2CFile* cf = (Wd2CFile*)calloc(1, sizeof(*cf));
    if (!cf) return NULL;
    cf->magic = WD2_CFILE_MAGIC;
    cf->ungot = -1;
    if (read_only) {
        if (!wd2_split_open(&cf->sf, resolved)) {
            fprintf(stderr, "[libc] fopen not-found path=%s resolved=%s mode=%s\n", path, resolved, mode);
            free(cf);
            g_errno = ENOENT;
            return NULL;
        }
        cf->kind = 0;
        fprintf(stderr, "[libc] fopen path=%s mode=%s -> %p size=%lld\n", path, mode, (void*)cf,
                (long long)wd2_split_size(&cf->sf));
        return cf;
    }
    cf->fp = fopen(resolved, mode);
    if (!cf->fp) {
        fprintf(stderr, "[libc] fopen(w) not-found path=%s resolved=%s mode=%s\n", path, resolved, mode);
        free(cf);
        return NULL;
    }
    cf->kind = 1;
    fprintf(stderr, "[libc] fopen(w) path=%s mode=%s -> %p\n", path, mode, (void*)cf);
    return cf;
}

int wd2_libc_fclose(void* f) {
    Wd2CFile* cf = as_cfile(f);
    if (!cf) return -1;
    int r = 0;
    if (cf->kind == 0) wd2_split_close(&cf->sf);
    else if (cf->fp) r = fclose(cf->fp);
    cf->magic = 0;
    free(cf);
    return r;
}

size_t wd2_libc_fread(void* buf, size_t size, size_t count, void* f) {
    Wd2CFile* cf = as_cfile(f);
    if (!cf || !buf || size == 0 || count == 0) return 0;
    if (size > (size_t)-1 / count) return 0;
    size_t total = size * count;
    unsigned char* out = (unsigned char*)buf;
    size_t got = 0;
    if (cf->kind == 0) {
        while (got < total) {
            int64_t r = wd2_split_read(&cf->sf, out + got, total - got);
            if (r < 0) { cf->err = 1; break; }
            if (r == 0) { cf->eof = 1; break; }
            got += (size_t)r;
        }
    } else {
        if (cf->ungot >= 0 && got < total) {
            out[got++] = (unsigned char)cf->ungot;
            cf->ungot = -1;
        }
        if (got < total) {
            size_t r = fread(out + got, 1, total - got, cf->fp);
            got += r;
            if (r == 0) cf->eof = 1;
            if (ferror(cf->fp)) cf->err = 1;
        }
    }
    return got / size;
}

size_t wd2_libc_fwrite(const void* buf, size_t size, size_t count, void* f) {
    Wd2CFile* cf = as_cfile(f);
    if (!cf || !buf || size == 0 || count == 0) return 0;
    if (cf->kind == 0) return 0; /* split streams are read-only */
    return fwrite(buf, size, count, cf->fp);
}

int wd2_libc_fseek(void* f, long offset, int whence) {
    Wd2CFile* cf = as_cfile(f);
    if (!cf) return -1;
    cf->eof = 0;
    cf->ungot = -1;
    if (cf->kind == 0) {
        int64_t r = wd2_split_seek(&cf->sf, (int64_t)offset, whence);
        return r < 0 ? -1 : 0;
    }
    return fseek(cf->fp, offset, whence);
}

long wd2_libc_ftell(void* f) {
    Wd2CFile* cf = as_cfile(f);
    if (!cf) return -1;
    if (cf->kind == 0) return (long)wd2_split_tell(&cf->sf);
    return ftell(cf->fp);
}

int wd2_libc_fflush(void* f) {
    Wd2CFile* cf = as_cfile(f);
    if (!cf) return -1;
    if (cf->kind == 0) return 0;
    return fflush(cf->fp);
}

char* wd2_libc_fgets(char* buf, int n, void* f) {
    Wd2CFile* cf = as_cfile(f);
    if (!cf || !buf || n <= 0) return NULL;
    int i = 0;
    while (i < n - 1) {
        int c = cfile_getc(cf);
        if (c < 0) break;
        buf[i++] = (char)c;
        if (c == '\n') break;
    }
    if (i == 0) return NULL;
    buf[i] = '\0';
    return buf;
}

int wd2_libc_fputs(const char* s, void* f) {
    Wd2CFile* cf = as_cfile(f);
    if (!s) return -1;
    if (!cf) {
        fputs(s, stdout);
        return 0;
    }
    if (cf->kind == 0) return -1;
    return fputs(s, cf->fp);
}

int wd2_libc_fputc(int c, void* f) {
    Wd2CFile* cf = as_cfile(f);
    if (!cf || cf->kind == 0) return -1;
    return fputc(c, cf->fp);
}

int wd2_libc_getc(void* f) {
    Wd2CFile* cf = as_cfile(f);
    if (!cf) return -1;
    return cfile_getc(cf);
}

int wd2_libc_ungetc(int c, void* f) {
    Wd2CFile* cf = as_cfile(f);
    if (!cf || c < 0) return -1;
    cf->ungot = c & 0xff;
    cf->eof = 0;
    return c;
}

int wd2_libc_feof(void* f) {
    Wd2CFile* cf = as_cfile(f);
    if (!cf) return 0;
    return cf->eof;
}

int wd2_libc_ferror(void* f) {
    Wd2CFile* cf = as_cfile(f);
    if (!cf) return 0;
    return cf->err;
}

void wd2_libc_clearerr(void* f) {
    Wd2CFile* cf = as_cfile(f);
    if (!cf) return;
    cf->eof = 0;
    cf->err = 0;
}

int wd2_libc_fileno(void* f) {
    Wd2CFile* cf = as_cfile(f);
    if (!cf) return -1;
    if (cf->kind == 1 && cf->fp) return fileno(cf->fp);
    return -1;
}

void* wd2_libc_fdopen(int fd, const char* mode) {
    (void)fd; (void)mode;
    return NULL;
}

int wd2_libc_setvbuf(void* f, char* buf, int mode, size_t size) {
    (void)f; (void)buf; (void)mode; (void)size;
    return 0;
}

void wd2_libc_perror(const char* s) {
    if (s) fprintf(stderr, "%s: %s\n", s, strerror(errno));
    else fprintf(stderr, "%s\n", strerror(errno));
}

/* ------------------------------------------------------------------ */
/* printf-family over guest va_lists                                   */
/* ------------------------------------------------------------------ */

int wd2_libc_vfprintf_guest(void* f, const char* fmt, Wd2SysvVaList* va) {
    Wd2CFile* cf = as_cfile(f);
    FILE* out = cf && cf->kind == 1 && cf->fp ? cf->fp : stdout;
    Wd2SysvVaList again = *va;
    char local[1024];
    int n = wd2_format_va(local, sizeof(local), fmt, va);
    if (n < 0) return n;
    if ((size_t)n < sizeof(local)) {
        fwrite(local, 1, (size_t)n, out);
        return n;
    }
    char* big = (char*)malloc((size_t)n + 1);
    if (!big) return -1;
    wd2_format_va(big, (size_t)n + 1, fmt, &again);
    fwrite(big, 1, (size_t)n, out);
    free(big);
    return n;
}

int wd2_libc_puts(const char* s) {
    if (!s) return -1;
    if (fputs(s, stdout) == EOF) return -1;
    if (fputc('\n', stdout) == EOF) return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* time                                                                */
/* ------------------------------------------------------------------ */

int64_t wd2_libc_time(int64_t* out) {
    time_t t = time(NULL);
    if (out) *out = (int64_t)t;
    return (int64_t)t;
}
int64_t wd2_libc_clock(void) {
    return (int64_t)clock();
}
void* wd2_libc_localtime(const int64_t* t) {
    time_t v = t ? (time_t)*t : time(NULL);
    return localtime(&v);
}
void* wd2_libc_gmtime(const int64_t* t) {
    time_t v = t ? (time_t)*t : time(NULL);
    return gmtime(&v);
}
void* wd2_libc_time_s(const int64_t* t, void* out, int local) {
    struct tm tm;
    if (!t || !out) return NULL;
    const time_t v = (time_t)*t;
    if (!(local ? localtime_r(&v, &tm) : gmtime_r(&v, &tm))) return NULL;
    const int32_t g[9] = { tm.tm_sec, tm.tm_min, tm.tm_hour, tm.tm_mday, tm.tm_mon, tm.tm_year, tm.tm_wday, tm.tm_yday, tm.tm_isdst };
    memcpy(out, g, sizeof g);
    return out;
}
int64_t wd2_libc_mktime(void* tm) {
    return (int64_t)mktime((struct tm*)tm);
}
int64_t wd2_libc_strftime(char* out, size_t max, const char* fmt, const void* tm) {
    return (int64_t)strftime(out, max, fmt, (const struct tm*)tm);
}
int64_t wd2_libc_difftime_i(int64_t a, int64_t b) {
    return a - b;
}

/* ------------------------------------------------------------------ */
/* process / C++ runtime                                               */
/* ------------------------------------------------------------------ */

void wd2_libc_exit(int code) {
    wd2_runtime_request_exit(code, 0);
}

void wd2_libc_abort(void) {
    wd2_runtime_request_exit(134, 1);
}

int wd2_libc_assert_fail(const char* expr, const char* file, int line) {
    fprintf(stderr, "Assertion failed: %s (%s:%d)\n", expr ? expr : "?", file ? file : "?", line);
    fflush(stderr);
    wd2_runtime_request_exit(134, 1);
    return 0;
}

void wd2_libc_stack_chk_fail(void) {
    fprintf(stderr, "*** stack smashing detected ***\n");
    fflush(stderr);
    wd2_runtime_request_exit(134, 1);
}

int wd2_libc_atexit(void* fn) {
    (void)fn;
    return 0;
}

int wd2_libc_cxa_atexit(void* fn, void* arg, void* dso) {
    (void)fn; (void)arg; (void)dso;
    return 0;
}

int wd2_libc_cxa_guard_acquire(uint64_t* guard) {
    if (!guard) return 1;
    /* Itanium ABI: byte 0 = initialized. Byte 1 is our in-progress lock so two
     * guest threads never run the same static initializer. */
    uint8_t* g = (uint8_t*)guard;
    for (;;) {
        if (__atomic_load_n(&g[0], __ATOMIC_ACQUIRE)) return 0;
        uint8_t idle = 0;
        if (__atomic_compare_exchange_n(&g[1], &idle, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            if (!__atomic_load_n(&g[0], __ATOMIC_ACQUIRE)) return 1;
            __atomic_store_n(&g[1], 0, __ATOMIC_RELEASE);
            return 0;
        }
        usleep(50);
    }
}

void wd2_libc_cxa_guard_release(uint64_t* guard) {
    if (!guard) return;
    __atomic_store_n((uint8_t*)guard, 1, __ATOMIC_RELEASE);
    __atomic_store_n((uint8_t*)guard + 1, 0, __ATOMIC_RELEASE);
}

void wd2_libc_cxa_guard_abort(uint64_t* guard) {
    if (guard) __atomic_store_n((uint8_t*)guard + 1, 0, __ATOMIC_RELEASE);
}

void wd2_libc_cxa_pure_virtual(void) {
    fprintf(stderr, "pure virtual function called\n");
    wd2_runtime_request_exit(134, 1);
}
