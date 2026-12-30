#include "wd2_libc_data.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ios_base of the console's library, as used by the game's own stream code. */
enum { IOS_STATE = 0x10, IOS_FLAGS = 0x18, IOS_PRECISION = 0x1C, IOS_WIDTH = 0x20 };
enum { F_LEFT = 0x2, F_INTERNAL = 0x8, F_ADJUST = 0xE, F_OCT = 0x20, F_HEX = 0x40, F_BASE = 0x70,
       F_SHOWBASE = 0x80, F_SHOWPOINT = 0x100, F_UPPER = 0x200, F_SHOWPOS = 0x400,
       F_SCIENTIFIC = 0x800, F_FIXED = 0x1000 };
enum { EOFBIT = 1, FAILBIT = 2, BADBIT = 4 };
/* streambuf vtable */
enum { SB_OVERFLOW = 0x20, SB_UNDERFLOW = 0x38, SB_UFLOW = 0x40 };

static const char* const k_method_nid[WD2_FACET_METHODS] = {
    [WD2_FACET_NOP] = "NLwJ3q+64bY",            /* std::nothrow */
    [WD2_FACET_PUT_INT] = "Cv+zC4EjGMA",        /* ctype<char>::id */
    [WD2_FACET_PUT_UINT] = "H4fcpQOpc08",       /* locale::id::_Id_cnt */
    [WD2_FACET_PUT_DOUBLE] = "Qoo175Ig+-k",     /* the classic locale */
    [WD2_FACET_GET_INT] = "wiR+rIcbnlc",        /* start of file position */
    [WD2_FACET_GET_UINT32] = "FQ9NFbBHb5Y",     /* _BADOFF */
    [WD2_FACET_GET_UINT64] = "yLE5H3058Ao",     /* vtable of ios_base::failure */
    [WD2_FACET_MISSING] = "-L+-8F0+gBc",        /* vtable of runtime_error */
};
const char* wd2_libc_data_method_nid(Wd2FacetMethod m) { return k_method_nid[m]; }

/* std::locale::_Locimp */
typedef struct Locimp {
    uint64_t vptr;
    uint64_t refs;
    uint64_t facets;
    uint64_t count;
    uint32_t categories;
    uint8_t transparent;
    uint64_t name;
} Locimp;

enum { OBJECTS = 64, OBJECT_QWORDS = 64, VTABLE = 32 };
static struct { char nid[16]; } g_known[OBJECTS];
static uint64_t g_object[OBJECTS][OBJECT_QWORDS] __attribute__((aligned(16)));
static unsigned g_objects;
static uint64_t g_nop_vtable[VTABLE], g_zero[VTABLE];
static Locimp g_locimp;
static Wd2StreamCall2 g_call2;

void wd2_libc_data_set_guest_call2(Wd2StreamCall2 fn) { g_call2 = fn; }
uint64_t wd2_libc_global_locale(void) { return (uint64_t)(uintptr_t)&g_locimp; }

static uint64_t* object(const char* nid) {
    for (unsigned i = 0; i < g_objects; i++)
        if (!strcmp(g_known[i].nid, nid)) return g_object[i];
    if (g_objects == OBJECTS) return NULL;
    snprintf(g_known[g_objects].nid, sizeof g_known[0].nid, "%s", nid);
    return g_object[g_objects++];
}

uint64_t wd2_libc_data_address(const char* nid) {
    uint64_t* o = object(nid);
    return (uint64_t)(uintptr_t)(o ? o : g_zero);
}

/* An object `_ZTV...`: offset to top, type info, then the methods. */
static uint64_t* vtable(const char* nid, const uint64_t* method, Wd2FacetMethod rest) {
    uint64_t* v = object(nid);
    for (int i = 0; i < VTABLE; i++) v[2 + i] = method[i < 4 ? WD2_FACET_NOP : rest];
    return v + 2;
}

