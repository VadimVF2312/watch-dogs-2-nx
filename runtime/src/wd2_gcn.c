#include "wd2_gcn.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum Fmt { SOP2, SOPK, SOP1, SOPC, SOPP, SMRD, VOP2, VOP1, VOPC, VOP3, VINTRP, DS, MUBUF, MTBUF, MIMG, EXP };
enum { VCC = 106, M0 = 124, EXEC = 126, SRC_LIT = 255 };
#define MAX_INST 16384

typedef struct Inst {
    uint8_t fmt, len;
    uint16_t op;
    uint32_t w0, w1, lit;
    uint32_t pc;     /* dword index in the main program */
    uint64_t next;   /* guest address after this instruction */
} Inst;

/* What a translation takes from the draw, in order, see
 * wd2_gcn_translate_cached(). */
typedef struct Step {
    enum { STEP_EVAL, STEP_FETCH, STEP_RES } what;
    Inst inst;               /* EVAL; of a storage image: the source of its level */
    uint32_t* words;         /* FETCH: the inlined fetch shader */
    uint32_t count;
    Wd2GcnResKind kind;      /* RES */
    uint32_t sreg, facts[2];
    bool written, array, has_level;
    int index;
} Step;

typedef struct Gen {
    const Wd2GcnInput* in;
    Wd2GcnOutput* out;
    Inst* inst;
    uint32_t count;
    char* text;
    size_t len, cap;
    uint32_t s[128];  /* scalar registers as evaluated on the CPU */
    bool scc;
    bool guard;       /* EXEC may be zero for this lane */
    bool lds, quad, open, wrote_pos;
    char tmp[64][512];
    unsigned tmp_at;
    Step* steps;      /* recorded if not NULL */
    uint32_t step_count, step_cap;
    bool load_consts; /* cpu_eval() also collects constants */
} Gen;

static Step* step(Gen* g) {
    static Step none;
    if (!g->steps) return &none;
    if (g->step_count == g->step_cap) {
        Step* n = realloc(g->steps, 2ull * g->step_cap * sizeof *n);
        if (!n) { snprintf(g->out->error, sizeof g->out->error, "no memory"); return &none; }
        g->steps = n;
        g->step_cap *= 2;
    }
    Step* s = &g->steps[g->step_count++];
    memset(s, 0, sizeof *s);
    return s;
}

static void emit(Gen* g, const char* fmt, ...) {
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int n = vsnprintf(g->text + g->len, g->cap - g->len, fmt, ap);
        va_end(ap);
        if (n < 0) return;
        if ((size_t)n < g->cap - g->len) { g->len += (size_t)n; return; }
        char* t = realloc(g->text, g->cap * 2 + (size_t)n);
        if (!t) return;
        g->text = t;
        g->cap = g->cap * 2 + (size_t)n;
    }
}
/* Short-lived formatted string. */
static const char* T(Gen* g, const char* fmt, ...) {
    char* t = g->tmp[g->tmp_at++ % 64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof g->tmp[0], fmt, ap);
    va_end(ap);
    return t;
}
static void fail(Gen* g, const char* what, const Inst* i) {
    if (!g->out->error[0])
        snprintf(g->out->error, sizeof g->out->error, "%s: format %d op %d (%08x %08x) at +%#x", what, i->fmt, i->op,
                 i->w0, i->w1, i->pc * 4);
}

/* ---- decoding ----------------------------------------------------------- */

static bool rd32(Gen* g, uint64_t a, uint32_t* v) { return g->in->read(a, v, 4); }

static bool decode(Gen* g, uint64_t at, uint32_t pc, Inst* i) {
    uint32_t w;
    if (!rd32(g, at, &w)) return false;
    memset(i, 0, sizeof *i);
    i->w0 = w;
    i->pc = pc;
    i->len = 1;
    bool lit = false;
    if (!(w >> 31)) {
        uint32_t op = w >> 25;
        if (op == 0x3E) { i->fmt = VOPC; i->op = w >> 17 & 255; }
        else if (op == 0x3F) { i->fmt = VOP1; i->op = w >> 9 & 255; }
        else { i->fmt = VOP2; i->op = (uint16_t)op; }
        lit = (w & 511) == SRC_LIT || (i->fmt == VOP2 && (op == 32 || op == 33));
    } else if (w >> 30 == 2) {
        uint32_t t = w >> 23;
        lit = (w & 255) == SRC_LIT;
        if (t == 0x17D) { i->fmt = SOP1; i->op = w >> 8 & 255; }
        else if (t == 0x17E) { i->fmt = SOPC; i->op = w >> 16 & 127; lit |= (w >> 8 & 255) == SRC_LIT; }
        else if (t == 0x17F) { i->fmt = SOPP; i->op = w >> 16 & 127; lit = false; }
        else if (w >> 28 == 0xB) { i->fmt = SOPK; i->op = w >> 23 & 31; lit = i->op == 21; }
        else { i->fmt = SOP2; i->op = w >> 23 & 127; lit |= (w >> 8 & 255) == SRC_LIT; }
    } else {
        i->len = 2;
        switch (w >> 26) {
        case 0x30: case 0x31:
            i->fmt = SMRD; i->op = w >> 22 & 31; i->len = 1;
            lit = !(w >> 8 & 1) && (w & 255) == 255;
            break;
        case 0x32: i->fmt = VINTRP; i->op = w >> 16 & 3; i->len = 1; break;
        case 0x34: case 0x35: i->fmt = VOP3; i->op = w >> 17 & 511; break;
        case 0x36: i->fmt = DS; i->op = w >> 18 & 255; break;
        case 0x38: i->fmt = MUBUF; i->op = w >> 18 & 127; break;
        case 0x3A: i->fmt = MTBUF; i->op = w >> 16 & 7; break;
        case 0x3C: i->fmt = MIMG; i->op = w >> 18 & 127; break;
        case 0x3E: i->fmt = EXP; break;
        default: return false;
        }
    }
    if (lit) { i->len = 2; if (!rd32(g, at + 4, &i->lit)) return false; }
    else if (i->len == 2 && !rd32(g, at + 4, &i->w1)) return false;
    i->next = at + 4u * i->len;
    return true;
}
static uint32_t branch_target(const Inst* i) { return i->pc + 1 + (uint32_t)(int16_t)(i->w0 & 0xFFFF); }

/* ---- scalar evaluation on the CPU --------------------------------------- */

static uint32_t const_src(uint32_t n, uint32_t lit) {
    static const uint32_t f[8] = { 0x3F000000, 0xBF000000, 0x3F800000, 0xBF800000,
                                   0x40000000, 0xC0000000, 0x40800000, 0xC0800000 };
    if (n >= 128 && n <= 192) return n - 128;
    if (n >= 193 && n <= 208) return (uint32_t)-(int32_t)(n - 192);
    if (n >= 240 && n <= 247) return f[n - 240];
    return n == SRC_LIT ? lit : 0;
}
static uint32_t cpu_src(Gen* g, uint32_t n, uint32_t lit) { return n < 128 ? g->s[n] : const_src(n, lit); }
static uint64_t cpu_src64(Gen* g, uint32_t n, uint32_t lit) {
    if (n < 127) return g->s[n] | (uint64_t)g->s[n + 1] << 32;
    uint32_t v = const_src(n, lit);
    return n >= 193 && n <= 208 ? (uint64_t)(int64_t)(int32_t)v : v;
}
static void cpu_set(Gen* g, uint32_t d, uint32_t v) { if (d < 128) g->s[d] = v; }
static void cpu_set64(Gen* g, uint32_t d, uint64_t v) { cpu_set(g, d, (uint32_t)v); cpu_set(g, d + 1, (uint32_t)(v >> 32)); }

static uint32_t smrd_offset(Gen* g, const Inst* i) {
    uint32_t o = i->w0 & 255;
    if (i->w0 >> 8 & 1) return o * 4;
    /* Immediates, 8-bit or literal, count dwords; a register holds bytes. */
    return o == 255 ? i->lit * 4 : g->s[o & 127];
}

static void cpu_eval(Gen* g, const Inst* i) {
    uint32_t w = i->w0;
    if (i->fmt == SOP2) {
        uint32_t d = w >> 16 & 127, a = cpu_src(g, w & 255, i->lit), b = cpu_src(g, w >> 8 & 255, i->lit), r = 0;
        uint64_t A = cpu_src64(g, w & 255, i->lit), B = cpu_src64(g, w >> 8 & 255, i->lit), R = 0;
        bool wide = false, scc = true;
        switch (i->op) {
        case 0: r = a + b; g->scc = r < a; scc = false; break;
        case 1: r = a - b; g->scc = b > a; scc = false; break;
        case 2: r = a + b; scc = false; break;
        case 3: r = a - b; scc = false; break;
        case 4: { uint64_t t = (uint64_t)a + b + g->scc; r = (uint32_t)t; g->scc = t >> 32; scc = false; break; }
        case 6: r = (int32_t)a < (int32_t)b ? a : b; break;
        case 7: r = a < b ? a : b; break;
        case 8: r = (int32_t)a > (int32_t)b ? a : b; break;
        case 9: r = a > b ? a : b; break;
        case 10: r = g->scc ? a : b; scc = false; break;
        case 11: R = g->scc ? A : B; wide = true; scc = false; break;
        case 14: r = a & b; break;
        case 15: R = A & B; wide = true; break;
        case 16: r = a | b; break;
        case 17: R = A | B; wide = true; break;
        case 18: r = a ^ b; break;
        case 19: R = A ^ B; wide = true; break;
        case 20: r = a & ~b; break;
        case 21: R = A & ~B; wide = true; break;
        case 30: r = a << (b & 31); break;
        case 31: R = A << (b & 63); wide = true; break;
        case 32: r = a >> (b & 31); break;
        case 33: R = A >> (b & 63); wide = true; break;
        case 34: r = (uint32_t)((int32_t)a >> (b & 31)); break;
        case 36: r = ((1u << (a & 31)) - 1) << (b & 31); scc = false; break;
        case 38: r = a * b; scc = false; break;
        case 39: { uint32_t n = b >> 16 & 127; r = n ? (a >> (b & 31)) & (n > 31 ? ~0u : (1u << n) - 1) : 0; break; }
        default: return;
        }
        if (wide) { cpu_set64(g, d, R); if (scc) g->scc = R != 0; }
        else { cpu_set(g, d, r); if (scc) g->scc = r != 0; }
    } else if (i->fmt == SOP1) {
        uint32_t d = w >> 16 & 127;
        if (i->op == 3) cpu_set(g, d, cpu_src(g, w & 255, i->lit));
        else if (i->op == 4 || i->op == 10) cpu_set64(g, d, cpu_src64(g, w & 255, i->lit));
        else if (i->op == 7) cpu_set(g, d, ~cpu_src(g, w & 255, i->lit));
        else if (i->op == 31) cpu_set64(g, d, i->next);
    } else if (i->fmt == SOPK) {
        uint32_t d = w >> 16 & 127, k = (uint32_t)(int16_t)w;
        if (i->op == 0) cpu_set(g, d, k);
        else if (i->op == 15) cpu_set(g, d, g->s[d] + k);
        else if (i->op == 16) cpu_set(g, d, g->s[d] * k);
    } else if (i->fmt == SOPC) {
        uint32_t a = cpu_src(g, w & 255, i->lit), b = cpu_src(g, w >> 8 & 255, i->lit);
        int32_t x = (int32_t)a, y = (int32_t)b;
        switch (i->op) {
        case 0: case 6: g->scc = a == b; break;
        case 1: case 7: g->scc = a != b; break;
        case 2: g->scc = x > y; break;
        case 3: g->scc = x >= y; break;
        case 4: g->scc = x < y; break;
        case 5: g->scc = x <= y; break;
        case 8: g->scc = a > b; break;
        case 9: g->scc = a >= b; break;
        case 10: g->scc = a < b; break;
        case 11: g->scc = a <= b; break;
        }
    } else if (i->fmt == SMRD && i->op < 13 && i->op != 5 && i->op != 6 && i->op != 7) {
        uint32_t d = w >> 15 & 127, base = (w >> 9 & 63) * 2, n = 1u << (i->op & 7), v[16] = { 0 };
        uint64_t a = (g->s[base] | (uint64_t)(g->s[base + 1] & (i->op < 8 ? 0xFFFF : 0xFFF)) << 32) + smrd_offset(g, i);
        g->in->read(a & ~3ull, v, 4 * n);
        for (uint32_t k = 0; k < n; k++) cpu_set(g, d + k, v[k]);
        if (g->load_consts && i->op < 5)
            for (uint32_t k = 0; k < n; k++) g->out->consts[g->out->const_count++] = v[k];
    }
}

/* ---- resources ---------------------------------------------------------- */

