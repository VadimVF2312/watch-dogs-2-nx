#pragma once
#include "import_dispatch.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Registers host runtime shim handlers on an initialized dispatcher, matching
 * bindings by resolved import name. Returns the number of bindings updated.
 *
 * Currently registered: libSceFios2 (all 24 imported entry points, backed by
 * wd2_split_file so FAT32-split archives open as one logical file).
 */
unsigned wd2_register_runtime_shims(Wd2ImportDispatcher* dispatcher);

/* Optional hook used by diagnostics to report the current guest return address. */
void wd2_shim_set_retaddr_provider(uint64_t (*fn)(void));
uint64_t wd2_shim_last_retaddr(void);

#ifdef __cplusplus
}
#endif