void wd2_libc_data_init(const uint64_t method[WD2_FACET_METHODS]) {
    memset(g_known, 0, sizeof g_known);
    memset(g_object, 0, sizeof g_object);
    memset(g_zero, 0, sizeof g_zero);
    g_objects = 0;
    for (int i = 0; i < VTABLE; i++) g_nop_vtable[i] = method[WD2_FACET_NOP];

    /* No facets of its own: the game then builds and caches each one it uses. */
    g_locimp = (Locimp){ .vptr = (uint64_t)(uintptr_t)g_nop_vtable, .refs = 1,
                         .categories = 0x3F, .name = (uint64_t)(uintptr_t)"C" };
    *object("Qoo175Ig+-k") = wd2_libc_global_locale();
    *object("FQ9NFbBHb5Y") = ~0ull;
    *object("diSRws0Ppxg") = (uint64_t)(uintptr_t)g_zero;      /* pointer to an empty table */

    vtable("yLE5H3058Ao", method, WD2_FACET_NOP);
    vtable("-L+-8F0+gBc", method, WD2_FACET_NOP);
    vtable("Bq8m04PN1zw", method, WD2_FACET_NOP);              /* system_error */

    /* Order of the overloads: bool, long, unsigned long, long long, unsigned
     * long long, double, long double, const void*. */
    uint64_t* put = vtable("1kZFcktOm+s", method, WD2_FACET_MISSING);
    put[5] = put[7] = method[WD2_FACET_PUT_INT];
    put[6] = put[8] = method[WD2_FACET_PUT_UINT];
    put[9] = method[WD2_FACET_PUT_DOUBLE];
    /* bool, unsigned short, unsigned, long, unsigned long, long long, ... */
    uint64_t* get = vtable("KfcTPbeaOqg", method, WD2_FACET_MISSING);
    get[5] = method[WD2_FACET_GET_INT];
    get[6] = method[WD2_FACET_GET_UINT32];
    get[7] = get[8] = get[9] = get[10] = method[WD2_FACET_GET_UINT64];

    /* std::cout: a stream without a buffer whose state is bad, so output does nothing. */
    uint64_t* cout = object("5PfqUBaQf4g");
    static uint64_t cout_vtable[4 + VTABLE];
    cout_vtable[1] = 0x10;                                     /* where ios_base starts */
    for (int i = 0; i < VTABLE; i++) cout_vtable[4 + i] = method[WD2_FACET_NOP];
    cout[0] = cout[2] = (uint64_t)(uintptr_t)&cout_vtable[4];
    ((uint32_t*)cout)[(0x10 + IOS_STATE) / 4] = BADBIT;
    cout[(0x10 + 0x38) / 8] = (uint64_t)(uintptr_t)object("Qoo175Ig+-k");
}

/* ------------------------------- _Locksyslock ------------------------------- */

static __thread char t_me;
static char* g_lock_owner;
static unsigned g_lock_depth;
void wd2_libc_syslock(void) {
    if (__atomic_load_n(&g_lock_owner, __ATOMIC_RELAXED) == &t_me) { g_lock_depth++; return; }
    for (char* free_ = NULL; !__atomic_compare_exchange_n(&g_lock_owner, &free_, &t_me, false,
                                                          __ATOMIC_ACQUIRE, __ATOMIC_RELAXED); free_ = NULL)
        usleep(50);
    g_lock_depth = 1;
}
void wd2_libc_sysunlock(void) {
    if (__atomic_load_n(&g_lock_owner, __ATOMIC_RELAXED) != &t_me || --g_lock_depth) return;
    __atomic_store_n(&g_lock_owner, NULL, __ATOMIC_RELEASE);
}

/* ------------------------------ num_put, num_get ----------------------------- */

static uint32_t* field(void* ios, unsigned at) { return (uint32_t*)((char*)ios + at); }
static int stream_call(uint64_t sb, unsigned method, uint64_t arg) {
    if (!sb || !g_call2) return -1;
    const uint64_t vptr = *(const uint64_t*)(uintptr_t)sb;
    return (int)g_call2(*(const uint64_t*)(uintptr_t)(vptr + method), sb, arg);
}