static const char* konst(Gen* g, uint32_t k) {
    return g->in->deko ? T(g, "kv[%u].%c", k / 4, "xyzw"[k & 3]) : T(g, "k[%u]", k);
}
/* Expression for an image read without a sampler (s < 0) or through one. */
static const char* texture_name(Gen* g, int image, int s) {
    Wd2GcnOutput* o = g->out;
    if (!g->in->deko) return T(g, "im%d", image);
    uint32_t k = 0;
    /* Unfiltered reads can use any binding of the image. */
    while (k < o->tex_count && (o->tex[k].image != image || (s >= 0 && o->tex[k].sampler != s && o->tex[k].sampler >= 0))) k++;
    if (k == WD2_GCN_MAX_TEX) {
        snprintf(o->error, sizeof o->error, "too many textures");
        return "tx0";
    }
    if (k == o->tex_count) { o->tex[k].image = (int16_t)image; o->tex[k].sampler = -1; o->tex_count++; }
    if (s >= 0) o->tex[k].sampler = (int16_t)s;
    return T(g, "tx%u", k);
}

/* Everything the text can depend on in a descriptor. */
static void res_facts(const Wd2GcnRes* r, uint32_t f[2]) {
    f[0] = r->kind == WD2_RES_SAMPLER ? r->desc[0] >> 12 & 7 : r->kind == WD2_RES_BUFFER ? r->desc[1] >> 16 : r->desc[1] >> 20;
    f[1] = r->kind == WD2_RES_SAMPLER ? 0 : r->kind == WD2_RES_BUFFER ? r->desc[3] : r->desc[3] & 0xF0000FFF;
}

static int find_res(Gen* g, Wd2GcnResKind kind, uint32_t sreg, bool written, bool array, int mip) {
    Wd2GcnOutput* o = g->out;
    Wd2GcnRes r = { .kind = kind, .written = written, .array_view = array, .storage_mip = mip };
    uint32_t n = kind == WD2_RES_BUFFER || kind == WD2_RES_SAMPLER ? 4 : 8;
    for (uint32_t k = 0; k < n; k++) r.desc[k] = sreg + k < 128 ? g->s[sreg + k] : 0;
    for (uint32_t k = 0; k < o->res_count; k++) {
        Wd2GcnRes* e = &o->res[k];
        if (e->kind == kind && e->array_view == array && e->storage_mip == mip && !memcmp(e->desc, r.desc, sizeof r.desc)) {
            e->written |= written;
            return (int)k;
        }
    }
    if (o->res_count == WD2_GCN_MAX_RES) {
        snprintf(o->error, sizeof o->error, "too many resources");
        return 0;
    }
    o->res[o->res_count] = r;
    return (int)o->res_count++;
}

static int add_res(Gen* g, Wd2GcnResKind kind, uint32_t sreg, bool written, bool array, int mip) {
    const int k = find_res(g, kind, sreg, written, array, mip);
    if (g->steps) {
        Step* s = step(g);
        s->what = STEP_RES;
        s->kind = kind;
        s->sreg = sreg;
        s->written = written;
        s->array = array;
        s->index = k;
        res_facts(&g->out->res[k], s->facts);
    }
    return k;
}

/* ---- operands ----------------------------------------------------------- */

static const char* src(Gen* g, uint32_t n, uint32_t lit) {
    if (n >= 256) return T(g, "v[%u]", n - 256);
    if (n < 128) return T(g, "s[%u]", n);
    if (n == 251) return "(1u-(s[106]&1u))";
    if (n == 252) return "(1u-(s[126]&1u))";
    if (n == 253) return "uint(scc)";
    return T(g, "0x%xu", const_src(n, lit));
}
static const char* src_hi(Gen* g, uint32_t n, uint32_t lit) {
    if (n >= 256) return T(g, "v[%u]", n - 255);
    if (n < 127) return T(g, "s[%u]", n + 1);
    return T(g, "0x%xu", (uint32_t)(cpu_src64(g, n < 128 ? 128 : n, lit) >> 32));
}

static void close_guard(Gen* g) { if (g->open) { emit(g, "}\n"); g->open = false; } }
/* Vector instructions only act on active lanes. */
static void open_guard(Gen* g) {
    if (!g->guard) return;
    if (!g->open) { emit(g, "if((s[126]&1u)!=0u){\n"); g->open = true; }
}

/* ---- scalar instructions ------------------------------------------------ */

static void set64(Gen* g, uint32_t d, const char* lo, const char* hi, bool scc) {
    emit(g, "t2=uvec2(%s,%s);s[%u]=t2.x;s[%u]=t2.y;", lo, hi, d, d + 1);
    if (scc) emit(g, "scc=(t2.x&1u)!=0u;");
    emit(g, "\n");
}
static const char* logic(Gen* g, int k, const char* a, const char* b) {
    static const char* f[] = { "(%s&%s)", "(%s|%s)", "(%s^%s)", "(%s&~%s)", "(%s|~%s)", "~(%s&%s)", "~(%s|%s)", "~(%s^%s)" };
    return T(g, f[k], a, b);
}

static void gen_sop2(Gen* g, const Inst* i) {
    uint32_t w = i->w0, d = w >> 16 & 127, x = w & 255, y = w >> 8 & 255;
    const char *a = src(g, x, i->lit), *b = src(g, y, i->lit), *A = src_hi(g, x, i->lit), *B = src_hi(g, y, i->lit);
    const char* r = NULL;
    bool scc = true;
    if (i->op >= 14 && i->op <= 29) {
        int k = (i->op - 14) / 2;
        if (i->op & 1) { set64(g, d, logic(g, k, a, b), logic(g, k, A, B), true); return; }
        r = logic(g, k, a, b);
    } else switch (i->op) {
    case 0: emit(g, "t0=%s;t1=t0+%s;scc=t1<t0;s[%u]=t1;\n", a, b, d); return;
    case 1: emit(g, "t0=%s;t1=%s;scc=t1>t0;s[%u]=t0-t1;\n", a, b, d); return;
    case 2: emit(g, "t0=%s;t1=%s;t3=t0+t1;scc=int((t0^t3)&(t1^t3))<0;s[%u]=t3;\n", a, b, d); return;
    case 3: emit(g, "t0=%s;t1=%s;t3=t0-t1;scc=int((t0^t1)&(t0^t3))<0;s[%u]=t3;\n", a, b, d); return;
    case 4: emit(g, "t0=%s;t1=%s;t3=t0+t1+uint(scc);scc=scc?t3<=t0:t3<t0;s[%u]=t3;\n", a, b, d); return;
    case 5: emit(g, "t0=%s;t1=%s;t3=t0-t1-uint(scc);scc=scc?t1>=t0:t1>t0;s[%u]=t3;\n", a, b, d); return;
    case 6: emit(g, "t0=%s;t1=%s;scc=int(t0)<int(t1);s[%u]=scc?t0:t1;\n", a, b, d); return;
    case 7: emit(g, "t0=%s;t1=%s;scc=t0<t1;s[%u]=scc?t0:t1;\n", a, b, d); return;
    case 8: emit(g, "t0=%s;t1=%s;scc=int(t0)>int(t1);s[%u]=scc?t0:t1;\n", a, b, d); return;
    case 9: emit(g, "t0=%s;t1=%s;scc=t0>t1;s[%u]=scc?t0:t1;\n", a, b, d); return;
    case 10: r = T(g, "scc?%s:%s", a, b); scc = false; break;
    case 11: set64(g, d, T(g, "scc?%s:%s", a, b), T(g, "scc?%s:%s", A, B), false); return;
    case 30: r = T(g, "%s<<(%s&31u)", a, b); break;
    case 32: r = T(g, "%s>>(%s&31u)", a, b); break;
    case 34: r = T(g, "uint(int(%s)>>(%s&31u))", a, b); break;
    case 31: emit(g, "t2=shl64(uvec2(%s,%s),%s);s[%u]=t2.x;s[%u]=t2.y;scc=(t2.x|t2.y)!=0u;\n", a, A, b, d, d + 1); return;
    case 33: emit(g, "t2=shr64(uvec2(%s,%s),%s);s[%u]=t2.x;s[%u]=t2.y;scc=(t2.x|t2.y)!=0u;\n", a, A, b, d, d + 1); return;
    case 36: r = T(g, "((1u<<(%s&31u))-1u)<<(%s&31u)", a, b); scc = false; break;
    case 37: emit(g, "t2=shl64(shl64(uvec2(1u,0u),%s)-uvec2(1u,0u),%s);s[%u]=t2.x;s[%u]=t2.y;\n", a, b, d, d + 1); return;
    case 38: r = T(g, "%s*%s", a, b); scc = false; break;
    case 39: r = T(g, "bfeu(%s,%s&31u,(%s>>16)&127u)", a, b, b); break;
    case 40: r = T(g, "bfei(%s,%s&31u,(%s>>16)&127u)", a, b, b); break;
    case 44: r = T(g, "uint(abs(int(%s)-int(%s)))", a, b); break;
    default: fail(g, "scalar op", i); return;
    }
    emit(g, "s[%u]=%s;", d, r);
    if (scc) emit(g, "scc=s[%u]!=0u;", d);
    emit(g, "\n");
}

static void gen_sop1(Gen* g, const Inst* i) {
    uint32_t w = i->w0, d = w >> 16 & 127, x = w & 255;
    const char *a = src(g, x, i->lit), *A = src_hi(g, x, i->lit);
    if (i->op >= 36 && i->op <= 43) { /* s_<op>_saveexec_b64: exec = src op exec */
        static const uint8_t k[] = { 0, 1, 2, 3, 4, 5, 6, 7 };
        emit(g, "t2=uvec2(%s,%s);t0=s[126];t1=s[127];s[126]=%s;s[127]=%s;s[%u]=t0;s[%u]=t1;scc=(s[126]&1u)!=0u;\n", a, A,
             logic(g, k[i->op - 36], "t2.x", "s[126]"), logic(g, k[i->op - 36], "t2.y", "s[127]"), d, d + 1);
        return;
    }
    switch (i->op) {
    case 3: emit(g, "s[%u]=%s;\n", d, a); return;
    case 4: set64(g, d, a, A, false); return;
    case 5: emit(g, "if(scc)s[%u]=%s;\n", d, a); return;
    case 6: emit(g, "if(scc){t2=uvec2(%s,%s);s[%u]=t2.x;s[%u]=t2.y;}\n", a, A, d, d + 1); return;
    case 7: emit(g, "s[%u]=~%s;scc=s[%u]!=0u;\n", d, a, d); return;
    case 8: set64(g, d, T(g, "~%s", a), T(g, "~%s", A), true); return;
    case 9: emit(g, "s[%u]=%s;scc=s[%u]!=0u;\n", d, a, d); return;
    case 10: set64(g, d, a, A, true); return;
    case 11: emit(g, "s[%u]=bitfieldReverse(%s);\n", d, a); return;
    case 15: emit(g, "s[%u]=uint(bitCount(%s));scc=s[%u]!=0u;\n", d, a, d); return;
    case 16: emit(g, "s[%u]=uint(bitCount(%s)+bitCount(%s));scc=s[%u]!=0u;\n", d, a, A, d); return;
    case 19: emit(g, "s[%u]=uint(findLSB(%s));\n", d, a); return;
    case 20: emit(g, "t2=uvec2(%s,%s);s[%u]=t2.x!=0u?uint(findLSB(t2.x)):t2.y!=0u?32u+uint(findLSB(t2.y)):~0u;\n", a, A, d); return;
    case 21: emit(g, "t0=%s;s[%u]=t0!=0u?uint(31-findMSB(t0)):~0u;\n", a, d); return;
    case 25: emit(g, "s[%u]=uint(bitfieldExtract(int(%s),0,8));\n", d, a); return;
    case 26: emit(g, "s[%u]=uint(bitfieldExtract(int(%s),0,16));\n", d, a); return;
    case 27: emit(g, "s[%u]&=~(1u<<(%s&31u));\n", d, a); return;
    case 29: emit(g, "s[%u]|=1u<<(%s&31u);\n", d, a); return;
    case 31: return; /* s_getpc: only used for addresses the CPU resolves */
    case 33: return; /* fetch shader call, inlined by the scanner */
    default: fail(g, "scalar op", i);
    }
}

static const char* const kCmp[8] = { NULL, "<", "==", "<=", ">", "!=", ">=", NULL };

static void gen_sopc(Gen* g, const Inst* i) {
    static const char* const o[] = { "==", "!=", ">", ">=", "<", "<=" };
    const char *a = src(g, i->w0 & 255, i->lit), *b = src(g, i->w0 >> 8 & 255, i->lit);
    if (i->op < 6) emit(g, "scc=int(%s)%sint(%s);\n", a, o[i->op], b);
    else if (i->op < 12) emit(g, "scc=%s%s%s;\n", a, o[i->op - 6], b);
    else if (i->op < 14) emit(g, "scc=((%s>>(%s&31u))&1u)==%uu;\n", a, b, i->op - 12u);
    else fail(g, "scalar compare", i);
}
static void gen_sopk(Gen* g, const Inst* i) {
    static const char* const o[] = { "==", "!=", ">", ">=", "<", "<=" };
    uint32_t d = i->w0 >> 16 & 127;
    int k = (int16_t)i->w0;
    if (i->op == 0) emit(g, "s[%u]=0x%xu;\n", d, (uint32_t)k);
    else if (i->op == 2) emit(g, "if(scc)s[%u]=0x%xu;\n", d, (uint32_t)k);
    else if (i->op >= 3 && i->op <= 8) emit(g, "scc=int(s[%u])%s(%d);\n", d, o[i->op - 3], k);
    else if (i->op >= 9 && i->op <= 14) emit(g, "scc=s[%u]%s%uu;\n", d, o[i->op - 9], (uint32_t)k & 0xFFFF);
    else if (i->op == 15) emit(g, "t0=s[%u];s[%u]=t0+0x%xu;scc=int((t0^s[%u])&(0x%xu^s[%u]))<0;\n", d, d, (uint32_t)k, d, (uint32_t)k, d);
    else if (i->op == 16) emit(g, "s[%u]*=0x%xu;\n", d, (uint32_t)k);
    else if (i->op != 19 && i->op != 21) fail(g, "scalar constant op", i);
}

