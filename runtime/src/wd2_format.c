#include "wd2_format.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VA_GP_END 48u
#define VA_FP_END 176u

void wd2_va_from_call(Wd2VaFrame* f, const uint64_t* args, const uint64_t* xmm,
                      const uint64_t* stack, unsigned fixed) {
    memset(f, 0, sizeof(*f));
    memcpy(f->save, args, 6 * sizeof(uint64_t));
    if (xmm) memcpy(f->save + 6, xmm, 16 * sizeof(uint64_t));
    f->va.gp_offset = (fixed < 6 ? fixed : 6) * 8;
    f->va.fp_offset = VA_GP_END;
    f->va.reg_save_area = f->save;
    f->va.overflow_arg_area = stack ? stack : args + 6;
}

static const void* va_overflow(Wd2SysvVaList* va, size_t size) {
    const char* p = (const char*)va->overflow_arg_area;
    va->overflow_arg_area = p + size;
    return p;
}

uint64_t wd2_va_gp(Wd2SysvVaList* va) {
    uint64_t v;
    if (va->gp_offset < VA_GP_END) {
        memcpy(&v, (const char*)va->reg_save_area + va->gp_offset, 8);
        va->gp_offset += 8;
    } else {
        memcpy(&v, va_overflow(va, 8), 8);
    }
    return v;
}

double wd2_va_fp(Wd2SysvVaList* va) {
    double v;
    if (va->fp_offset < VA_FP_END) {
        memcpy(&v, (const char*)va->reg_save_area + va->fp_offset, 8);
        va->fp_offset += 16;
    } else {
        memcpy(&v, va_overflow(va, 8), 8);
    }
    return v;
}

/* x87 80-bit long double, always passed in memory with 16-byte alignment. */
static double va_long_double(Wd2SysvVaList* va) {
    uintptr_t p = ((uintptr_t)va->overflow_arg_area + 15) & ~(uintptr_t)15;
    va->overflow_arg_area = (const void*)(p + 16);
    uint64_t mant;
    uint16_t se;
    memcpy(&mant, (const void*)p, 8);
    memcpy(&se, (const void*)(p + 8), 2);
    int e = se & 0x7fff;
    double v;
    if (e == 0x7fff) v = (mant << 1) ? NAN : INFINITY;
    else v = ldexp((double)mant, e - 16383 - 63);
    return (se & 0x8000) ? -v : v;
}

typedef struct Out {
    char* buf;
    size_t cap;
    size_t len;
} Out;

static void put(Out* o, const char* s, size_t n) {
    if (o->cap && o->len < o->cap - 1) {
        size_t room = o->cap - 1 - o->len;
        memcpy(o->buf + o->len, s, n < room ? n : room);
    }
    o->len += n;
}
static void pad(Out* o, char c, long n) {
    while (n-- > 0) put(o, &c, 1);
}

static size_t utf8_put(char out[4], uint32_t c) {
    if (c < 0x80) { out[0] = (char)c; return 1; }
    if (c < 0x800) {
        out[0] = (char)(0xC0 | (c >> 6));
        out[1] = (char)(0x80 | (c & 63));
        return 2;
    }
    if (c < 0x10000) {
        out[0] = (char)(0xE0 | (c >> 12));
        out[1] = (char)(0x80 | ((c >> 6) & 63));
        out[2] = (char)(0x80 | (c & 63));
        return 3;
    }
    out[0] = (char)(0xF0 | (c >> 18));
    out[1] = (char)(0x80 | ((c >> 12) & 63));
    out[2] = (char)(0x80 | ((c >> 6) & 63));
    out[3] = (char)(0x80 | (c & 63));
    return 4;
}

static uint32_t utf16_get(const uint16_t** p) {
    uint32_t c = *(*p)++;
    if (c >= 0xD800 && c < 0xDC00 && **p >= 0xDC00 && **p < 0xE000)
        c = 0x10000 + ((c - 0xD800) << 10) + (*(*p)++ - 0xDC00u);
    return c;
}

/* max: byte limit (printf precision for %ls), or (size_t)-1. */
static char* utf16_to_utf8(const uint16_t* s, size_t max) {
    size_t n = 0;
    while (n < max && s[n]) n++;
    char* out = (char*)malloc(n * 3 + 1);
    if (!out) return NULL;
    size_t len = 0;
    while (len < max && *s) {
        char tmp[4];
        size_t k = utf8_put(tmp, utf16_get(&s));
        if (k > max - len) break;
        memcpy(out + len, tmp, k);
        len += k;
    }
    out[len] = 0;
    return out;
}

