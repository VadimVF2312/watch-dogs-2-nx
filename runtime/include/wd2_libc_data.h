/*
 * Data objects the game imports from the console's C++ library (Dinkumware):
 * the classic locale, facet ids, vtables of num_put / num_get, std::cout and
 * the FILE objects of stdio.
 *
 * The game reads these objects itself (its std::ostream code is compiled in),
 * so an import stub in their place is not enough. Virtual methods are called
 * from guest code and need guest-callable addresses. The stub of a *data*
 * symbol is never called for its own sake, so seven of those stubs serve as
 * the methods; import_dispatch binds them by NID like any other import.
 */
#ifndef WD2_LIBC_DATA_H
#define WD2_LIBC_DATA_H
#include <stdint.h>
#include <stdbool.h>

typedef enum Wd2FacetMethod {
    WD2_FACET_NOP,          /* reference counts, destructors: returns 0 */
    WD2_FACET_PUT_INT,      /* num_put::do_put, signed 64 bit */
    WD2_FACET_PUT_UINT,     /* unsigned 64 bit */
    WD2_FACET_PUT_DOUBLE,
    WD2_FACET_GET_INT,      /* num_get::do_get, 16 / 32 / 64 bit */
    WD2_FACET_GET_UINT32,
    WD2_FACET_GET_UINT64,
    WD2_FACET_MISSING,      /* reports itself */
    WD2_FACET_METHODS
} Wd2FacetMethod;

/* The data symbol whose stub stands for the method. */
const char* wd2_libc_data_method_nid(Wd2FacetMethod m);
/* Builds the objects. method[]: guest-callable address of each method. */
void wd2_libc_data_init(const uint64_t method[WD2_FACET_METHODS]);
/* Address of the object behind an imported data symbol; never 0. */
uint64_t wd2_libc_data_address(const char* nid);

uint64_t wd2_libc_global_locale(void);      /* std::locale::_Locimp* */
void wd2_libc_syslock(void);                /* recursive */
void wd2_libc_sysunlock(void);

/* streambuf is a guest object; its virtual methods run through this. */
typedef uint64_t (*Wd2StreamCall2)(uint64_t fn, uint64_t a, uint64_t b);
void wd2_libc_data_set_guest_call2(Wd2StreamCall2 fn);

/* do_put: text of the number per the ios_base flags. Returns 1 when the stream failed. */
int wd2_num_put_int(uint64_t streambuf, void* ios, int fill, uint64_t value, bool is_signed);
int wd2_num_put_double(uint64_t streambuf, void* ios, int fill, double value);
/* do_get for an integer of `bytes`. Adds eofbit / failbit to *state. */
void wd2_num_get_int(uint64_t streambuf, void* ios, uint32_t* state, void* out, unsigned bytes);

#endif