static void gen_smrd(Gen* g, const Inst* i) {
    uint32_t d = i->w0 >> 15 & 127, base = (i->w0 >> 9 & 63) * 2, n = 1u << (i->op & 7);
    if (i->op < 5) { /* plain memory: the CPU already read it */
        uint32_t v[16] = { 0 };
        uint64_t a = (g->s[base] | (uint64_t)(g->s[base + 1] & 0xFFFF) << 32) + smrd_offset(g, i);
        g->in->read(a & ~3ull, v, 4 * n);
        if (g->out->const_count + n > WD2_GCN_MAX_CONSTS) { fail(g, "constants overflow", i); return; }
        for (uint32_t k = 0; k < n; k++) {
            emit(g, "s[%u]=%s;", d + k, konst(g, g->out->const_count));
            g->out->consts[g->out->const_count++] = v[k];
        }
        emit(g, "\n");
    } else if (i->op >= 8 && i->op < 13) {
        int r = add_res(g, WD2_RES_BUFFER, base, false, false, 0);
        uint32_t o = i->w0 & 255;
        const char* at = i->w0 >> 8 & 1 ? T(g, "%uu", o) : o == 255 ? T(g, "%uu", i->lit) : T(g, "(s[%u]>>2)", o & 127);
        emit(g, "t0=%s;", at);
        for (uint32_t k = 0; k < n; k++) emit(g, "s[%u]=b%d.d[t0+%uu];", d + k, r, k);
        emit(g, "\n");
    } else if (i->op != 31 && i->op != 29) { /* cache invalidation */
        if (i->op == 30) emit(g, "s[%u]=0u;s[%u]=0u;\n", d, d + 1); /* memtime */
        else fail(g, "scalar memory op", i);
    }
}

/* ---- vector ALU --------------------------------------------------------- */

typedef struct Alu {
    uint32_t d, sd;          /* VGPR destination, scalar destination */
    uint32_t x[3], lit;
    uint8_t neg, abs;
    bool clamp;
    uint32_t omod;
} Alu;

static const char* U(Gen* g, const Alu* a, int k) { return src(g, a->x[k], a->lit); }
static const char* F(Gen* g, const Alu* a, int k) {
    const char* r = T(g, "F(%s)", U(g, a, k));
    if (a->abs >> k & 1) r = T(g, "abs(%s)", r);
    return a->neg >> k & 1 ? T(g, "(-%s)", r) : r;
}
static void setf(Gen* g, const Alu* a, const char* e) {
    static const char* const m[] = { "", "*2.0", "*4.0", "*0.5" };
    if (a->omod) e = T(g, "(%s)%s", e, m[a->omod]);
    if (a->clamp) e = T(g, "clamp(%s,0.0,1.0)", e);
    emit(g, "v[%u]=U(%s);\n", a->d, e);
}
static void setu(Gen* g, const Alu* a, const char* e) { emit(g, "v[%u]=%s;\n", a->d, e); }

static void gen_vop2(Gen* g, const Inst* i, uint32_t op, const Alu* a) {
    const char *u = U(g, a, 0), *w = U(g, a, 1), *x = F(g, a, 0), *y = F(g, a, 1);
#define S24(e) T(g, "bitfieldExtract(int(%s),0,24)", e)
#define U24(e) T(g, "(%s&0xffffffu)", e)
    switch (op) {
    case 0: setu(g, a, a->neg | a->abs ? T(g, "(s[%u]&1u)!=0u?U(%s):U(%s)", a->x[2], y, x)
                                      : T(g, "(s[%u]&1u)!=0u?%s:%s", a->x[2], w, u)); return;
    case 1: emit(g, "s[%u]=%s;\n", a->d, u); return; /* v_readlane */
    case 2: setu(g, a, u); return;                   /* v_writelane */
    case 3: setf(g, a, T(g, "%s+%s", x, y)); return;
    case 4: setf(g, a, T(g, "%s-%s", x, y)); return;
    case 5: setf(g, a, T(g, "%s-%s", y, x)); return;
    case 6: setf(g, a, T(g, "mull(%s,%s)+F(v[%u])", x, y, a->d)); return;
    case 7: setf(g, a, T(g, "mull(%s,%s)", x, y)); return;
    case 8: setf(g, a, T(g, "%s*%s", x, y)); return;
    case 9: setu(g, a, T(g, "uint(%s*%s)", S24(u), S24(w))); return;
    case 10: emit(g, "imulExtended(%s,%s,i0,i1);v[%u]=uint(i0);\n", S24(u), S24(w), a->d); return;
    case 11: setu(g, a, T(g, "%s*%s", U24(u), U24(w))); return;
    case 12: emit(g, "umulExtended(%s,%s,t0,t1);v[%u]=t0;\n", U24(u), U24(w), a->d); return;
    case 13: case 15: setf(g, a, T(g, "min(%s,%s)", x, y)); return;
    case 14: case 16: setf(g, a, T(g, "max(%s,%s)", x, y)); return;
    case 17: setu(g, a, T(g, "uint(min(int(%s),int(%s)))", u, w)); return;
    case 18: setu(g, a, T(g, "uint(max(int(%s),int(%s)))", u, w)); return;
    case 19: setu(g, a, T(g, "min(%s,%s)", u, w)); return;
    case 20: setu(g, a, T(g, "max(%s,%s)", u, w)); return;
    case 21: setu(g, a, T(g, "%s>>(%s&31u)", u, w)); return;
    case 22: setu(g, a, T(g, "%s>>(%s&31u)", w, u)); return;
    case 23: setu(g, a, T(g, "uint(int(%s)>>(%s&31u))", u, w)); return;
    case 24: setu(g, a, T(g, "uint(int(%s)>>(%s&31u))", w, u)); return;
    case 25: setu(g, a, T(g, "%s<<(%s&31u)", u, w)); return;
    case 26: setu(g, a, T(g, "%s<<(%s&31u)", w, u)); return;
    case 27: setu(g, a, T(g, "%s&%s", u, w)); return;
    case 28: setu(g, a, T(g, "%s|%s", u, w)); return;
    case 29: setu(g, a, T(g, "%s^%s", u, w)); return;
    case 30: setu(g, a, T(g, "((1u<<(%s&31u))-1u)<<(%s&31u)", u, w)); return;
    case 31: setf(g, a, T(g, "fma(%s,%s,F(v[%u]))", x, y, a->d)); return;
    case 32: setf(g, a, T(g, "fma(%s,F(0x%xu),%s)", x, a->lit, y)); return;
    case 33: setf(g, a, T(g, "fma(%s,%s,F(0x%xu))", x, y, a->lit)); return;
    case 34: setu(g, a, T(g, "uint(bitCount(%s))+%s", u, w)); return;
    case 35: case 36: setu(g, a, w); return; /* mbcnt: no lanes below this one */
    case 37: emit(g, "t0=%s;t1=t0+%s;s[%u]=uint(t1<t0);s[%u]=0u;v[%u]=t1;\n", u, w, a->sd, a->sd + 1, a->d); return;
    case 38: emit(g, "t0=%s;t1=%s;s[%u]=uint(t1>t0);s[%u]=0u;v[%u]=t0-t1;\n", u, w, a->sd, a->sd + 1, a->d); return;
    case 39: emit(g, "t0=%s;t1=%s;s[%u]=uint(t1>t0);s[%u]=0u;v[%u]=t0-t1;\n", w, u, a->sd, a->sd + 1, a->d); return;
    case 40: emit(g, "t0=%s;t1=%s;t3=s[%u]&1u;t2.x=t0+t1+t3;s[%u]=uint(t3!=0u?t2.x<=t0:t2.x<t0);s[%u]=0u;v[%u]=t2.x;\n",
                  u, w, a->x[2], a->sd, a->sd + 1, a->d); return;
    case 41: case 42:
        emit(g, "t0=%s;t1=%s;t3=s[%u]&1u;s[%u]=uint(t3!=0u?t1>=t0:t1>t0);s[%u]=0u;v[%u]=t0-t1-t3;\n",
             op == 41 ? u : w, op == 41 ? w : u, a->x[2], a->sd, a->sd + 1, a->d);
        return;
    case 43: setf(g, a, T(g, "ldexp(%s,int(%s))", x, w)); return;
    case 45: setu(g, a, T(g, "packSnorm2x16(vec2(%s,%s))", x, y)); return;
    case 46: setu(g, a, T(g, "packUnorm2x16(vec2(%s,%s))", x, y)); return;
    case 47: setu(g, a, T(g, "packHalf2x16(vec2(%s,%s))", x, y)); return;
    case 48: setu(g, a, T(g, "min(%s,65535u)|(min(%s,65535u)<<16)", u, w)); return;
    case 49: setu(g, a, T(g, "(uint(clamp(int(%s),-32768,32767))&65535u)|(uint(clamp(int(%s),-32768,32767))<<16)", u, w)); return;
    default: fail(g, "vector op2", i);
    }
}

static void gen_vop1(Gen* g, const Inst* i, uint32_t op, const Alu* a) {
    const char *u = U(g, a, 0), *x = F(g, a, 0);
    switch (op) {
    case 0: return;
    case 1: /* the 64-bit encoding may negate the value */
        if (a->neg | a->abs || a->clamp || a->omod) setf(g, a, x);
        else setu(g, a, u);
        return;
    case 2: emit(g, "s[%u]=%s;\n", a->d, u); return;
    case 5: setf(g, a, T(g, "float(int(%s))", u)); return;
    case 6: setf(g, a, T(g, "float(%s)", u)); return;
    case 7: setu(g, a, T(g, "f2u(%s)", x)); return;
    case 8: setu(g, a, T(g, "f2i(%s)", x)); return;
    case 10: setu(g, a, T(g, "packHalf2x16(vec2(%s,0.0))", x)); return;
    case 11: setf(g, a, T(g, "unpackHalf2x16(%s).x", u)); return;
    case 12: setu(g, a, T(g, "f2i(floor(%s+0.5))", x)); return;
    case 13: setu(g, a, T(g, "f2i(floor(%s))", x)); return;
    case 14: setf(g, a, T(g, "float(bitfieldExtract(int(%s),0,4))*0.0625", u)); return;
    case 17: case 18: case 19: case 20: setf(g, a, T(g, "float((%s>>%uu)&255u)", u, (op - 17) * 8)); return;
    case 32: setf(g, a, T(g, "fract(%s)", x)); return;
    case 33: setf(g, a, T(g, "trunc(%s)", x)); return;
    case 34: setf(g, a, T(g, "ceil(%s)", x)); return;
    case 35: setf(g, a, T(g, "roundEven(%s)", x)); return;
    case 36: setf(g, a, T(g, "floor(%s)", x)); return;
    case 37: setf(g, a, T(g, "exp2(%s)", x)); return;
    case 38: setf(g, a, T(g, "max(log2(%s),-3.402823466e38)", x)); return;
    case 39: setf(g, a, T(g, "log2(%s)", x)); return;
    case 40: setf(g, a, T(g, "clamp(1.0/%s,-3.402823466e38,3.402823466e38)", x)); return;
    case 41: setf(g, a, T(g, "rcpl(%s)", x)); return;
    case 42: case 43: setf(g, a, T(g, "1.0/%s", x)); return;
    case 44: setf(g, a, T(g, "min(inversesqrt(%s),3.402823466e38)", x)); return;
    case 45: case 46: setf(g, a, T(g, "inversesqrt(%s)", x)); return;
    case 51: setf(g, a, T(g, "sqrt(%s)", x)); return;
    case 53: setf(g, a, T(g, "sin(6.2831853071795865*%s)", x)); return;
    case 54: setf(g, a, T(g, "cos(6.2831853071795865*%s)", x)); return;
    case 55: setu(g, a, T(g, "~%s", u)); return;
    case 56: setu(g, a, T(g, "bitfieldReverse(%s)", u)); return;
    case 57: emit(g, "t0=%s;v[%u]=t0!=0u?uint(31-findMSB(t0)):~0u;\n", u, a->d); return;
    case 58: setu(g, a, T(g, "uint(findLSB(%s))", u)); return;
    case 59: emit(g, "i0=findMSB(int(%s));v[%u]=i0>=0?uint(31-i0):~0u;\n", u, a->d); return;
    case 66: emit(g, "v[%uu+s[124]]=%s;\n", a->d, u); return;
    case 67: emit(g, "v[%u]=%s[%uu+s[124]];\n", a->d, a->x[0] >= 256 ? "v" : "s", a->x[0] & 255); return;
    default: fail(g, "vector op1", i);
    }
}