enum { LEN_NONE, LEN_HH, LEN_H, LEN_L, LEN_LL, LEN_LD };

int wd2_format_va(char* buf, size_t cap, const char* fmt, Wd2SysvVaList* va) {
    Out o = { buf, buf ? cap : 0, 0 };
    if (!fmt) fmt = "";
    for (;;) {
        const char* pct = strchr(fmt, '%');
        put(&o, fmt, pct ? (size_t)(pct - fmt) : strlen(fmt));
        if (!pct) break;
        const char* p = pct + 1;
        char flags[6];
        int nf = 0, left = 0;
        while (*p && strchr("-+ #0'", *p)) {
            if (*p == '-') left = 1;
            if (*p != '\'' && !memchr(flags, *p, (size_t)nf)) flags[nf++] = *p;
            p++;
        }
        flags[nf] = 0;
        int width = 0, prec = -1, len = LEN_NONE;
        if (*p == '*') {
            width = (int)wd2_va_gp(va);
            p++;
            if (width < 0) {
                width = -width;
                if (!left) { flags[nf++] = '-'; flags[nf] = 0; left = 1; }
            }
        } else {
            while (*p >= '0' && *p <= '9') width = width * 10 + (*p++ - '0');
        }
        if (*p == '.') {
            p++;
            prec = 0;
            if (*p == '*') { prec = (int)wd2_va_gp(va); p++; }
            else while (*p >= '0' && *p <= '9') prec = prec * 10 + (*p++ - '0');
        }
        switch (*p) {
            case 'h': p++; len = LEN_H; if (*p == 'h') { p++; len = LEN_HH; } break;
            case 'l': p++; len = LEN_L; if (*p == 'l') { p++; len = LEN_LL; } break;
            case 'q': case 'j': case 'z': case 't': p++; len = LEN_LL; break;
            case 'L': p++; len = LEN_LD; break;
            /* MSVC-style I64, present in some cross-platform engine strings. */
            case 'I': if (p[1] == '6' && p[2] == '4') { p += 3; len = LEN_LL; } break;
            default: break;
        }
        char conv = *p;
        if (!conv) break;
        fmt = p + 1;

        char spec[32], tmp[512];
        switch (conv) {
            case '%': put(&o, "%", 1); break;
            case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'p': {
                uint64_t v = wd2_va_gp(va);
                int sgn = conv == 'd' || conv == 'i';
                if (conv == 'p') { conv = 'x'; if (!strchr(flags, '#')) { flags[nf < 5 ? nf++ : 4] = '#'; flags[nf] = 0; } }
                else if (len == LEN_NONE) v = sgn ? (uint64_t)(int64_t)(int32_t)v : (uint32_t)v;
                else if (len == LEN_H) v = sgn ? (uint64_t)(int64_t)(int16_t)v : (uint16_t)v;
                else if (len == LEN_HH) v = sgn ? (uint64_t)(int64_t)(int8_t)v : (uint8_t)v;
                char* out = tmp;
                size_t need = (size_t)(width > prec ? width : prec);
                need = (need > (size_t)1 << 20 ? (size_t)1 << 20 : need) + 32;
                if (need > sizeof(tmp) && !(out = (char*)malloc(need))) return -1;
                snprintf(spec, sizeof(spec), "%%%s*.*ll%c", flags, conv);
                int n = snprintf(out, need > sizeof(tmp) ? need : sizeof(tmp), spec, width, prec,
                                 (unsigned long long)v);
                if (n > 0) put(&o, out, (size_t)n);
                if (out != tmp) free(out);
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
                double v = len == LEN_LD ? va_long_double(va) : wd2_va_fp(va);
                snprintf(spec, sizeof(spec), "%%%s*.*%c", flags, conv);
                int n = snprintf(tmp, sizeof(tmp), spec, width, prec, v);
                if (n >= (int)sizeof(tmp)) {
                    char* big = (char*)malloc((size_t)n + 1);
                    if (!big) return -1;
                    snprintf(big, (size_t)n + 1, spec, width, prec, v);
                    put(&o, big, (size_t)n);
                    free(big);
                } else if (n > 0) {
                    put(&o, tmp, (size_t)n);
                }
                break;
            }
            case 'c': case 'C': {
                uint64_t v = wd2_va_gp(va);
                size_t n = 1;
                tmp[0] = (char)v;
                if (conv == 'C' || len == LEN_L) n = utf8_put(tmp, (uint16_t)v);
                if (!left) pad(&o, ' ', (long)width - (long)n);
                put(&o, tmp, n);
                if (left) pad(&o, ' ', (long)width - (long)n);
                break;
            }
            case 's': case 'S': {
                const char* s = (const char*)(uintptr_t)wd2_va_gp(va);
                char* owned = NULL;
                size_t max = prec >= 0 ? (size_t)prec : (size_t)-1, n = 0;
                if (!s) s = "(null)";
                else if (conv == 'S' || len == LEN_L) {
                    owned = utf16_to_utf8((const uint16_t*)(const void*)s, max);
                    if (!owned) return -1;
                    s = owned;
                }
                while (n < max && s[n]) n++;
                if (!left) pad(&o, ' ', (long)width - (long)n);
                put(&o, s, n);
                if (left) pad(&o, ' ', (long)width - (long)n);
                free(owned);
                break;
            }
            case 'n': {
                void* dst = (void*)(uintptr_t)wd2_va_gp(va);
                if (dst) {
                    int64_t v = (int64_t)o.len;
                    memcpy(dst, &v, len == LEN_L || len == LEN_LL ? 8 : len == LEN_H ? 2 : len == LEN_HH ? 1 : 4);
                }
                break;
            }
            default:
                put(&o, pct, (size_t)(fmt - pct));
                break;
        }
    }
    if (o.cap) o.buf[o.len < o.cap ? o.len : o.cap - 1] = 0;
    return (int)o.len;
}