static int put_text(uint64_t sb, void* ios, int fill, const char* text, int prefix) {
    const int len = (int)strlen(text), width = (int)*field(ios, IOS_WIDTH);
    const uint32_t adjust = *field(ios, IOS_FLAGS) & F_ADJUST;
    const int pad = width > len ? width - len : 0;
    const int at = adjust == F_LEFT ? len : adjust == F_INTERNAL ? prefix : 0;   /* padding goes here */
    *field(ios, IOS_WIDTH) = 0;
    for (int i = 0; i < len + pad; i++) {
        const int ch = i < at ? text[i] : i < at + pad ? fill : text[i - pad];
        if (stream_call(sb, SB_OVERFLOW, (uint8_t)ch) == -1) return 1;
    }
    return 0;
}

int wd2_num_put_int(uint64_t sb, void* ios, int fill, uint64_t value, bool is_signed) {
    const uint32_t f = *field(ios, IOS_FLAGS), base = f & F_BASE;
    const char* sign = "";
    char text[40];
    int prefix;
    if (base == F_HEX) {
        const char* p = f & F_SHOWBASE && value ? f & F_UPPER ? "0X" : "0x" : "";
        prefix = (int)strlen(p);
        snprintf(text, sizeof text, f & F_UPPER ? "%s%llX" : "%s%llx", p, (unsigned long long)value);
    } else if (base == F_OCT) {
        prefix = 0;
        snprintf(text, sizeof text, "%s%llo", f & F_SHOWBASE && value ? "0" : "", (unsigned long long)value);
    } else {
        if (is_signed && (int64_t)value < 0) { sign = "-"; value = 0 - value; }
        else if (is_signed && f & F_SHOWPOS) sign = "+";
        prefix = (int)strlen(sign);
        snprintf(text, sizeof text, "%s%llu", sign, (unsigned long long)value);
    }
    return put_text(sb, ios, fill, text, prefix);
}

int wd2_num_put_double(uint64_t sb, void* ios, int fill, double value) {
    const uint32_t f = *field(ios, IOS_FLAGS);
    int precision = (int)*field(ios, IOS_PRECISION);
    if (precision <= 0 && !(f & F_FIXED)) precision = 6;
    if (precision < 0) precision = 0;
    if (precision > 120) precision = 120;
    const uint32_t style = f & (F_FIXED | F_SCIENTIFIC);
    char conv = style == F_FIXED ? 'f' : style == F_SCIENTIFIC ? 'e' : style ? 'a' : 'g';
    char format[16], text[512];
    if (f & F_UPPER) conv -= 32;
    snprintf(format, sizeof format, "%%%s%s.*%c", f & F_SHOWPOS ? "+" : "", f & F_SHOWPOINT ? "#" : "", conv);
    snprintf(text, sizeof text, format, precision, value);
    return put_text(sb, ios, fill, text, text[0] == '-' || text[0] == '+');
}

static int digit_of(int c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 99;
}

void wd2_num_get_int(uint64_t sb, void* ios, uint32_t* state, void* out, unsigned bytes) {
    const uint32_t flags = *field(ios, IOS_FLAGS) & F_BASE;
    unsigned base = flags == F_HEX ? 16 : flags == F_OCT ? 8 : flags ? 10 : 0;
    const uint64_t limit = bytes >= 8 ? ~0ull : (1ull << bytes * 8) - 1;
    uint64_t value = 0;
    bool negative = false, any = false, overflow = false;
    int c = stream_call(sb, SB_UNDERFLOW, 0);
#define NEXT() (stream_call(sb, SB_UFLOW, 0), c = stream_call(sb, SB_UNDERFLOW, 0))
    if (c == '+' || c == '-') { negative = c == '-'; NEXT(); }
    if (c == '0' && (base == 0 || base == 16)) {
        any = true;
        NEXT();
        if (c == 'x' || c == 'X') { base = 16; any = false; NEXT(); }
        else if (!base) base = 8;
    }
    if (!base) base = 10;
    for (; c != -1 && digit_of(c) < (int)base; NEXT()) {
        const unsigned d = (unsigned)digit_of(c);
        if (value > (limit - d) / base) overflow = true;
        value = value * base + d;
        any = true;
    }
#undef NEXT
    if (c == -1) *state |= EOFBIT;
    if (!any || overflow) { *state |= FAILBIT; value = any ? limit : 0; }
    else if (negative) value = 0 - value;
    if (out && (any || overflow)) memcpy(out, &value, bytes);     /* little endian */
}