static void gen_vop3(Gen* g, const Inst* i, uint32_t op, const Alu* a) {
    const char *u = U(g, a, 0), *w = U(g, a, 1), *z = U(g, a, 2), *x = F(g, a, 0), *y = F(g, a, 1), *q = F(g, a, 2);
    switch (op) {
    case 320: setf(g, a, T(g, "mull(%s,%s)+%s", x, y, q)); return;
    case 321: case 331: setf(g, a, T(g, "fma(%s,%s,%s)", x, y, q)); return;
    case 322: setu(g, a, T(g, "uint(%s*%s)+%s", S24(u), S24(w), z)); return;
    case 323: setu(g, a, T(g, "%s*%s+%s", U24(u), U24(w), z)); return;
    case 324: setf(g, a, T(g, "cube(vec3(%s,%s,%s)).w", x, y, q)); return;
    case 325: setf(g, a, T(g, "cube(vec3(%s,%s,%s)).x", x, y, q)); return;
    case 326: setf(g, a, T(g, "cube(vec3(%s,%s,%s)).y", x, y, q)); return;
    case 327: setf(g, a, T(g, "cube(vec3(%s,%s,%s)).z", x, y, q)); return;
    case 328: setu(g, a, T(g, "bfeu(%s,%s&31u,%s&31u)", u, w, z)); return;
    case 329: setu(g, a, T(g, "bfei(%s,%s&31u,%s&31u)", u, w, z)); return;
    case 330: setu(g, a, T(g, "(%s&%s)|(~%s&%s)", u, w, u, z)); return;
    case 334: setu(g, a, T(g, "shr64(uvec2(%s,%s),%s&31u).x", w, u, z)); return;
    case 335: setu(g, a, T(g, "shr64(uvec2(%s,%s),(%s&3u)*8u).x", w, u, z)); return;
    case 337: setf(g, a, T(g, "min(min(%s,%s),%s)", x, y, q)); return;
    case 338: setu(g, a, T(g, "uint(min(min(int(%s),int(%s)),int(%s)))", u, w, z)); return;
    case 339: setu(g, a, T(g, "min(min(%s,%s),%s)", u, w, z)); return;
    case 340: setf(g, a, T(g, "max(max(%s,%s),%s)", x, y, q)); return;
    case 341: setu(g, a, T(g, "uint(max(max(int(%s),int(%s)),int(%s)))", u, w, z)); return;
    case 342: setu(g, a, T(g, "max(max(%s,%s),%s)", u, w, z)); return;
    case 343: setf(g, a, T(g, "med3(%s,%s,%s)", x, y, q)); return;
    case 344: setu(g, a, T(g, "uint(med3i(int(%s),int(%s),int(%s)))", u, w, z)); return;
    case 345: setu(g, a, T(g, "med3u(%s,%s,%s)", u, w, z)); return;
    case 349: setu(g, a, T(g, "(max(%s,%s)-min(%s,%s))+%s", u, w, u, w, z)); return;
    case 353: emit(g, "t2=shl64(uvec2(%s,%s),%s);v[%u]=t2.x;v[%u]=t2.y;\n", u, src_hi(g, a->x[0], 0), w, a->d, a->d + 1); return;
    case 354: emit(g, "t2=shr64(uvec2(%s,%s),%s);v[%u]=t2.x;v[%u]=t2.y;\n", u, src_hi(g, a->x[0], 0), w, a->d, a->d + 1); return;
    case 361: case 363: setu(g, a, T(g, "%s*%s", u, w)); return;
    case 362: emit(g, "umulExtended(%s,%s,t0,t1);v[%u]=t0;\n", u, w, a->d); return;
    case 364: emit(g, "imulExtended(int(%s),int(%s),i0,i1);v[%u]=uint(i0);\n", u, w, a->d); return;
    default: fail(g, "vector op3", i);
    }
}

static void gen_vopc(Gen* g, const Inst* i, uint32_t op, const Alu* a) {
    uint32_t type = op & ~31u, c = op & 15;
    bool x = op >> 4 & 1;
    const char* e = NULL;
    if (type == 0) {
        const char *p = F(g, a, 0), *q = F(g, a, 1);
        if (c == 0 || c == 15) e = c ? "true" : "false";
        else if (c == 5) e = T(g, "(%s<%s||%s>%s)", p, q, p, q);
        else if (c < 7) e = T(g, "%s%s%s", p, kCmp[c], q);
        else if (c == 7) e = T(g, "!(isnan(%s)||isnan(%s))", p, q);
        else if (c == 8) e = T(g, "(isnan(%s)||isnan(%s))", p, q);
        else if (c == 10) e = T(g, "!(%s<%s||%s>%s)", p, q, p, q);
        else { static const uint8_t k[] = { 6, 0, 4, 3, 2, 1 }; e = T(g, "!(%s%s%s)", p, kCmp[k[c - 9]], q); }
    } else if ((type == 128 || type == 192) && c < 8) {
        const char *p = U(g, a, 0), *q = U(g, a, 1);
        if (c == 0 || c == 7) e = c ? "true" : "false";
        else if (type == 128) e = T(g, "int(%s)%sint(%s)", p, kCmp[c], q);
        else e = T(g, "%s%s%s", p, kCmp[c], q);
    } else if (type == 128 && c == 8) {
        e = T(g, "fclass(%s,%s)", U(g, a, 0), U(g, a, 1));
    } else {
        fail(g, "vector compare", i);
        return;
    }
    if (g->guard) e = T(g, "(s[126]&1u)!=0u&&(%s)", e);
    emit(g, "t0=uint(%s);s[%u]=t0;s[%u]=0u;", e, a->sd, a->sd + 1);
    if (x) emit(g, "s[126]=t0;s[127]=0u;");
    emit(g, "\n");
}

/* ---- memory ------------------------------------------------------------- */

typedef struct BufFmt { uint8_t n, bits[4], off[4]; } BufFmt;
static const BufFmt kFmt[15] = {
    [1] = { 1, { 8 }, { 0 } },
    [2] = { 1, { 16 }, { 0 } },
    [3] = { 2, { 8, 8 }, { 0, 8 } },
    [4] = { 1, { 32 }, { 0 } },
    [5] = { 2, { 16, 16 }, { 0, 16 } },
    [6] = { 3, { 11, 11, 10 }, { 0, 11, 22 } },
    [7] = { 3, { 10, 11, 11 }, { 0, 10, 21 } },
    [8] = { 4, { 2, 10, 10, 10 }, { 0, 2, 12, 22 } },
    [9] = { 4, { 10, 10, 10, 2 }, { 0, 10, 20, 30 } },
    [10] = { 4, { 8, 8, 8, 8 }, { 0, 8, 16, 24 } },
    [11] = { 2, { 32, 32 }, { 0, 32 } },
    [12] = { 4, { 16, 16, 16, 16 }, { 0, 16, 32, 48 } },
    [13] = { 3, { 32, 32, 32 }, { 0, 32, 64 } },
    [14] = { 4, { 32, 32, 32, 32 }, { 0, 32, 64, 96 } },
};

/* raw bits -> register value */
static const char* from_fmt(Gen* g, const char* e, uint32_t bits, uint32_t nfmt) {
    double um = bits < 32 ? (double)((1u << bits) - 1) : 4294967295.0;
    const char* se = bits < 32 ? T(g, "bitfieldExtract(int(%s),0,%u)", e, bits) : T(g, "int(%s)", e);
    switch (nfmt) {
    case 0: return T(g, "U(float(%s)/%.1f)", e, um);
    case 1: return T(g, "U(max(float(%s)/%.1f,-1.0))", se, (um - 1) / 2);
    case 2: return T(g, "U(float(%s))", e);
    case 3: return T(g, "U(float(%s))", se);
    case 5: return T(g, "uint(%s)", se);
    case 7:
        if (bits == 16) return T(g, "U(unpackHalf2x16(%s).x)", e);
        if (bits == 11) return T(g, "U(unpackHalf2x16((%s)<<4).x)", e);
        if (bits == 10) return T(g, "U(unpackHalf2x16((%s)<<5).x)", e);
        return e;
    default: return e;
    }
}
static const char* to_fmt(Gen* g, const char* e, uint32_t bits, uint32_t nfmt) {
    double um = bits < 32 ? (double)((1u << bits) - 1) : 4294967295.0;
    uint32_t mask = bits < 32 ? (1u << bits) - 1 : ~0u;
    switch (nfmt) {
    case 0: return T(g, "uint(roundEven(clamp(F(%s),0.0,1.0)*%.1f))", e, um);
    case 1: return T(g, "(uint(int(roundEven(clamp(F(%s),-1.0,1.0)*%.1f)))&0x%xu)", e, (um - 1) / 2, mask);
    case 7:
        if (bits == 16) return T(g, "packHalf2x16(vec2(F(%s),0.0))", e);
        if (bits == 11) return T(g, "(packHalf2x16(vec2(max(F(%s),0.0),0.0))>>4)", e);
        if (bits == 10) return T(g, "(packHalf2x16(vec2(max(F(%s),0.0),0.0))>>5)", e);
        return e;
    default: return bits < 32 ? T(g, "min(%s,0x%xu)", e, mask) : e;
    }
}

static void gen_buffer(Gen* g, const Inst* i) {
    uint32_t w0 = i->w0, w1 = i->w1, sreg = (w1 >> 16 & 31) * 4, va = w1 & 255, vd = w1 >> 8 & 255;
    bool offen = w0 >> 12 & 1, idxen = w0 >> 13 & 1, glc = w0 >> 14 & 1, typed = i->fmt == MTBUF;
    uint32_t op = i->op, dfmt, nfmt;
    if (!typed && op >= 0x70) return; /* cache invalidation */
    bool fmt_op = op < 8, store = fmt_op ? op >= 4 : op >= 24;
    int r = add_res(g, WD2_RES_BUFFER, sreg, store, false, 0);
    const uint32_t* V = g->out->res[r].desc;
    uint32_t stride = V[1] >> 16 & 0x3FFF;
    dfmt = typed ? w0 >> 19 & 15 : V[3] >> 15 & 15;
    nfmt = typed ? w0 >> 23 & 7 : V[3] >> 12 & 7;
    emit(g, "t0=%uu+%s", w0 & 0xFFF, src(g, w1 >> 24, 0));
    if (idxen) emit(g, "+%uu*v[%u]", stride, va);
    if (offen) emit(g, "+v[%u]", va + idxen);
    emit(g, ";");
    if (fmt_op) {
        uint32_t n = (op & 3) + 1;
        const BufFmt* f = &kFmt[dfmt < 15 ? dfmt : 0];
        if (!f->n) { /* unbound buffer */
            if (!store) for (uint32_t c = 0; c < n; c++) emit(g, "v[%u]=0u;", vd + c);
            emit(g, "\n");
            return;
        }
        if (!store) {
            emit(g, "t1=t0>>2;");
            for (uint32_t c = 0; c < f->n; c++) {
                const char* raw = T(g, "b%d.d[t1+%uu]", r, f->off[c] / 32u);
                if (f->bits[0] < 32 && f->n * f->bits[0] <= 16) raw = T(g, "(%s>>((t0&3u)*8u))", raw);
                if (f->bits[c] < 32) raw = T(g, "bitfieldExtract(%s,%d,%d)", raw, f->off[c] & 31, f->bits[c]);
                emit(g, "t4[%u]=%s;", c, from_fmt(g, raw, f->bits[c], nfmt));
            }
            for (uint32_t c = 0; c < n; c++) {
                uint32_t sel = V[3] >> 3 * c & 7;
                if (sel >= 4 && sel - 4 < f->n) emit(g, "v[%u]=t4[%u];", vd + c, sel - 4);
                else emit(g, "v[%u]=%s;", vd + c, sel == 1 || sel == 7 ? (nfmt == 4 || nfmt == 5 ? "1u" : "0x3f800000u") : "0u");
            }
        } else {
            emit(g, "t1=t0>>2;");
            uint32_t total = f->off[f->n - 1] + f->bits[f->n - 1];
            for (uint32_t dw = 0; dw < (total + 31) / 32; dw++) {
                emit(g, "t3=0u;");
                for (uint32_t c = 0; c < f->n && c < n; c++)
                    if (f->off[c] / 32 == dw) emit(g, "t3|=%s<<%u;", to_fmt(g, T(g, "v[%u]", vd + c), f->bits[c], nfmt), f->off[c] & 31);
                if (total >= 32) emit(g, "b%d.d[t1+%uu]=t3;", r, dw);
                else emit(g, "atomicAnd(b%d.d[t1],~(0x%xu<<((t0&3u)*8u)));atomicOr(b%d.d[t1],t3<<((t0&3u)*8u));", r, (1u << total) - 1, r);
            }
        }
        emit(g, "\n");
        return;
    }
    static const uint8_t dw[4] = { 1, 2, 4, 3 };
    if (op >= 8 && op <= 11) {
        const char* raw = T(g, "b%d.d[t0>>2]>>((t0&3u)*8u)", r);
        emit(g, op & 1 ? "v[%u]=uint(bitfieldExtract(int(%s),0,%d));\n" : "v[%u]=bitfieldExtract(%s,0,%d);\n", vd, raw, op < 10 ? 8 : 16);
    } else if (op >= 12 && op <= 15) {
        for (uint32_t c = 0; c < dw[op - 12]; c++) emit(g, "v[%u]=b%d.d[(t0>>2)+%uu];", vd + c, r, c);
        emit(g, "\n");
    } else if (op == 24 || op == 26) {
        uint32_t m = op == 24 ? 0xFF : 0xFFFF;
        emit(g, "atomicAnd(b%d.d[t0>>2],~(0x%xu<<((t0&3u)*8u)));atomicOr(b%d.d[t0>>2],(v[%u]&0x%xu)<<((t0&3u)*8u));\n", r, m, r, vd, m);
    } else if (op >= 28 && op <= 31) {
        for (uint32_t c = 0; c < dw[op - 28]; c++) emit(g, "b%d.d[(t0>>2)+%uu]=v[%u];", r, c, vd + c);
        emit(g, "\n");
    } else {
        const char* at = T(g, "b%d.d[t0>>2]", r);
        const char* e;
        switch (op) {
        case 48: e = T(g, "atomicExchange(%s,v[%u])", at, vd); break;
        case 49: e = T(g, "atomicCompSwap(%s,v[%u],v[%u])", at, vd + 1, vd); break;
        case 50: e = T(g, "atomicAdd(%s,v[%u])", at, vd); break;
        case 51: e = T(g, "atomicAdd(%s,-v[%u])", at, vd); break;
        case 54: e = T(g, "atomicMin(%s,v[%u])", at, vd); break;
        case 56: e = T(g, "atomicMax(%s,v[%u])", at, vd); break;
        case 57: e = T(g, "atomicAnd(%s,v[%u])", at, vd); break;
        case 58: e = T(g, "atomicOr(%s,v[%u])", at, vd); break;
        case 59: e = T(g, "atomicXor(%s,v[%u])", at, vd); break;
        default: fail(g, "buffer op", i); return;
        }
        if (glc) emit(g, "v[%u]=%s;\n", vd, e);
        else emit(g, "%s;\n", e);
    }
}

