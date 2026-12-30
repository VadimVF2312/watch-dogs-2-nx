#pragma once
#include <stddef.h>
#include <stdint.h>

/*
 * printf/scanf engine over guest (SysV x86-64) variadic arguments.
 *
 * Guest varargs cannot be forwarded to the host C library: the host ABI may be
 * Windows x64 or AArch64. Both guest va_list objects and direct variadic calls
 * are therefore represented by the SysV va_list layout and decoded here.
 */

typedef struct Wd2SysvVaList {
    uint32_t gp_offset;          /* 0..48 into reg_save_area */
    uint32_t fp_offset;          /* 48..176 into reg_save_area */
    const void* overflow_arg_area;
    const void* reg_save_area;
} Wd2SysvVaList;

/* Backing storage for a va_list synthesized from a captured register call. */
typedef struct Wd2VaFrame {
    Wd2SysvVaList va;
    uint64_t save[6 + 16];
} Wd2VaFrame;

/*
 * args: captured integer slots (6 registers, then stack slots).
 * xmm:  XMM0-7 as 16 qwords or NULL.
 * stack: full guest stack argument area, or NULL to use args + 6.
 * fixed: number of named integer arguments to skip.
 */
void wd2_va_from_call(Wd2VaFrame* frame, const uint64_t* args, const uint64_t* xmm,
                      const uint64_t* stack, unsigned fixed);

uint64_t wd2_va_gp(Wd2SysvVaList* va);
double wd2_va_fp(Wd2SysvVaList* va);

/* C99 vsnprintf semantics: NUL-terminates if cap > 0, returns the full length. */
int wd2_format_va(char* buf, size_t cap, const char* fmt, Wd2SysvVaList* va);

/* Orbis wchar_t is 16-bit. Returns length, or -1 when the result did not fit. */
int wd2_format_va_w(uint16_t* buf, size_t cap, const uint16_t* fmt, Wd2SysvVaList* va);

int wd2_scan_va(const char* str, const char* fmt, Wd2SysvVaList* va);
int wd2_scan_va_w(const uint16_t* str, const uint16_t* fmt, Wd2SysvVaList* va);
