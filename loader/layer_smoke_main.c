#include "layer_test.h"
#include "wd2_os.h"

/* native_trampoline.S also holds the crash handler of the PC runner. */
uint64_t wd2_host_fs_base;
LONG wd2_host_veh_filter(PEXCEPTION_POINTERS e) { (void)e; return EXCEPTION_CONTINUE_SEARCH; }

int main(void) { return wd2_layer_test(stdout) != 0; }