static void gen_ds(Gen* g, const Inst* i) {
    uint32_t w0 = i->w0, w1 = i->w1, o0 = w0 & 255, o1 = w0 >> 8 & 255, off = w0 & 0xFFFF;
    uint32_t a = w1 & 255, d0 = w1 >> 8 & 255, d1 = w1 >> 16 & 255, d = w1 >> 24;
    if (w0 >> 17 & 1) { fail(g, "GDS op", i); return; }
    if (i->op == 20) return;
    if (i->op == 53 && off >> 15 && g->in->stage == WD2_GCN_PS) { /* swizzle inside the 2x2 quad */
        g->quad = true;
        emit(g, "v[%u]=quad_swizzle(v[%u],%uu);\n", d, a, off & 255);
        return;
    }
    g->lds = true;
    const char* at = T(g, "lds[(v[%u]+%uu)>>2]", a, off);
    static const char* const f[] = { "Add", NULL, NULL, NULL, NULL, NULL, NULL, "Min", "Max", "And", "Or", "Xor" };
    uint32_t op = i->op, k = op >= 32 && op < 44 ? op - 32 : op;
    if (k < 12 && f[k]) {
        if (op >= 32) emit(g, "v[%u]=", d);
        emit(g, "atomic%s(%s,v[%u]);\n", f[k], at, d0);
        return;
    }
    switch (op) {
    case 5: case 6: { /* signed min/max through a biased compare-exchange loop */
        emit(g, "for(;;){t0=%s;t1=uint(%s(int(t0),int(v[%u])));if(t0==t1||atomicCompSwap(%s,t0,t1)==t0)break;}\n", at,
             op == 5 ? "min" : "max", d0, at);
        return;
    }
    case 13: emit(g, "%s=v[%u];\n", at, d0); return;
    case 14: emit(g, "lds[(v[%u]>>2)+%uu]=v[%u];lds[(v[%u]>>2)+%uu]=v[%u];\n", a, o0, d0, a, o1, d1); return;
    case 54: emit(g, "v[%u]=%s;\n", d, at); return;
    case 55: emit(g, "t0=v[%u]>>2;v[%u]=lds[t0+%uu];v[%u]=lds[t0+%uu];\n", a, d, o0, d + 1, o1); return;
    case 77: emit(g, "t0=(v[%u]+%uu)>>2;lds[t0]=v[%u];lds[t0+1u]=v[%u];\n", a, off, d0, d0 + 1); return;
    case 78: emit(g, "t0=v[%u]>>2;lds[t0+%uu]=v[%u];lds[t0+%uu]=v[%u];lds[t0+%uu]=v[%u];lds[t0+%uu]=v[%u];\n", a, o0 * 2, d0,
                  o0 * 2 + 1, d0 + 1, o1 * 2, d1, o1 * 2 + 1, d1 + 1); return;
    case 118: emit(g, "t0=(v[%u]+%uu)>>2;v[%u]=lds[t0];v[%u]=lds[t0+1u];\n", a, off, d, d + 1); return;
    case 119: emit(g, "t0=v[%u]>>2;v[%u]=lds[t0+%uu];v[%u]=lds[t0+%uu];v[%u]=lds[t0+%uu];v[%u]=lds[t0+%uu];\n", a, d, o0 * 2,
                   d + 1, o0 * 2 + 1, d + 2, o1 * 2, d + 3, o1 * 2 + 1); return;
    default: fail(g, "LDS op", i);
    }
}

static int image_class(const uint32_t* t) { /* 0 float, 1 uint, 2 sint */
    uint32_t n = t[1] >> 26 & 15;
    return n == 4 ? 1 : n == 5 ? 2 : 0;
}

static void gen_image(Gen* g, const Inst* i) {
    uint32_t w0 = i->w0, w1 = i->w1, dmask = w0 >> 8 & 15, op = i->op;
    uint32_t va = w1 & 255, vd = w1 >> 8 & 255, tr = (w1 >> 16 & 31) * 4, sr = (w1 >> 21 & 31) * 4;
    bool da = w0 >> 14 & 1, unrm = w0 >> 12 & 1;
    uint32_t type = tr + 3 < 128 ? g->s[tr + 3] >> 28 : 0;
    bool cube = type == 11, vol = type == 10, one = type == 8 || type == 12;
    bool arr = cube || type == 12 || type == 13 || type == 15;
    bool storage = op == 8 || op == 9 || (op >= 15 && op <= 26);
    if (op == 14) { /* get_resinfo */
        int r = add_res(g, WD2_RES_IMAGE, tr, false, arr, 0);
        const char* im = texture_name(g, r, -1);
        emit(g, "{ivec%d q=textureSize(%s,int(v[%u]));uint o[4]=uint[4](uint(q.x),uint(q.y),%s,uint(textureQueryLevels(%s)));",
             arr || vol ? 3 : 2, im, va, arr || vol ? "uint(q.z)" : "1u", im);
        for (uint32_t c = 0, n = 0; c < 4; c++) if (dmask >> c & 1) emit(g, "v[%u]=o[%u];", vd + n++, c);
        emit(g, "}\n");
        return;
    }
    if (storage || op < 2) {
        uint32_t nc = one ? 1 : vol ? 3 : 2, a = va;
        const char* x = T(g, "int(v[%u])", a);
        const char* y = one ? "0" : T(g, "int(v[%u])", a + 1);
        a += one ? 1 : 2;
        const char* z = NULL;
        if (vol) z = T(g, "int(v[%u])", a++);
        else if (arr) z = da ? T(g, "int(v[%u])", a++) : "0";
        const char* pos = z ? T(g, "ivec3(%s,%s,%s)", x, y, z) : T(g, "ivec2(%s,%s)", x, y);
        (void)nc;
        if (!storage) {
            int r = add_res(g, WD2_RES_IMAGE, tr, false, arr, 0);
            static const char* const conv[] = { "U(q[%u])", "q[%u]", "uint(q[%u])" };
            int cl = image_class(g->out->res[r].desc);
            const char* lod = op == 1 ? T(g, "int(v[%u])", a) : "0";
            emit(g, "{%svec4 q=texelFetch(%s,%s,%s);", cl == 1 ? "u" : cl == 2 ? "i" : "", texture_name(g, r, -1), pos, lod);
            for (uint32_t c = 0, n = 0; c < 4; c++)
                if (dmask >> c & 1) { emit(g, "v[%u]=", vd + n++); emit(g, conv[cl], c); emit(g, ";"); }
            emit(g, "}\n");
            return;
        }
        int mip = 0;
        const Inst* level = NULL;
        if (op == 9) { /* the level is a constant in practice */
            for (const Inst* p = i; p-- > g->inst && i - p < 64;)
                if (p->fmt == VOP1 && p->op == 1 && (p->w0 >> 17 & 255) == a) {
                    mip = (int)cpu_src(g, p->w0 & 255, p->lit);
                    level = p;
                    break;
                }
            if (mip < 0 || mip > 15) mip = 0;
        }
        int r = add_res(g, WD2_RES_STORAGE_IMAGE, tr, true, arr, mip);
        if (level && g->steps) {
            g->steps[g->step_count - 1].has_level = true;
            g->steps[g->step_count - 1].inst = *level;
        }
        const uint32_t* t = g->out->res[r].desc;
        int cl = image_class(t);
        if (op < 10) {
            /* Channel c of memory takes the value that a load would return in
             * the output selecting it. */
            uint32_t slot[4], n = 0;
            for (uint32_t c = 0; c < 4; c++) slot[c] = dmask >> c & 1 ? vd + n++ : ~0u;
            const char* e[4] = { "0u", "0u", "0u", "0u" };
            for (uint32_t c = 4; c-- > 0;) {
                uint32_t sel = t[3] >> 3 * c & 7;
                if (sel >= 4 && slot[c] != ~0u) e[sel - 4] = T(g, "v[%u]", slot[c]);
            }
            static const char* const f[] = { "vec4(F(%s),F(%s),F(%s),F(%s))", "uvec4(%s,%s,%s,%s)", "ivec4(%s,%s,%s,%s)" };
            emit(g, "imageStore(im%d,%s,", r, pos);
            emit(g, f[cl], e[0], e[1], e[2], e[3]);
            emit(g, ");\n");
        } else {
            static const char* const f[] = { "Exchange", "CompSwap", "Add", NULL, NULL, "Min", "Min", "Max", "Max", "And", "Or", "Xor" };
            if (!f[op - 15]) { fail(g, "image atomic", i); return; }
            if (op == 16) { /* data = { new value, compare } */
                const char* ty = cl == 2 ? "int" : "uint";
                if (w0 >> 13 & 1) emit(g, "v[%u]=uint(", vd);
                emit(g, "imageAtomicCompSwap(im%d,%s,%s(v[%u]),%s(v[%u]))", r, pos, ty, vd + 1, ty, vd);
                emit(g, w0 >> 13 & 1 ? ");\n" : ";\n");
                return;
            }
            if (w0 >> 13 & 1) emit(g, "v[%u]=uint(", vd);
            emit(g, "imageAtomic%s(im%d,%s,%s(v[%u]))", f[op - 15], r, pos, cl == 2 ? "int" : "uint", vd);
            emit(g, w0 >> 13 & 1 ? ");\n" : ";\n");
        }
        return;
    }
    bool gather = op >= 64 && op <= 95, getlod = op == 96;
    uint32_t k = getlod ? 0 : op & 15;
    bool off = op >> 4 & 1, cmp = k >= 8;
    k &= 7; /* 0 plain, 1 cl, 2 d, 3 d_cl, 4 l, 5 b, 6 b_cl, 7 lz */
    if (op > 96) { fail(g, "image op", i); return; }
    int r = add_res(g, WD2_RES_IMAGE, tr, false, arr, 0);
    int s = add_res(g, WD2_RES_SAMPLER, sr, false, false, 0);
    uint32_t cmp_func = g->out->res[s].desc[0] >> 12 & 7;
    int cl = image_class(g->out->res[r].desc);
    uint32_t a = va, dims = one ? 1 : vol ? 3 : 2;
    emit(g, "{");
    if (off) emit(g, "uint of=v[%u];", a++);
    if (k == 5 || k == 6) emit(g, "float bias=F(v[%u]);", a++);
    if (cmp) emit(g, "float zr=F(v[%u]);", a++);
    if (k == 2 || k == 3) {
        const char* vt = dims == 3 ? "vec3" : "vec2";
        for (int e = 0; e < 2; e++) {
            emit(g, "%s d%d=%s(F(v[%u])", vt, e, vt, a);
            for (uint32_t c = 1; c < (dims == 3 ? 3u : 2u); c++) {
                if (c < dims) emit(g, ",F(v[%u])", a + c);
                else emit(g, ",0.0");
            }
            emit(g, ");");
            a += dims;
        }
    }
    if (one) emit(g, "vec2 p=vec2(F(v[%u]),0.5);", a);
    else if (vol) emit(g, "vec3 p=vec3(F(v[%u]),F(v[%u]),F(v[%u]));", a, a + 1, a + 2);
    else if (cube) emit(g, "vec2 p=vec2(F(v[%u]),F(v[%u]))-1.0;", a, a + 1);
    else emit(g, "vec2 p=vec2(F(v[%u]),F(v[%u]));", a, a + 1);
    a += dims;
    const char* im = texture_name(g, r, s);
    const char* samp = g->in->deko ? im : T(g, "%ssampler%s%s(im%d,s%d)", cl == 1 ? "u" : cl == 2 ? "i" : "", vol ? "3D" : "2D", arr ? "Array" : "", r, s);
    const char* P = "p";
    if (arr) {
        emit(g, "float ly=%s;", da || cube ? T(g, "F(v[%u])", a++) : "0.0");
        if (cube) emit(g, "ly=mod(ly,8.0)+6.0*floor(ly/8.0);");
        P = "vec3(p,ly)";
    }
    const char* swz = vol ? "xyz" : "xy";
    if (unrm) emit(g, "p/=vec%d(textureSize(%s,0).%s);", vol ? 3 : 2, im, swz);
    if (off) emit(g, "p+=vec%d(bitfieldExtract(int(of),0,6),bitfieldExtract(int(of),8,6)%s)/vec%d(textureSize(%s,0).%s);",
                  vol ? 3 : 2, vol ? ",bitfieldExtract(int(of),16,6)" : "", vol ? 3 : 2, im, swz);
    bool ps = g->in->stage == WD2_GCN_PS;
    const char* vec = T(g, "%svec4", cl == 1 ? "u" : cl == 2 ? "i" : "");
    if (getlod) {
        emit(g, "vec4 q=vec4(%s,0.0,0.0);", ps ? T(g, "textureQueryLod(%s,p)", samp) : "0.0,0.0");
    } else if (gather) {
        uint32_t comp = dmask & 2 ? 1 : dmask & 4 ? 2 : dmask & 8 ? 3 : 0;
        emit(g, "%s q=textureGather(%s,%s,%u);", vec, samp, P, cmp ? 0 : comp);
        dmask = 15;
    } else if (k == 2 || k == 3) {
        emit(g, "%s q=textureGrad(%s,%s,d0,d1);", vec, samp, P);
    } else if (k == 4) {
        emit(g, "%s q=textureLod(%s,%s,F(v[%u]));", vec, samp, P, a);
    } else if (k == 7 || !ps) {
        emit(g, "%s q=textureLod(%s,%s,0.0);", vec, samp, P);
    } else {
        emit(g, "%s q=texture(%s,%s%s);", vec, samp, P, k == 5 || k == 6 ? ",bias" : "");
    }
    if (cmp) { /* compared after filtering: hard shadow edges, no format limits */
        static const char* const c[] = { NULL, "lessThan", "equal", "lessThanEqual", "greaterThan", "notEqual", "greaterThanEqual", NULL };
        if (c[cmp_func]) emit(g, "q=vec4(%s(vec4(zr),vec4(q)));", c[cmp_func]);
        else emit(g, "q=vec4(%s);", cmp_func ? "1.0" : "0.0");
        if (!gather) emit(g, "q=q.xxxx;");
    }
    for (uint32_t c = 0, n = 0; c < 4; c++)
        if (dmask >> c & 1) emit(g, cl == 1 ? "v[%u]=q[%u];" : cl == 2 ? "v[%u]=uint(q[%u]);" : "v[%u]=U(q[%u]);", vd + n++, c);
    emit(g, "}\n");
}

