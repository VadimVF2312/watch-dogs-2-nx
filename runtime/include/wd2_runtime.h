#pragma once
#include "orbis_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bootstrap runtime: initializes logging, VFS mounts, import stubs. */
SceResult wd2_runtime_init(const Wd2RuntimeConfig* cfg);
void wd2_runtime_shutdown(void);

/* Optional host harness hook invoked by shimmed exit()/abort(). */
typedef void (*Wd2ExitHook)(int code, int aborted);
void wd2_runtime_set_exit_hook(Wd2ExitHook hook);
void wd2_runtime_request_exit(int code, int aborted);

/* Import dispatcher: called by generated trampolines for unresolved NIDs. */
uint64_t wd2_orbis_unresolved(uint16_t module_id, uint64_t nid, uint64_t* args, unsigned arg_count, void* guest_retaddr);

/* Minimal VFS mapping (Fios2 / app0 style paths). */
SceResult wd2_vfs_mount(const char* guest_mount, const char* host_path);
const char* wd2_vfs_resolve(const char* guest_path, char* out, size_t out_sz);
/* Same mapping for modifying operations: NULL for the read-only game data. */
const char* wd2_vfs_resolve_write(const char* guest_path, char* out, size_t out_sz);
/* Host directory for savedata/temp paths (default: ./wd2_userdata). */
void wd2_vfs_set_user_root(const char* host_path);
/* The game ignores argv and reads its options from /app0/cmdline.txt. This puts
 * such a file into the user root, so the game data stays untouched. Call it
 * after wd2_vfs_set_user_root(). Returns 0 on failure. */
int wd2_vfs_set_command_line(const char* options);

#ifdef __cplusplus
}
#endif
