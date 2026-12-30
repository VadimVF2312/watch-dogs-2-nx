#pragma once
#include "orbis_types.h"
#include "wd2_format.h"
#include <stddef.h>
#include <stdint.h>

/*
 * Host-side libc shim used by the import dispatcher (subset of PS4 libc).
 *
 * Implementations live in runtime/src/stubs_libc.c and operate on host
 * pointers directly (the native x86-64 host runner maps guest memory into the
 * same address space; on Switch the same C code works once guest memory is
 * reachable). Functions that need C variadic arguments are handled through
 * the dispatcher's captured integer argument slots (see shim_registry.c).
 */

#ifdef __cplusplus
extern "C" {
#endif

/* memory */
void* wd2_libc_malloc(size_t size);
void* wd2_libc_calloc(size_t count, size_t size);
void* wd2_libc_realloc(void* ptr, size_t size);
void  wd2_libc_free(void* ptr);
void* wd2_libc_memalign(size_t align, size_t size);

/* string / memory */
void* wd2_libc_memcpy(void* dst, const void* src, size_t n);
void* wd2_libc_memmove(void* dst, const void* src, size_t n);
void* wd2_libc_memset(void* dst, int c, size_t n);
int   wd2_libc_memcmp(const void* a, const void* b, size_t n);
void* wd2_libc_memchr(const void* s, int c, size_t n);
size_t wd2_libc_strlen(const char* s);
char* wd2_libc_strcpy(char* dst, const char* src);
char* wd2_libc_strncpy(char* dst, const char* src, size_t n);
char* wd2_libc_strcat(char* dst, const char* src);
char* wd2_libc_strncat(char* dst, const char* src, size_t n);
int   wd2_libc_strcmp(const char* a, const char* b);
int   wd2_libc_strncmp(const char* a, const char* b, size_t n);
int   wd2_libc_strcasecmp(const char* a, const char* b);
int   wd2_libc_strncasecmp(const char* a, const char* b, size_t n);
char* wd2_libc_strchr(const char* s, int c);
char* wd2_libc_strrchr(const char* s, int c);
char* wd2_libc_strstr(const char* hay, const char* needle);
size_t wd2_libc_strcspn(const char* s, const char* reject);
char* wd2_libc_strpbrk(const char* s, const char* accept);
char* wd2_libc_strdup(const char* s);
char* wd2_libc_strtok(char* s, const char* delim);
char* wd2_libc_strerror(int errnum);
/* Character classification tables (uint16_t[256], indexed by byte value).
 * tolower maps A-Z to a-z and leaves all other entries as identity. The
 * ctype table uses the PS4 libc bit layout observed in the eboot:
 *   0x001 hex digit, 0x002 upper, 0x010 lower, 0x020 digit,
 *   0x080 control/non-printable, 0x200 alpha, 0x144 whitespace group,
 *   0x008 punctuation.
 */
uint16_t* wd2_libc_tolower_table(void);
uint16_t* wd2_libc_toupper_table(void);
const uint16_t* wd2_libc_ctype_table(void);

typedef uint16_t Wd2WChar; /* wchar_t of Orbis */
size_t wd2_libc_wcslen(const Wd2WChar* s);
int   wd2_libc_wcscmp(const Wd2WChar* a, const Wd2WChar* b);
Wd2WChar* wd2_libc_wcscpy(Wd2WChar* dst, const Wd2WChar* src);
Wd2WChar* wd2_libc_wcsncpy(Wd2WChar* dst, const Wd2WChar* src, size_t n);
Wd2WChar* wd2_libc_wmemcpy(Wd2WChar* dst, const Wd2WChar* src, size_t n);
Wd2WChar* wd2_libc_wmemmove(Wd2WChar* dst, const Wd2WChar* src, size_t n);
Wd2WChar* wd2_libc_wmemset(Wd2WChar* dst, Wd2WChar c, size_t n);
Wd2WChar* wd2_libc_wcschr(const Wd2WChar* s, Wd2WChar c);
Wd2WChar* wd2_libc_wcsstr(const Wd2WChar* hay, const Wd2WChar* needle);

/* stdlib */
int   wd2_libc_abs(int x);
void  wd2_libc_srand(unsigned int seed);
int   wd2_libc_rand(void);
long  wd2_libc_strtol(const char* s, char** end, int base);
double wd2_libc_strtod(const char* s, char** end);
unsigned long long wd2_libc_strtoull(const char* s, char** end, int base);
/* Calls guest function fn(a, b) and returns its RAX/X0. */
typedef uint64_t (*Wd2GuestCall2)(uint64_t fn, uint64_t a, uint64_t b);
void  wd2_libc_set_guest_call2(Wd2GuestCall2 fn);
/* cmp is a guest code address. Returns -1 (array untouched) without a backend. */
int   wd2_libc_qsort(void* base, size_t n, size_t size, uint64_t cmp);

/* libm subset used by the engine (float/double return via XMM0). */
float wd2_libc_acosf(float x);
float wd2_libc_asinf(float x);
float wd2_libc_atanf(float x);
float wd2_libc_atan2f(float y, float x);
float wd2_libc_expf(float x);
float wd2_libc_exp2f(float x);
float wd2_libc_fmodf(float x, float y);
float wd2_libc_powf(float x, float y);
float wd2_libc_sinf(float x);
float wd2_libc_cosf(float x);
float wd2_libc_tanf(float x);
float wd2_libc_tanhf(float x);
float wd2_libc_ldexpf(float x, int exp);
float wd2_libc_modff(float x, float* iptr);
float wd2_libc_frexpf(float x, int* exp);
double wd2_libc_acos(double x);
double wd2_libc_asin(double x);
double wd2_libc_atan(double x);
double wd2_libc_atan2(double y, double x);
double wd2_libc_exp(double x);
double wd2_libc_exp2(double x);
double wd2_libc_log(double x);
double wd2_libc_log10(double x);
double wd2_libc_log2(double x);
double wd2_libc_sin(double x);
double wd2_libc_cos(double x);
double wd2_libc_sinh(double x);
double wd2_libc_cosh(double x);
double wd2_libc_pow(double x, double y);
double wd2_libc_tan(double x);
double wd2_libc_fmod(double x, double y);
double wd2_libc_fmin(double x, double y);
double wd2_libc_frexp(double x, int* exp);
double wd2_libc_modf(double x, double* iptr);
long long wd2_libc_wcstoll(const Wd2WChar* s, Wd2WChar** end, int base);
long  wd2_libc_wcstol(const Wd2WChar* s, Wd2WChar** end, int base);
size_t wd2_libc_mbstowcs(Wd2WChar* dst, const char* src, size_t n);
size_t wd2_libc_wcstombs(char* dst, const Wd2WChar* src, size_t n);
size_t wd2_libc_wcsrtombs(char* dst, const Wd2WChar** src, size_t n, void* ps);

/* stdio; FILE* is an opaque handle owned by this shim (and split-file aware) */
void* wd2_libc_fopen(const char* path, const char* mode);
int   wd2_libc_fclose(void* f);
size_t wd2_libc_fread(void* buf, size_t size, size_t count, void* f);
size_t wd2_libc_fwrite(const void* buf, size_t size, size_t count, void* f);
int   wd2_libc_fseek(void* f, long offset, int whence);
long  wd2_libc_ftell(void* f);
int   wd2_libc_fflush(void* f);
char* wd2_libc_fgets(char* buf, int n, void* f);
int   wd2_libc_fputs(const char* s, void* f);
int   wd2_libc_fputc(int c, void* f);
int   wd2_libc_getc(void* f);
int   wd2_libc_ungetc(int c, void* f);
int   wd2_libc_feof(void* f);
int   wd2_libc_ferror(void* f);
void  wd2_libc_clearerr(void* f);
int   wd2_libc_fileno(void* f);
void* wd2_libc_fdopen(int fd, const char* mode);
int   wd2_libc_setvbuf(void* f, char* buf, int mode, size_t size);
void  wd2_libc_perror(const char* s);

/* printf to a stream using a guest va_list (see wd2_format.h). */
int   wd2_libc_vfprintf_guest(void* f, const char* fmt, Wd2SysvVaList* va);
int   wd2_libc_puts(const char* s);

/* time */
int64_t wd2_libc_time(int64_t* out);
int64_t wd2_libc_clock(void);
void*   wd2_libc_localtime(const int64_t* t);
void*   wd2_libc_gmtime(const int64_t* t);
/* C11 Annex K order: returns the guest struct tm (nine ints), or NULL. */
void* wd2_libc_time_s(const int64_t* t, void* tm, int local);
int64_t wd2_libc_mktime(void* tm);
int64_t wd2_libc_strftime(char* out, size_t max, const char* fmt, const void* tm);
int64_t wd2_libc_difftime_i(int64_t a, int64_t b);

/* error / process */
int*  wd2_libc_error(void);
void  wd2_libc_exit(int code);
void  wd2_libc_abort(void);
int   wd2_libc_assert_fail(const char* expr, const char* file, int line);
void  wd2_libc_stack_chk_fail(void);
int   wd2_libc_atexit(void* fn);
int   wd2_libc_cxa_atexit(void* fn, void* arg, void* dso);
int   wd2_libc_cxa_guard_acquire(uint64_t* guard);
void  wd2_libc_cxa_guard_release(uint64_t* guard);
void  wd2_libc_cxa_guard_abort(uint64_t* guard);
void  wd2_libc_cxa_pure_virtual(void);

#ifdef __cplusplus
}
#endif