/* ---- exports and interpolation ------------------------------------------ */

static void gen_exp(Gen* g, const Inst* i) {
    uint32_t en = i->w0 & 15, tgt = i->w0 >> 4 & 63, d[4];
    bool compr = i->w0 >> 10 & 1, vm = i->w0 >> 12 & 1;
    for (int c = 0; c < 4; c++) d[c] = i->w1 >> 8 * c & 255;
    if (g->in->stage == WD2_GCN_VS) {
        const char* e[4];
        for (int c = 0; c < 4; c++) {
            if (!(en >> c & 1)) e[c] = c == 3 ? "1.0" : "0.0";
            else if (compr) e[c] = T(g, "unpackHalf2x16(v[%u]).%c", d[c / 2], c & 1 ? 'y' : 'x');
            else e[c] = T(g, "F(v[%u])", d[c]);
        }
        if (tgt == 12) { emit(g, "gl_Position=vec4(%s,%s,%s,%s);\n", e[0], e[1], e[2], e[3]); g->wrote_pos = true; }
        else if (tgt >= 32) {
            g->out->params |= 1u << (tgt - 32);
            emit(g, "p%u=vec4(%s,%s,%s,%s);\n", tgt - 32, e[0], e[1], e[2], e[3]);
        }
        return;
    }
    if (g->guard && vm) { close_guard(g); emit(g, "if((s[126]&1u)==0u)discard;\n"); }
    if (tgt == 8 && en & 1) { emit(g, "gl_FragDepth=F(v[%u]);\n", d[0]); return; }
    if (tgt > 7 || !g->in->rt_type[tgt]) return;
    uint32_t type = g->in->rt_type[tgt], fmt = g->in->col_format >> 4 * tgt & 15;
    const char* e[4] = { "0u", "0u", "0u", "0u" };
    for (int c = 0; c < 4; c++) {
        if (!(en >> c & 1)) continue;
        if (!compr) { e[c] = T(g, "v[%u]", d[c]); continue; }
        const char* p = T(g, "v[%u]", d[c / 2]);
        char ch = c & 1 ? 'y' : 'x';
        switch (fmt) {
        case 5: e[c] = T(g, "U(unpackUnorm2x16(%s).%c)", p, ch); break;
        case 6: e[c] = T(g, "U(unpackSnorm2x16(%s).%c)", p, ch); break;
        case 7: e[c] = T(g, "bitfieldExtract(%s,%d,16)", p, c & 1 ? 16 : 0); break;
        case 8: e[c] = T(g, "uint(bitfieldExtract(int(%s),%d,16))", p, c & 1 ? 16 : 0); break;
        default: e[c] = T(g, "U(unpackHalf2x16(%s).%c)", p, ch); break;
        }
    }
    static const uint8_t swap[4][4] = { { 0, 1, 2, 3 }, { 2, 1, 0, 3 }, { 3, 2, 1, 0 }, { 3, 0, 1, 2 } };
    const uint8_t* m = swap[g->in->rt_swap[tgt] & 3]; /* memory channel <- shader channel */
    static const char* const f[] = { NULL, "vec4(F(%s),F(%s),F(%s),F(%s))", "uvec4(%s,%s,%s,%s)", "ivec4(%s,%s,%s,%s)" };
    emit(g, "o%u=", tgt);
    emit(g, f[type], e[m[0]], e[m[1]], e[m[2]], e[m[3]]);
    emit(g, ";\n");
}

static void gen_interp(Gen* g, const Inst* i) {
    uint32_t w = i->w0, chan = w >> 8 & 3, attr = w >> 10 & 63, d = w >> 18 & 255;
    if (i->op == 0) return; /* p1: the result only feeds p2 */
    uint32_t cntl = g->in->ps_input_cntl[attr & 31];
    if (cntl & 0x20) {
        static const uint8_t k[4] = { 0, 8, 7, 15 };
        emit(g, "v[%u]=%s;\n", d, k[cntl >> 8 & 3] >> chan & 1 ? "0x3f800000u" : "0u");
        return;
    }
    uint32_t loc = cntl & 31;
    g->out->params |= 1u << loc;
    if (cntl >> 10 & 1) g->out->flat_params |= 1u << loc;
    emit(g, "v[%u]=U(p%u[%u]);\n", d, loc, chan);
}

/* ---- program ------------------------------------------------------------ */

/* Reads the program, following fetch shader calls. Returns the length. */
static bool scan(Gen* g) {
    uint32_t pc = 0, far = 0;
    while (g->count < MAX_INST) {
        Inst* i = &g->inst[g->count];
        if (!decode(g, g->in->code + 4ull * pc, pc, i)) { fail(g, "bad instruction", i); return false; }
        g->count++;
        pc += i->len;
        cpu_eval(g, i);
        if (i->fmt == SOPP && i->op >= 2 && i->op <= 9) {
            uint32_t t = branch_target(i);
            if (t < 0x100000 && t > far) far = t;
        }
        if (i->fmt == SOPP && i->op == 1 && pc > far) return true;
        if (i->fmt == SOP1 && i->op == 33) {
            uint64_t at = cpu_src64(g, i->w0 & 255, 0) & 0xFFFFFFFFFFFCull;
            for (;;) {
                Inst* f = &g->inst[g->count];
                if (g->count == MAX_INST || !decode(g, at, i->pc, f)) { fail(g, "bad fetch shader", i); return false; }
                if (f->fmt == SOP1 && (f->op == 32 || f->op == 33)) break;
                g->count++;
                cpu_eval(g, f);
                at = f->next;
            }
        }
    }
    return false;
}

static void initial_scalars(Gen* g) {
    memset(g->s, 0, sizeof g->s);
    memcpy(g->s, g->in->user, sizeof g->in->user);
    g->s[EXEC] = 1;
    g->scc = false;
}

static bool writes_exec(const Inst* i) {
    uint32_t w = i->w0;
    switch (i->fmt) {
    case SOP2: return (w >> 16 & 127) >= 126;
    case SOP1:
        if (i->op >= 36 && i->op <= 43) return true;
        /* s_wqm exec, exec keeps a live lane live. */
        return (w >> 16 & 127) >= 126 && !(i->op == 10 && (w & 255) == EXEC);
    case VOPC: return i->op >> 4 & 1;
    case VOP3: return i->op < 256 && ((i->op >> 4 & 1) || (w & 255) == EXEC);
    default: return false;
    }
}

static void gen_inst(Gen* g, const Inst* i) {
    uint32_t w = i->w0, w1 = i->w1;
    bool vector = i->fmt >= VOP2 && i->fmt != VOPC && !(i->fmt == VOP3 && i->op < 256);
    if (vector) open_guard(g);
    else close_guard(g);
    switch (i->fmt) {
    case SOP2: gen_sop2(g, i); break;
    case SOPK: gen_sopk(g, i); break;
    case SOP1: gen_sop1(g, i); break;
    case SOPC: gen_sopc(g, i); break;
    case SMRD: gen_smrd(g, i); break;
    case SOPP: if (i->op == 10 && g->in->stage == WD2_GCN_CS) emit(g, "barrier();\n"); break;
    case VOP2: {
        Alu a = { .d = w >> 17 & 255, .sd = VCC, .x = { w & 511, 256 + (w >> 9 & 255), VCC }, .lit = i->lit };
        if (i->op == 1) a.d = w >> 17 & 127;
        gen_vop2(g, i, i->op, &a);
        break;
    }
    case VOP1: {
        Alu a = { .d = w >> 17 & 255, .x = { w & 511, 128, 128 }, .lit = i->lit };
        gen_vop1(g, i, i->op, &a);
        break;
    }
    case VOPC: {
        Alu a = { .sd = VCC, .x = { w & 511, 256 + (w >> 9 & 255), 128 }, .lit = i->lit };
        gen_vopc(g, i, i->op, &a);
        break;
    }
    case VOP3: {
        Alu a = { .d = w & 255, .x = { w1 & 511, w1 >> 9 & 511, w1 >> 18 & 511 }, .neg = w1 >> 29, .omod = w1 >> 27 & 3 };
        bool carry = i->op >= 256 + 37 && i->op <= 256 + 42;
        if (carry) a.sd = w >> 8 & 127;
        else { a.abs = w >> 8 & 7; a.clamp = w >> 11 & 1; }
        if (i->op < 256) { a.sd = w & 255; gen_vopc(g, i, i->op, &a); }
        else if (i->op < 320) gen_vop2(g, i, i->op - 256u, &a);
        else if (i->op >= 384) gen_vop1(g, i, i->op - 384u, &a);
        else gen_vop3(g, i, i->op, &a);
        break;
    }
    case VINTRP: gen_interp(g, i); break;
    case DS: gen_ds(g, i); break;
    case MUBUF: case MTBUF: gen_buffer(g, i); break;
    case MIMG: gen_image(g, i); break;
    case EXP: gen_exp(g, i); break;
    }
}

static const char kPrelude[] =
    "#define F uintBitsToFloat\n#define U floatBitsToUint\n"
        "float mull(float a,float b){return a==0.0||b==0.0?0.0:a*b;}\n"
    "float rcpl(float a){return a==0.0?0.0:1.0/a;}\n"
    "uint f2u(float a){return a>=4294967040.0?0xffffffffu:a>0.0?uint(a):0u;}\n"
    "uint f2i(float a){return a>=2147483520.0?0x7fffffffu:a<=-2147483648.0?0x80000000u:a==a?uint(int(a)):0u;}\n"
    "float med3(float a,float b,float c){return max(min(a,b),min(max(a,b),c));}\n"
    "int med3i(int a,int b,int c){return max(min(a,b),min(max(a,b),c));}\n"
    "uint med3u(uint a,uint b,uint c){return max(min(a,b),min(max(a,b),c));}\n"
    "uint bfeu(uint a,uint o,uint n){return n==0u?0u:n+o>=32u?a>>o:bitfieldExtract(a,int(o),int(n));}\n"
    "uint bfei(uint a,uint o,uint n){return n==0u?0u:n+o>=32u?uint(int(a)>>o):uint(bitfieldExtract(int(a),int(o),int(n)));}\n"
    "uvec2 shl64(uvec2 a,uint n){n&=63u;return n==0u?a:n>=32u?uvec2(0u,a.x<<(n-32u)):uvec2(a.x<<n,(a.y<<n)|(a.x>>(32u-n)));}\n"
    "uvec2 shr64(uvec2 a,uint n){n&=63u;return n==0u?a:n>=32u?uvec2(a.y>>(n-32u),0u):uvec2((a.x>>n)|(a.y<<(32u-n)),a.y>>n);}\n"
    "bool fclass(uint a,uint m){uint e=(a>>23)&255u,f=a&0x7fffffu;bool n=(a>>31)!=0u;uint b=e==255u?(f!=0u?1u:(n?2u:9u)):"
    "e==0u?(f==0u?(n?5u:6u):(n?4u:7u)):(n?3u:8u);return (m>>b&1u)!=0u||(b==1u&&(m&1u)!=0u);}\n"
    /* sc, tc, 2 * |major axis|, face */
    "vec4 cube(vec3 d){vec3 a=abs(d);if(a.z>=a.x&&a.z>=a.y)return vec4(d.z<0.0?-d.x:d.x,-d.y,2.0*d.z,d.z<0.0?5.0:4.0);"
    "if(a.y>=a.x)return vec4(d.x,d.y<0.0?-d.z:d.z,2.0*d.y,d.y<0.0?3.0:2.0);"
    "return vec4(d.x<0.0?d.z:-d.z,-d.y,2.0*d.x,d.x<0.0?1.0:0.0);}\n";