int wd2_format_va_w(uint16_t* buf, size_t cap, const uint16_t* fmt, Wd2SysvVaList* va) {
    static const uint16_t empty[1] = {0};
    char* f = utf16_to_utf8(fmt ? fmt : empty, (size_t)-1);
    if (!f) return -1;
    Wd2SysvVaList again = *va;
    int n = wd2_format_va(NULL, 0, f, va);
    char* s = n < 0 ? NULL : (char*)malloc((size_t)n + 1);
    if (!s) { free(f); return -1; }
    wd2_format_va(s, (size_t)n + 1, f, &again);
    free(f);
    size_t out = 0;
    int fits = cap > 0;
    for (const unsigned char* p = (const unsigned char*)s; *p;) {
        uint32_t c = *p++;
        int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (more) c &= 0x3Fu >> more;
        while (more-- && (*p & 0xC0) == 0x80) c = (c << 6) | (*p++ & 63);
        int units = c >= 0x10000 ? 2 : 1;
        if (out + (size_t)units >= cap) { fits = 0; break; }
        if (units == 2) {
            c -= 0x10000;
            buf[out++] = (uint16_t)(0xD800 + (c >> 10));
            buf[out++] = (uint16_t)(0xDC00 + (c & 0x3FF));
        } else {
            buf[out++] = (uint16_t)c;
        }
    }
    if (cap) buf[out] = 0;
    free(s);
    return fits ? (int)out : -1;
}

/* Every scanf argument is a pointer and guest/host are both LP64, so the host
 * scanner can be used once the pointers are pulled out of the guest va_list. */
#define SCAN_MAX 24
int wd2_scan_va(const char* str, const char* fmt, Wd2SysvVaList* va) {
    if (!str || !fmt) return -1;
    void* a[SCAN_MAX] = {0};
    int n = 0;
    for (const char* p = fmt; *p; p++) {
        if (*p != '%') continue;
        p++;
        if (*p == '%') continue;
        int store = *p != '*';
        while (*p && strchr("*0123456789hljztqL", *p)) p++;
        if (!*p) break;
        if (*p == '[') {
            p++;
            if (*p == '^') p++;
            if (*p == ']') p++;
            while (*p && *p != ']') p++;
            if (!*p) break;
        }
        if (store) {
            if (n == SCAN_MAX) return -1;
            a[n++] = (void*)(uintptr_t)wd2_va_gp(va);
        }
    }
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
    return sscanf(str, fmt, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10],
                  a[11], a[12], a[13], a[14], a[15], a[16], a[17], a[18], a[19], a[20], a[21],
                  a[22], a[23]);
#pragma GCC diagnostic pop
}

int wd2_scan_va_w(const uint16_t* str, const uint16_t* fmt, Wd2SysvVaList* va) {
    if (!str || !fmt) return -1;
    char* s = utf16_to_utf8(str, (size_t)-1);
    char* f = utf16_to_utf8(fmt, (size_t)-1);
    int r = s && f ? wd2_scan_va(s, f, va) : -1;
    free(s);
    free(f);
    return r;
}