/* Turns s[N] and v[N] into plain variables s_N and v_N, which drivers optimise
 * far better, and declares them. Relative addressing (v[N+s[124]]) needs the
 * arrays, so such programs keep them. Returns the declarations. */
static char* name_registers(char* body) {
    bool used[2][512] = { { false } }, dynamic = false;
    for (int pass = 0; pass < 2 && !dynamic; pass++) {
        char* w = body;
        for (char* p = body; *p;) {
            bool start = p == body || !(p[-1] == '_' || p[-1] == ']' || (p[-1] >= '0' && p[-1] <= '9') || (p[-1] >= 'a' && p[-1] <= 'z') ||
                                        (p[-1] >= 'A' && p[-1] <= 'Z'));
            if (start && (*p == 's' || *p == 'v') && p[1] == '[') {
                char* e;
                unsigned long n = strtoul(p + 2, &e, 10);
                if (e == p + 2 || *e != ']' || n > 511) { dynamic = true; break; }
                if (pass) {
                    /* "_N" never needs more room than "[N]"; w trails p, so the
                     * character before p must be looked at first (done above). */
                    used[*p == 'v'][n] = true;
                    char c = *p;
                    size_t digits = (size_t)(e - (p + 2));
                    *w++ = c;
                    *w++ = '_';
                    memmove(w, p + 2, digits);
                    w += digits;
                    *w++ = ' '; /* keeps the length, so p[-1] stays valid */
                    p = e + 1;
                    continue;
                }
            }
            if (pass) *w = *p;
            w++;
            p++;
        }
        if (pass) *w = 0;
    }
    char* d = malloc(16384);
    if (!d) return NULL;
    size_t n = (size_t)sprintf(d, "bool scc=false;uint t0=0u,t1=0u,t3=0u;uvec2 t2=uvec2(0u);uvec4 t4=uvec4(0u);int i0=0,i1=0;\n");
    if (dynamic) sprintf(d + n, "uint s[128];uint v[260];\n");
    else for (int k = 0; k < 2; k++) for (int r = 0; r < 512; r++)
        if (used[k][r]) n += (size_t)sprintf(d + n, "uint %c_%d=0u;", k ? 'v' : 's', r);
    return d;
}

static void gen_header(Gen* g, const char* body) {
    const Wd2GcnInput* in = g->in;
    Wd2GcnOutput* o = g->out;
    uint32_t b = in->binding_base;
    bool deko = in->deko;
    emit(g, "#version 460\n%s", deko ? "" : "#extension GL_EXT_samplerless_texture_functions:require\n");
    if (in->stage == WD2_GCN_CS) {
        emit(g, "layout(local_size_x=%u,local_size_y=%u,local_size_z=%u)in;\n", in->threads[0], in->threads[1], in->threads[2]);
        uint32_t lds = (in->rsrc2 >> 15 & 511) * 128;
        if (g->lds) emit(g, "shared uint lds[%u];\n", lds ? lds : 8192);
    }
    for (uint32_t k = 0; k < 32; k++) {
        if (!(o->params >> k & 1)) continue;
        if (in->stage == WD2_GCN_VS) emit(g, "layout(location=%u)out vec4 p%u;\n", k, k);
        else emit(g, "layout(location=%u)%s in vec4 p%u;\n", k, o->flat_params >> k & 1 ? "flat" : "", k);
    }
    if (in->stage == WD2_GCN_PS)
        for (uint32_t k = 0; k < 8; k++) {
            static const char* const t[] = { "", "", "u", "i" };
            if (in->rt_type[k]) emit(g, "layout(location=%u)out %svec4 o%u;\n", k, t[in->rt_type[k]], k);
        }
    static const char* const cl[] = { "", "u", "i" };
    uint32_t slots[4] = { 0 };
    if (deko) emit(g, "layout(std140,binding=0)uniform K{uvec4 kv[%u];};\n", (o->const_count + 3) / 4 + 1);
    else emit(g, "layout(std430,binding=%u)readonly buffer K{uint k[];};\n", b);
    for (uint32_t k = 0; k < o->tex_count; k++) {
        const Wd2GcnRes* e = &o->res[o->tex[k].image];
        emit(g, "layout(binding=%u)uniform %ssampler%s tx%u;\n", k, cl[image_class(e->desc)],
             e->desc[3] >> 28 == 10 ? "3D" : e->array_view ? "2DArray" : "2D", k);
    }
    for (uint32_t r = 0; r < o->res_count; r++) {
        Wd2GcnRes* e = &o->res[r];
        uint32_t at = b + 1 + r;
        if (deko) {
            if (e->kind == WD2_RES_IMAGE || e->kind == WD2_RES_SAMPLER) continue;
            at = e->slot = slots[e->kind]++;
            if (at >= (e->kind == WD2_RES_BUFFER ? 16u : 8u)) snprintf(o->error, sizeof o->error, "too many %s", e->kind == WD2_RES_BUFFER ? "buffers" : "storage images");
        }
        bool vol = e->desc[3] >> 28 == 10;
        const char* dim = vol ? "3D" : e->array_view ? "2DArray" : "2D";
        if (e->kind == WD2_RES_BUFFER)
            emit(g, "layout(std430,binding=%u)%s buffer B%u{uint d[];}b%u;\n", at, e->written ? "" : "readonly", r, r);
        else if (e->kind == WD2_RES_SAMPLER) emit(g, "layout(binding=%u)uniform sampler s%u;\n", at, r);
        else if (e->kind == WD2_RES_IMAGE)
            emit(g, "layout(binding=%u)uniform %stexture%s im%u;\n", at, cl[image_class(e->desc)], dim, r);
        else {
            char atomic[24];
            snprintf(atomic, sizeof atomic, "(im%u,", r);
            const char* p = body;
            bool is_atomic = false;
            while ((p = strstr(p, "imageAtomic"))) {
                const char* q = strchr(p, '(');
                if (q && !strncmp(q, atomic, strlen(atomic))) { is_atomic = true; break; }
                p += 11;
            }
            int c = image_class(e->desc);
            if (is_atomic) emit(g, "layout(binding=%u,%s)uniform %simage%s im%u;\n", at, c == 2 ? "r32i" : "r32ui", c == 2 ? "i" : "u", dim, r);
            else emit(g, "layout(binding=%u)writeonly uniform %simage%s im%u;\n", at, cl[c], dim, r);
        }
    }
    emit(g, "%s", kPrelude);
    /* The other pixels of the quad through derivatives: exact for 16-bit halves. */
    if (g->quad) emit(g,
        "uint quad_swizzle(uint v,uint sel){"
        "uvec2 at=uvec2(gl_FragCoord.xy)&1u;vec2 p=vec2(at),f=vec2(v&0xffffu,v>>16);"
        "vec2 dx=dFdxFine(f),l=f-p.x*dx,r=l+dx,ly=dFdyFine(l),ry=dFdyFine(r);"
        "uint lane=(sel>>(2u*(at.x|at.y<<1)))&3u;"
        "vec2 o=(lane&1u)==0u?l+((lane>>1)==0u?-p.y:1.0-p.y)*ly:r+((lane>>1)==0u?-p.y:1.0-p.y)*ry;"
        "uvec2 u=uvec2(o+0.5);return u.x|u.y<<16;}\n");
}

static void gen_entry(Gen* g) {
    const Wd2GcnInput* in = g->in;
    emit(g, "void main(){\n");
    for (uint32_t k = 0; k < 16; k++) emit(g, "s[%u]=%s;", k, konst(g, k));
    emit(g, "s[126]=1u;s[127]=0u;s[106]=0u;s[107]=0u;s[124]=0u;\n");
    uint32_t n = in->rsrc2 >> 1 & 31;
    if (in->stage == WD2_GCN_CS) {
        static const char x[] = "xyz";
        for (int c = 0; c < 3; c++) if (in->rsrc2 >> (7 + c) & 1) emit(g, "s[%u]=gl_WorkGroupID.%c;", n++, x[c]);
        for (uint32_t c = 0; c <= (in->rsrc2 >> 11 & 3) && c < 3; c++) emit(g, "v[%u]=gl_LocalInvocationID.%c;", c, x[c]);
        emit(g, "\n");
    } else if (in->stage == WD2_GCN_VS) {
        emit(g, "gl_PointSize=1.0;v[0]=uint(%s);v[1]=v[2]=v[3]=%s;\n", in->deko ? "gl_VertexID" : "gl_VertexIndex",
             in->deko ? "uint(gl_InstanceID)+kv[kv.length()-1].x" : "uint(gl_InstanceIndex)");
    } else {
        static const uint8_t size[16] = { 2, 2, 2, 3, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
        static const char* const val[16] = { [8] = "U(gl_FragCoord.x)", [9] = "U(gl_FragCoord.y)", [10] = "U(gl_FragCoord.z)",
            [11] = "U(1.0/gl_FragCoord.w)", [12] = "(gl_FrontFacing?0xffffffffu:0u)", [13] = "0u", [14] = "1u",
            [15] = "(uint(gl_FragCoord.x)|(uint(gl_FragCoord.y)<<16))" };
        for (uint32_t k = 0, r = 0; k < 16; k++) {
            if (!(in->ps_addr >> k & 1)) continue;
            if (val[k]) emit(g, "v[%u]=%s;", r, val[k]);
            r += size[k];
        }
        emit(g, "\n");
    }
}

static bool is_branch(const Inst* i) { return i->fmt == SOPP && i->op >= 2 && i->op <= 9 && i->op != 3; }
/* Condition under which a branch is taken. */
static const char* const kTaken[] = { NULL, NULL, "true", NULL, "!scc", "scc", "(s[106]&1u)==0u", "(s[106]&1u)!=0u",
                                      "(s[126]&1u)==0u", "(s[126]&1u)!=0u" };

static void record_eval(Gen* g, uint32_t k) {
    const Inst* i = &g->inst[k];
    if (!g->steps || (i->fmt != SOP2 && i->fmt != SOP1 && i->fmt != SOPK && i->fmt != SOPC && i->fmt != SMRD)) return;
    if (i->fmt == SOP1 && i->op == 33) { /* its instructions follow and share the pc */
        uint32_t n = 0, words = 0;
        while (k + 1 + n < g->count && g->inst[k + 1 + n].pc == i->pc) words += g->inst[k + 1 + n++].len;
        Step* s = step(g);
        s->what = STEP_FETCH;
        s->inst = *i;
        s->words = malloc(4ull * words + 4);
        if (!s->words) { snprintf(g->out->error, sizeof g->out->error, "no memory"); return; }
        for (uint32_t j = 0; j < n; j++) {
            const Inst* f = &g->inst[k + 1 + j];
            s->words[s->count++] = f->w0;
            if (f->len == 2) s->words[s->count++] = f->fmt == VOP3 || f->fmt == DS || f->fmt == MUBUF || f->fmt == MTBUF || f->fmt == MIMG || f->fmt == EXP ? f->w1 : f->lit;
        }
        return;
    }
    Step* s = step(g);
    s->what = STEP_EVAL;
    s->inst = *i;
}

/* Emits properly nested control flow as if/else and loops. With `dry` set it
 * only reports whether the program has that shape. */
static bool gen_structured(Gen* g, bool dry) {
    struct { uint32_t end; bool loop; } st[64];
    int n = 0;
    if (!dry) emit(g, "int gas=0;\n");
    for (uint32_t k = 0; k < g->count; k++) {
        const Inst* i = &g->inst[k];
        if (!k || g->inst[k - 1].pc != i->pc) {
            while (n && st[n - 1].end == i->pc) { n--; if (!dry) { close_guard(g); emit(g, "}\n"); } }
            for (int d = 0; d < n; d++) if (st[d].end <= i->pc) return false;
            /* Loops starting here, outermost first. */
            for (uint32_t j = g->count; j-- > k;) {
                const Inst* b = &g->inst[j];
                if (!is_branch(b) || branch_target(b) != i->pc || b->pc < i->pc) continue;
                if (n == 64 || (n && b->pc + 1 > st[n - 1].end)) return false;
                st[n].end = b->pc + 1;
                st[n++].loop = true;
                if (!dry) { close_guard(g); emit(g, "for(;gas<65536;gas++){\n"); }
            }
        }
        if (is_branch(i)) {
            uint32_t to = branch_target(i), next = i->pc + 1;
            if (!dry) close_guard(g);
            if (to <= i->pc) {
                if (!n || !st[n - 1].loop || st[n - 1].end != next) return false;
                if (!dry && i->op != 2) emit(g, "if(!(%s))break;\n", kTaken[i->op]);
                continue;
            }
            int loop = n - 1;
            while (loop >= 0 && !st[loop].loop) loop--;
            if (loop >= 0 && st[loop].end == to) {
                if (!dry) emit(g, "if(%s)break;\n", kTaken[i->op]);
                continue;
            }
            if (i->op == 2) {
                if (to == next) continue;
                /* A jump over the other half, at the end of the first one. */
                if (!n || st[n - 1].loop || st[n - 1].end != next || (n > 1 && to > st[n - 2].end)) return false;
                st[n - 1].end = to;
                if (!dry) emit(g, "}else{\n");
                continue;
            }
            if (n == 64 || (n && to > st[n - 1].end)) return false;
            st[n].end = to;
            st[n++].loop = false;
            if (!dry) emit(g, "if(!(%s)){\n", kTaken[i->op]);
            continue;
        }
        if (dry) continue;
        if (i->fmt == SOPP && i->op == 1) {
            close_guard(g);
            if (k + 1 < g->count) emit(g, "return;\n");
        } else {
            gen_inst(g, i);
        }
        record_eval(g, k);
        cpu_eval(g, i);
    }
    return n == 0;
}

/* Any other control flow: one switch case per basic block. */
static void gen_machine(Gen* g) {
    uint8_t* leader = calloc(MAX_INST * 2 + 4, 1);
    if (!leader) return;
    for (uint32_t k = 0; k < g->count; k++) {
        const Inst* i = &g->inst[k];
        if (!is_branch(i)) continue;
        uint32_t t = branch_target(i);
        if (t < MAX_INST * 2) leader[t] = 1;
        leader[i->pc + 1] = 1;
    }
    emit(g, "uint pc=0u;for(int gas=0;gas<65536;gas++){switch(pc){case 0u:\n");
    for (uint32_t k = 0; k < g->count; k++) {
        const Inst* i = &g->inst[k];
        if (i->pc && leader[i->pc] && (!k || g->inst[k - 1].pc != i->pc)) {
            close_guard(g);
            emit(g, "case %uu:\n", i->pc);
        }
        if (is_branch(i)) {
            close_guard(g);
            emit(g, "if(%s){pc=%uu;continue;}\n", kTaken[i->op], branch_target(i));
        } else if (i->fmt == SOPP && i->op == 1) {
            close_guard(g);
            emit(g, "return;\n");
        } else {
            gen_inst(g, i);
        }
        record_eval(g, k);
        cpu_eval(g, i);
    }
    close_guard(g);
    emit(g, "return;}}\n");
    free(leader);
}

typedef struct Memo {
    struct Memo* next;
    Wd2GcnInput in;       /* without user data */
    uint32_t *code, code_count, step_count, res_count;
    Step* steps;
    char* glsl;
    uint64_t hash;
    uint32_t params, flat_params, tex_count, slots[WD2_GCN_MAX_RES];
    int16_t tex[WD2_GCN_MAX_TEX][2];
} Memo;

static bool translate(const Wd2GcnInput* in, Wd2GcnOutput* out, Memo* memo) {
    memset(out, 0, sizeof *out);
    Gen* g = calloc(1, sizeof *g);
    if (!g) return false;
    g->in = in;
    g->out = out;
    g->cap = 1 << 16;
    g->text = malloc(g->cap);
    g->inst = calloc(MAX_INST + 1, sizeof *g->inst);
    initial_scalars(g);
    if (!g->text || !g->inst || !scan(g)) {
        free(g->text); free(g->inst); free(g);
        if (!out->error[0]) snprintf(out->error, sizeof out->error, "program too long");
        return false;
    }
    memcpy(out->consts, in->user, sizeof in->user);
    out->const_count = 16;

    for (uint32_t k = 0; k < g->count; k++) if (writes_exec(&g->inst[k])) g->guard = true;
    gen_entry(g);
    bool nested = gen_structured(g, true);
    initial_scalars(g);
    if (memo) g->steps = malloc((g->step_cap = 256) * sizeof *g->steps);
    if (nested) gen_structured(g, false);
    else gen_machine(g);
    close_guard(g);
    emit(g, "}\n");

    char* body = g->text;
    g->text = malloc(g->cap = g->len + (1 << 16));
    g->len = 0;
    if (g->text) {
        char* decl = name_registers(body);
        gen_header(g, body);
        /* gl clip space: remap z once all exports are done */
        if (in->stage == WD2_GCN_VS && in->gl_clip_space) {
            char* m = strstr(body, "void main(){");
            emit(g, "void vs_body();\nvoid main(){vs_body();gl_Position.z=(gl_Position.z+gl_Position.w)*0.5;}\nvoid vs_body(){%s%s",
                 decl ? decl : "", m + strlen("void main(){"));
        } else {
            emit(g, "void main(){%s%s", decl ? decl : "", body + strlen("void main(){"));
        }
        free(decl);
    }
    free(body);
    out->glsl = g->text;
    if (memo) {
        const Inst* e = &g->inst[g->count - 1];
        memo->steps = g->steps;
        memo->step_count = g->step_count;
        memo->code_count = e->pc + e->len;
    }
    free(g->inst);
    free(g);
    return out->glsl && !out->error[0];
}

bool wd2_gcn_translate(const Wd2GcnInput* in, Wd2GcnOutput* out) {
    const bool ok = translate(in, out, NULL);
    out->hash = ok ? wd2_gcn_hash(out->glsl, in->stage) : 0;
    return ok;
}

/* Repeats the evaluation of an earlier translation with other user data.
 * Returns false if the text would be different. */
static bool replay(const Memo* m, const Wd2GcnInput* in, Wd2GcnOutput* out) {
    static Gen g; /* only the scalar part is used */
    static uint32_t words[MAX_INST * 2];
    if (m->code_count > MAX_INST * 2 || !in->read(in->code, words, 4 * m->code_count) || memcmp(words, m->code, 4ull * m->code_count)) return false;
    g.in = in;
    g.out = out;
    g.load_consts = true;
    initial_scalars(&g);
    memcpy(out->consts, in->user, sizeof in->user);
    out->const_count = 16;
    out->res_count = 0;
    out->error[0] = 0;
    for (uint32_t k = 0; k < m->step_count; k++) {
        const Step* s = &m->steps[k];
        if (s->what == STEP_EVAL) {
            cpu_eval(&g, &s->inst);
        } else if (s->what == STEP_FETCH) {
            const uint64_t at = cpu_src64(&g, s->inst.w0 & 255, 0) & 0xFFFFFFFFFFFCull;
            if (!in->read(at, words, 4 * s->count) || memcmp(words, s->words, 4ull * s->count)) return false;
        } else {
            int mip = s->has_level ? (int)cpu_src(&g, s->inst.w0 & 255, s->inst.lit) : 0;
            if (mip < 0 || mip > 15) mip = 0;
            uint32_t f[2];
            if (find_res(&g, s->kind, s->sreg, s->written, s->array, mip) != s->index) return false;
            res_facts(&out->res[s->index], f);
            if (f[0] != s->facts[0] || f[1] != s->facts[1]) return false;
        }
    }
    if (out->res_count != m->res_count) return false;
    for (uint32_t k = 0; k < m->res_count; k++) out->res[k].slot = m->slots[k];
    for (uint32_t k = 0; k < m->tex_count; k++) { out->tex[k].image = m->tex[k][0]; out->tex[k].sampler = m->tex[k][1]; }
    out->tex_count = m->tex_count;
    out->params = m->params;
    out->flat_params = m->flat_params;
    out->glsl = m->glsl;
    out->hash = m->hash;
    return true;
}

bool wd2_gcn_translate_cached(const Wd2GcnInput* in, Wd2GcnOutput* out) {
    enum { SLOTS = 4096 };
    static Memo* table[SLOTS];
    Wd2GcnInput key;
    memset(&key, 0, sizeof key); /* compared as bytes */
    key.stage = in->stage;
    key.code = in->code;
    key.rsrc2 = in->rsrc2;
    memcpy(key.threads, in->threads, sizeof key.threads);
    key.ps_ena = in->ps_ena;
    key.ps_addr = in->ps_addr;
    memcpy(key.ps_input_cntl, in->ps_input_cntl, sizeof key.ps_input_cntl);
    key.col_format = in->col_format;
    memcpy(key.rt_type, in->rt_type, sizeof key.rt_type);
    memcpy(key.rt_swap, in->rt_swap, sizeof key.rt_swap);
    key.gl_clip_space = in->gl_clip_space;
    key.binding_base = in->binding_base;
    key.deko = in->deko;
    Memo** head = &table[(in->code >> 8 ^ in->code >> 20 ^ (uint64_t)in->stage << 9) % SLOTS];
    for (Memo **link = head, *m; (m = *link); link = &m->next) {
        if (memcmp(&m->in, &key, sizeof key) || !replay(m, in, out)) continue;
        *link = m->next; /* most recent first */
        m->next = *head;
        *head = m;
        return true;
    }
    Memo* m = calloc(1, sizeof *m);
    if (!m) return false;
    const bool ok = translate(in, out, m);
    m->code = malloc(4ull * m->code_count + 4);
    if (!ok || !m->steps || !m->code || !in->read(in->code, m->code, 4 * m->code_count)) {
        for (uint32_t k = 0; k < m->step_count; k++) free(m->steps[k].words);
        free(m->steps);
        free(m->code);
        free(m);
        free(out->glsl);
        out->glsl = NULL;
        return false;
    }
    memcpy(&m->in, &key, sizeof key);
    m->glsl = out->glsl;
    m->hash = out->hash = wd2_gcn_hash(out->glsl, in->stage);
    m->params = out->params;
    m->flat_params = out->flat_params;
    m->res_count = out->res_count;
    m->tex_count = out->tex_count;
    for (uint32_t k = 0; k < m->res_count; k++) m->slots[k] = out->res[k].slot;
    for (uint32_t k = 0; k < m->tex_count; k++) { m->tex[k][0] = out->tex[k].image; m->tex[k][1] = out->tex[k].sampler; }
    m->next = *head;
    *head = m;
    return true;
}

char* wd2_gcn_rect_shader(uint32_t params, uint32_t flat) {
    enum { ROOM = 1 << 15 };
    char* t = malloc(ROOM);
    size_t n = 0;
    if (!t) return NULL;
#define P(...) n += (size_t)snprintf(t + n, ROOM - n, __VA_ARGS__)
    P("#version 460\nlayout(triangles)in;layout(triangle_strip,max_vertices=4)out;\n");
    for (uint32_t i = 0; i < 32; i++) if (params >> i & 1)
        P("layout(location=%u)in vec4 i%u[];layout(location=%u)%s out vec4 o%u;\n", i, i, i, flat >> i & 1 ? "flat" : "", i);
    /* The corner opposite to the new one has the right angle. */
    P("void v(vec3 m){gl_Position=m.x*gl_in[0].gl_Position+m.y*gl_in[1].gl_Position+m.z*gl_in[2].gl_Position;\n");
    for (uint32_t i = 0; i < 32; i++) if (params >> i & 1) {
        if (flat >> i & 1) P("o%u=i%u[0];", i, i);
        else P("o%u=m.x*i%u[0]+m.y*i%u[1]+m.z*i%u[2];", i, i, i, i);
    }
    P("EmitVertex();}\nvoid main(){\n"
      "vec2 a=gl_in[0].gl_Position.xy/gl_in[0].gl_Position.w,b=gl_in[1].gl_Position.xy/gl_in[1].gl_Position.w,c=gl_in[2].gl_Position.xy/gl_in[2].gl_Position.w;\n"
      "float da=abs(dot(b-a,c-a)),db=abs(dot(a-b,c-b)),dc=abs(dot(a-c,b-c));\n"
      "vec3 k=da<=db&&da<=dc?vec3(1,0,0):db<=dc?vec3(0,1,0):vec3(0,0,1);\n"
      "vec3 x=k.x>0.0?vec3(0,1,0):vec3(1,0,0),y=k.z>0.0?vec3(0,1,0):vec3(0,0,1);\n"
      "v(x);v(k);v(x+y-k);v(y);}\n");
#undef P
    return t;
}

uint64_t wd2_gcn_hash(const char* p, uint32_t kind) {
    size_t n = strlen(p);
    uint64_t h = kind + 1, v;
    for (; n >= 8; n -= 8, p += 8) { memcpy(&v, p, 8); h = (h ^ v) * 0x9E3779B97F4A7C15ull; h ^= h >> 32; }
    for (; n; n--, p++) h = (h ^ (uint8_t)*p) * 0x100000001B3ull;
    return h;
}
