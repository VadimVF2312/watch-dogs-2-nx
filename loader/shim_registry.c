#include "shim_registry.h"
#include "gnm_shims.h"
#include "orbis_fios2.h"
#include "orbis_kernel.h"
#include "orbis_libc.h"
#include "wd2_pad.h"
#include "wd2_savedata.h"
#include "wd2_libc_data.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

/*
 * Bridges the generic Wd2ImportCall ABI (up to 8 integer/pointer arguments in
 * SysV order rdi, rsi, rdx, rcx, r8, r9, stack0, stack1) to typed host shims.
 * Varargs-style libc formatters receive the raw Wd2ImportCall argument array.
 */

static uint64_t arg_u64(const Wd2ImportCall* call, uint32_t index) {
    if (!call || index >= call->argc) return 0;
    return call->args[index];
}

static int32_t arg_i32(const Wd2ImportCall* call, uint32_t index) {
    return (int32_t)(uint32_t)arg_u64(call, index);
}

static int64_t arg_i64(const Wd2ImportCall* call, uint32_t index) {
    return (int64_t)arg_u64(call, index);
}

static uint32_t arg_u32(const Wd2ImportCall* call, uint32_t index) {
    return (uint32_t)arg_u64(call, index);
}

static void* arg_ptr(const Wd2ImportCall* call, uint32_t index) {
    return (void*)(uintptr_t)arg_u64(call, index);
}

static SceFiosBuffer arg_buffer(const Wd2ImportCall* call, uint32_t index) {
    SceFiosBuffer buf;
    buf.pPtr = arg_ptr(call, index);
    buf.length = arg_u64(call, index + 1);
    return buf;
}

/* ---------------- libSceFios2 ---------------- */

static int64_t shim_fios_initialize(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosInitialize(arg_ptr(call, 0));
}
static int64_t shim_fios_terminate(Wd2ImportCall* call, void* user) {
    (void)call; (void)user;
    return sceFiosTerminate();
}
static int64_t shim_fios_stat_sync(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosStatSync((const SceFiosOpAttr*)arg_ptr(call, 0),
                           (const char*)arg_ptr(call, 1),
                           (SceFiosStat*)arg_ptr(call, 2));
}
static int64_t shim_fios_fh_open_sync(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosFHOpenSync((const SceFiosOpAttr*)arg_ptr(call, 0),
                             (SceFiosFH*)arg_ptr(call, 1),
                             (const char*)arg_ptr(call, 2),
                             (const SceFiosOpenParams*)arg_ptr(call, 3));
}
static int64_t shim_fios_fh_close(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosFHClose((const SceFiosOpAttr*)arg_ptr(call, 0), arg_i32(call, 1));
}
static int64_t shim_fios_fh_close_sync(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosFHCloseSync((const SceFiosOpAttr*)arg_ptr(call, 0), arg_i32(call, 1));
}
static int64_t shim_fios_fh_read_sync(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosFHReadSync((const SceFiosOpAttr*)arg_ptr(call, 0), arg_i32(call, 1),
                             arg_ptr(call, 2), (SceFiosSize)arg_u64(call, 3));
}
static int64_t shim_fios_fh_write_sync(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosFHWriteSync((const SceFiosOpAttr*)arg_ptr(call, 0), arg_i32(call, 1),
                              arg_ptr(call, 2), (SceFiosSize)arg_u64(call, 3));
}
static int64_t shim_fios_fh_seek(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosFHSeek(arg_i32(call, 0), (SceFiosOffset)arg_u64(call, 1),
                         (SceFiosWhence)arg_i32(call, 2));
}
static int64_t shim_fios_fh_tell(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosFHTell(arg_i32(call, 0));
}
static int64_t shim_fios_fh_get_size(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosFHGetSize(arg_i32(call, 0));
}
static int64_t shim_fios_fh_sync_sync(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosFHSyncSync((const SceFiosOpAttr*)arg_ptr(call, 0), arg_i32(call, 1));
}
static int64_t shim_fios_fh_pread(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosFHPread((const SceFiosOpAttr*)arg_ptr(call, 0), arg_i32(call, 1),
                          arg_ptr(call, 2), (SceFiosSize)arg_u64(call, 3),
                          (SceFiosOffset)arg_u64(call, 4));
}
static int64_t shim_fios_fh_pwrite(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosFHPwrite((const SceFiosOpAttr*)arg_ptr(call, 0), arg_i32(call, 1),
                           arg_ptr(call, 2), (SceFiosSize)arg_u64(call, 3),
                           (SceFiosOffset)arg_u64(call, 4));
}
static int64_t shim_fios_op_wait(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosOpWait(arg_i32(call, 0));
}
static int64_t shim_fios_op_delete(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosOpDelete(arg_i32(call, 0));
}
static int64_t shim_fios_op_actual_count(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosOpGetActualCount(arg_i32(call, 0));
}
static int64_t shim_fios_op_cancel(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosOpCancel(arg_i32(call, 0));
}
static int64_t shim_fios_dh_open(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosDHOpen((const SceFiosOpAttr*)arg_ptr(call, 0),
                         (SceFiosDH*)arg_ptr(call, 1),
                         (const char*)arg_ptr(call, 2), arg_buffer(call, 3));
}
static int64_t shim_fios_dh_open_sync(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosDHOpenSync((const SceFiosOpAttr*)arg_ptr(call, 0),
                             (SceFiosDH*)arg_ptr(call, 1),
                             (const char*)arg_ptr(call, 2), arg_buffer(call, 3));
}
static int64_t shim_fios_dh_close_sync(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosDHCloseSync((const SceFiosOpAttr*)arg_ptr(call, 0), arg_i32(call, 1));
}
static int64_t shim_fios_dh_read_sync(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosDHReadSync((const SceFiosOpAttr*)arg_ptr(call, 0), arg_i32(call, 1),
                             (SceFiosDirEntry*)arg_ptr(call, 2));
}
static int64_t shim_fios_dir_create(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosDirectoryCreate((const SceFiosOpAttr*)arg_ptr(call, 0),
                                  (const char*)arg_ptr(call, 1));
}
static int64_t shim_fios_file_delete_sync(Wd2ImportCall* call, void* user) {
    (void)user;
    return sceFiosFileDeleteSync((const SceFiosOpAttr*)arg_ptr(call, 0),
                                 (const char*)arg_ptr(call, 1));
}

/* ---------------- libc ---------------- */

static int64_t shim_libc_malloc(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_malloc((size_t)arg_u64(c, 0)); }
static int64_t shim_libc_calloc(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_calloc((size_t)arg_u64(c, 0), (size_t)arg_u64(c, 1)); }
static int64_t shim_libc_realloc(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_realloc(arg_ptr(c, 0), (size_t)arg_u64(c, 1)); }
static int64_t shim_libc_free(Wd2ImportCall* c, void* u) { (void)u; wd2_libc_free(arg_ptr(c, 0)); return 0; }
static int64_t shim_libc_memalign(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_memalign((size_t)arg_u64(c, 0), (size_t)arg_u64(c, 1)); }

static int64_t shim_libc_memcpy(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_memcpy(arg_ptr(c, 0), arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_libc_memmove(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_memmove(arg_ptr(c, 0), arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_libc_memset(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_memset(arg_ptr(c, 0), arg_i32(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_libc_memcmp(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)wd2_libc_memcmp(arg_ptr(c, 0), arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_libc_memchr(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_memchr(arg_ptr(c, 0), arg_i32(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_libc_strlen(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)wd2_libc_strlen((const char*)arg_ptr(c, 0)); }
static int64_t shim_libc_strcpy(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_strcpy((char*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1)); }
static int64_t shim_libc_strncpy(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_strncpy((char*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_libc_strcat(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_strcat((char*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1)); }
static int64_t shim_libc_strncat(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_strncat((char*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_libc_strcmp(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)wd2_libc_strcmp((const char*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1)); }
static int64_t shim_libc_strncmp(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)wd2_libc_strncmp((const char*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_libc_strcasecmp(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)wd2_libc_strcasecmp((const char*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1)); }
static int64_t shim_libc_strncasecmp(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)wd2_libc_strncasecmp((const char*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_libc_strchr(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_strchr((const char*)arg_ptr(c, 0), arg_i32(c, 1)); }
static int64_t shim_libc_strrchr(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_strrchr((const char*)arg_ptr(c, 0), arg_i32(c, 1)); }
static int64_t shim_libc_strstr(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_strstr((const char*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1)); }
static int64_t shim_libc_strcspn(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)wd2_libc_strcspn((const char*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1)); }
static int64_t shim_libc_strpbrk(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_strpbrk((const char*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1)); }
static int64_t shim_libc_strdup(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_strdup((const char*)arg_ptr(c, 0)); }
static int64_t shim_libc_strtok(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_strtok((char*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1)); }
static int64_t shim_libc_strerror(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_strerror(arg_i32(c, 0)); }

static int64_t shim_libc_wcslen(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)wd2_libc_wcslen((const Wd2WChar*)arg_ptr(c, 0)); }
static int64_t shim_libc_wcscmp(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)wd2_libc_wcscmp((const Wd2WChar*)arg_ptr(c, 0), (const Wd2WChar*)arg_ptr(c, 1)); }
static int64_t shim_libc_wcscpy(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_wcscpy((Wd2WChar*)arg_ptr(c, 0), (const Wd2WChar*)arg_ptr(c, 1)); }
static int64_t shim_libc_wcsncpy(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_wcsncpy((Wd2WChar*)arg_ptr(c, 0), (const Wd2WChar*)arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_libc_wmemcpy(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_wmemcpy((Wd2WChar*)arg_ptr(c, 0), (const Wd2WChar*)arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_libc_wmemmove(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_wmemmove((Wd2WChar*)arg_ptr(c, 0), (const Wd2WChar*)arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_libc_wmemset(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_wmemset((Wd2WChar*)arg_ptr(c, 0), (Wd2WChar)arg_i32(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_libc_wcschr(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_wcschr((const Wd2WChar*)arg_ptr(c, 0), (Wd2WChar)arg_i32(c, 1)); }
static int64_t shim_libc_wcsstr(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_wcsstr((const Wd2WChar*)arg_ptr(c, 0), (const Wd2WChar*)arg_ptr(c, 1)); }

static int64_t shim_libc_abs(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_abs(arg_i32(c, 0)); }
static int64_t shim_libc_srand(Wd2ImportCall* c, void* u) { (void)u; wd2_libc_srand(arg_u32(c, 0)); return 0; }
static int64_t shim_libc_rand(Wd2ImportCall* c, void* u) { (void)c; (void)u; return wd2_libc_rand(); }
static int64_t shim_libc_strtol(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_strtol((const char*)arg_ptr(c, 0), (char**)arg_ptr(c, 1), arg_i32(c, 2)); }
static int64_t shim_libc_wcstoll(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_wcstoll((const Wd2WChar*)arg_ptr(c, 0), (Wd2WChar**)arg_ptr(c, 1), arg_i32(c, 2)); }
static int64_t shim_libc_wcstol(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_wcstol((const Wd2WChar*)arg_ptr(c, 0), (Wd2WChar**)arg_ptr(c, 1), arg_i32(c, 2)); }
static int64_t shim_libc_mbstowcs(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)wd2_libc_mbstowcs((Wd2WChar*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_libc_wcstombs(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)wd2_libc_wcstombs((char*)arg_ptr(c, 0), (const Wd2WChar*)arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_libc_wcsrtombs(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)wd2_libc_wcsrtombs((char*)arg_ptr(c, 0), (const Wd2WChar**)arg_ptr(c, 1), (size_t)arg_u64(c, 2), arg_ptr(c, 3)); }

static int64_t shim_libc_fopen(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_fopen((const char*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1)); }
static int64_t shim_libc_fclose(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_fclose(arg_ptr(c, 0)); }
static int64_t shim_libc_fread(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)wd2_libc_fread(arg_ptr(c, 0), (size_t)arg_u64(c, 1), (size_t)arg_u64(c, 2), arg_ptr(c, 3)); }
static int64_t shim_libc_fwrite(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)wd2_libc_fwrite(arg_ptr(c, 0), (size_t)arg_u64(c, 1), (size_t)arg_u64(c, 2), arg_ptr(c, 3)); }
static int64_t shim_libc_fseek(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_fseek(arg_ptr(c, 0), (long)arg_i64(c, 1), arg_i32(c, 2)); }
static int64_t shim_libc_ftell(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_ftell(arg_ptr(c, 0)); }
static int64_t shim_libc_fflush(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_fflush(arg_ptr(c, 0)); }
static int64_t shim_libc_fgets(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_fgets((char*)arg_ptr(c, 0), arg_i32(c, 1), arg_ptr(c, 2)); }
static int64_t shim_libc_fputs(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_fputs((const char*)arg_ptr(c, 0), arg_ptr(c, 1)); }
static int64_t shim_libc_fputc(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_fputc(arg_i32(c, 0), arg_ptr(c, 1)); }
static int64_t shim_libc_getc(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_getc(arg_ptr(c, 0)); }
static int64_t shim_libc_ungetc(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_ungetc(arg_i32(c, 0), arg_ptr(c, 1)); }
static int64_t shim_libc_feof(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_feof(arg_ptr(c, 0)); }
static int64_t shim_libc_ferror(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_ferror(arg_ptr(c, 0)); }
static int64_t shim_libc_clearerr(Wd2ImportCall* c, void* u) { (void)u; wd2_libc_clearerr(arg_ptr(c, 0)); return 0; }
static int64_t shim_libc_fileno(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_fileno(arg_ptr(c, 0)); }
static int64_t shim_libc_fdopen(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_fdopen(arg_i32(c, 0), (const char*)arg_ptr(c, 1)); }
static int64_t shim_libc_setvbuf(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_setvbuf(arg_ptr(c, 0), (char*)arg_ptr(c, 1), arg_i32(c, 2), (size_t)arg_u64(c, 3)); }
static int64_t shim_libc_perror(Wd2ImportCall* c, void* u) { (void)u; wd2_libc_perror((const char*)arg_ptr(c, 0)); return 0; }

/* Variadic calls: build a SysV va_list that skips `fixed` named arguments. */
static Wd2SysvVaList* call_va(Wd2VaFrame* f, const Wd2ImportCall* c, unsigned fixed) {
    wd2_va_from_call(f, c->args, c->xmm, c->stack, fixed);
    return &f->va;
}
#define FMT(i) ((const char*)arg_ptr(c, (i)))
#define WFMT(i) ((const uint16_t*)arg_ptr(c, (i)))
#define VA(i) ((Wd2SysvVaList*)arg_ptr(c, (i)))
#define UNBOUNDED ((size_t)0x7fffffff)

static int64_t shim_libc_printf(Wd2ImportCall* c, void* u) { (void)u; Wd2VaFrame f; return wd2_libc_vfprintf_guest(NULL, FMT(0), call_va(&f, c, 1)); }
static int64_t shim_libc_vprintf(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_vfprintf_guest(NULL, FMT(0), VA(1)); }
static int64_t shim_libc_fprintf(Wd2ImportCall* c, void* u) { (void)u; Wd2VaFrame f; return wd2_libc_vfprintf_guest(arg_ptr(c, 0), FMT(1), call_va(&f, c, 2)); }
static int64_t shim_libc_vfprintf(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_vfprintf_guest(arg_ptr(c, 0), FMT(1), VA(2)); }
static int64_t shim_libc_sprintf(Wd2ImportCall* c, void* u) { (void)u; Wd2VaFrame f; return wd2_format_va(arg_ptr(c, 0), UNBOUNDED, FMT(1), call_va(&f, c, 2)); }
static int64_t shim_libc_vsprintf(Wd2ImportCall* c, void* u) { (void)u; return wd2_format_va(arg_ptr(c, 0), UNBOUNDED, FMT(1), VA(2)); }
static int64_t shim_libc_snprintf(Wd2ImportCall* c, void* u) { (void)u; Wd2VaFrame f; return wd2_format_va(arg_ptr(c, 0), (size_t)arg_u64(c, 1), FMT(2), call_va(&f, c, 3)); }
static int64_t shim_libc_vsnprintf(Wd2ImportCall* c, void* u) { (void)u; return wd2_format_va(arg_ptr(c, 0), (size_t)arg_u64(c, 1), FMT(2), VA(3)); }
static int64_t shim_libc_swprintf(Wd2ImportCall* c, void* u) { (void)u; Wd2VaFrame f; return wd2_format_va_w(arg_ptr(c, 0), (size_t)arg_u64(c, 1), WFMT(2), call_va(&f, c, 3)); }
static int64_t shim_libc_vswprintf(Wd2ImportCall* c, void* u) { (void)u; return wd2_format_va_w(arg_ptr(c, 0), (size_t)arg_u64(c, 1), WFMT(2), VA(3)); }
static int64_t shim_libc_sscanf(Wd2ImportCall* c, void* u) { (void)u; Wd2VaFrame f; return wd2_scan_va(FMT(0), FMT(1), call_va(&f, c, 2)); }
static int64_t shim_libc_swscanf(Wd2ImportCall* c, void* u) { (void)u; Wd2VaFrame f; return wd2_scan_va_w(WFMT(0), WFMT(1), call_va(&f, c, 2)); }

static int64_t shim_libc_qsort(Wd2ImportCall* c, void* u) {
    (void)u;
    if (wd2_libc_qsort(arg_ptr(c, 0), (size_t)arg_u64(c, 1), (size_t)arg_u64(c, 2), arg_u64(c, 3)) != 0)
        fprintf(stderr, "[libc] qsort: no guest call backend or out of memory\n");
    return 0;
}

/* Bounds-checked copies: on overflow the destination becomes "" and the call fails. */
static int64_t bounded_copy(char* dst, size_t cap, size_t at, const char* src, size_t max) {
    if (!dst || !cap) return 22;
    size_t n = 0;
    while (src && n < max && src[n]) n++;
    if (!src || at >= cap || n >= cap - at) { dst[0] = 0; return src ? 34 : 22; }
    memcpy(dst + at, src, n);
    dst[at + n] = 0;
    return 0;
}
static int64_t shim_libc_strcpy_s(Wd2ImportCall* c, void* u) { (void)u; return bounded_copy(arg_ptr(c, 0), (size_t)arg_u64(c, 1), 0, FMT(2), (size_t)-1); }
static int64_t shim_libc_strncpy_s(Wd2ImportCall* c, void* u) { (void)u; return bounded_copy(arg_ptr(c, 0), (size_t)arg_u64(c, 1), 0, FMT(2), (size_t)arg_u64(c, 3)); }
static int64_t shim_libc_strcat_s(Wd2ImportCall* c, void* u) {
    (void)u;
    char* dst = arg_ptr(c, 0);
    size_t cap = (size_t)arg_u64(c, 1);
    return bounded_copy(dst, cap, dst ? strnlen(dst, cap) : 0, FMT(2), (size_t)-1);
}
static int64_t shim_libc_strcoll(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_strcmp(FMT(0), FMT(1)); }
static int64_t shim_libc_strtoull(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)wd2_libc_strtoull(FMT(0), arg_ptr(c, 1), arg_i32(c, 2)); }
static int64_t shim_libc_atomic_add4(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)__atomic_fetch_add((uint32_t*)arg_ptr(c, 0), arg_u32(c, 1), __ATOMIC_SEQ_CST); }
static int64_t shim_libc_puts(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_puts((const char*)arg_ptr(c, 0)); }

static int64_t shim_libc_time(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_time((int64_t*)arg_ptr(c, 0)); }
static int64_t shim_libc_clock(Wd2ImportCall* c, void* u) { (void)c; (void)u; return wd2_libc_clock(); }
static int64_t shim_libc_localtime(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_localtime((const int64_t*)arg_ptr(c, 0)); }
static int64_t shim_libc_gmtime_s(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_time_s(arg_ptr(c, 0), arg_ptr(c, 1), 0); }
static int64_t shim_libc_localtime_s(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_time_s(arg_ptr(c, 0), arg_ptr(c, 1), 1); }
static int64_t shim_libc_gmtime(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_gmtime((const int64_t*)arg_ptr(c, 0)); }
static int64_t shim_libc_mktime(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_mktime(arg_ptr(c, 0)); }
static int64_t shim_libc_strftime(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_strftime((char*)arg_ptr(c, 0), (size_t)arg_u64(c, 1), (const char*)arg_ptr(c, 2), arg_ptr(c, 3)); }

static int64_t shim_libc_exit(Wd2ImportCall* c, void* u) { (void)u; wd2_libc_exit(arg_i32(c, 0)); return 0; }
static int64_t shim_libc_abort(Wd2ImportCall* c, void* u) { (void)c; (void)u; wd2_libc_abort(); return 0; }
static int64_t shim_libc_assert_fail(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_assert_fail((const char*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1), arg_i32(c, 2)); }
static int64_t shim_libc_stack_chk_fail(Wd2ImportCall* c, void* u) { (void)c; (void)u; wd2_libc_stack_chk_fail(); return 0; }
static int64_t shim_libc_atexit(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_atexit(arg_ptr(c, 0)); }
static int64_t shim_libc_cxa_atexit(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_cxa_atexit(arg_ptr(c, 0), arg_ptr(c, 1), arg_ptr(c, 2)); }
static int64_t shim_libc_cxa_guard_acquire(Wd2ImportCall* c, void* u) { (void)u; return wd2_libc_cxa_guard_acquire((uint64_t*)arg_ptr(c, 0)); }
static int64_t shim_libc_cxa_guard_release(Wd2ImportCall* c, void* u) { (void)u; wd2_libc_cxa_guard_release((uint64_t*)arg_ptr(c, 0)); return 0; }
static int64_t shim_libc_cxa_guard_abort(Wd2ImportCall* c, void* u) { (void)u; wd2_libc_cxa_guard_abort((uint64_t*)arg_ptr(c, 0)); return 0; }
static int64_t shim_libc_cxa_pure_virtual(Wd2ImportCall* c, void* u) { (void)c; (void)u; wd2_libc_cxa_pure_virtual(); return 0; }
static int64_t shim_libc_error(Wd2ImportCall* c, void* u) { (void)c; (void)u; return (int64_t)(intptr_t)wd2_libc_error(); }

/* ---------------- libc: character tables / math / unknown NIDs -------- */

static float xmm_arg_f32(const Wd2ImportCall* c, unsigned index) {
    uint32_t bits = 0;
    if (c && c->xmm && index < 8) {
        memcpy(&bits, (const unsigned char*)c->xmm + index * 16, sizeof(bits));
    }
    float v;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

static double xmm_arg_f64(const Wd2ImportCall* c, unsigned index) {
    uint64_t bits = 0;
    if (c && c->xmm && index < 8) {
        memcpy(&bits, (const unsigned char*)c->xmm + index * 16, sizeof(bits));
    }
    double v;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

static void xmm_ret_f32(Wd2ImportCall* c, float v) {
    if (!c || !c->xmm0_out) return;
    uint64_t q[2] = {0, 0};
    memcpy(q, &v, sizeof(v));
    memcpy(c->xmm0_out, q, sizeof(q));
}

static void xmm_ret_f64(Wd2ImportCall* c, double v) {
    if (!c || !c->xmm0_out) return;
    uint64_t q[2] = {0, 0};
    memcpy(q, &v, sizeof(v));
    memcpy(c->xmm0_out, q, sizeof(q));
}

static int64_t shim_libc_tolower_table(Wd2ImportCall* c, void* u) {
    (void)c; (void)u;
    return (int64_t)(intptr_t)wd2_libc_tolower_table();
}

static int64_t shim_libc_toupper_table(Wd2ImportCall* c, void* u) {
    (void)c; (void)u;
    return (int64_t)(intptr_t)wd2_libc_toupper_table();
}

static int64_t shim_libc_ctype_table(Wd2ImportCall* c, void* u) {
    (void)c; (void)u;
    return (int64_t)(intptr_t)wd2_libc_ctype_table();
}

static int64_t shim_libc_strtod(Wd2ImportCall* c, void* u) {
    (void)u;
    /* _Stod(s, end, pten): the result is scaled by 10^pten. */
    double v = wd2_libc_strtod((const char*)arg_ptr(c, 0), (char**)arg_ptr(c, 1));
    int64_t pten = arg_i64(c, 2);
    if (pten) v *= wd2_libc_pow(10.0, (double)pten);
    xmm_ret_f64(c, v);
    return 0;
}

/* Dinkumware helpers: _Sin(x, q) = sin(x + q*pi/2); _Log(x, f) picks the base. */
static double quadrant_sin(double x, unsigned q) {
    double v = (q & 1) ? wd2_libc_cos(x) : wd2_libc_sin(x);
    return (q & 2) ? -v : v;
}
static double based_log(double x, int f) {
    return f == 0 ? wd2_libc_log(x) : f > 0 ? wd2_libc_log10(x) : wd2_libc_log2(x);
}
static int fp_class(double v, int denorm) {
    if (v != v) return 2;                        /* _NANCODE */
    if (v == 0) return 0;
    if (v - v != 0) return 1;                    /* _INFCODE */
    return denorm ? -2 : -1;                     /* _DENORM / _FINITE */
}
static int64_t shim_libc_FSin(Wd2ImportCall* c, void* u) { (void)u; xmm_ret_f32(c, (float)quadrant_sin(xmm_arg_f32(c, 0), arg_u32(c, 0))); return 0; }
static int64_t shim_libc_Sin(Wd2ImportCall* c, void* u) { (void)u; xmm_ret_f64(c, quadrant_sin(xmm_arg_f64(c, 0), arg_u32(c, 0))); return 0; }
static int64_t shim_libc_FLog(Wd2ImportCall* c, void* u) { (void)u; xmm_ret_f32(c, (float)based_log(xmm_arg_f32(c, 0), arg_i32(c, 0))); return 0; }
static int64_t shim_libc_Log(Wd2ImportCall* c, void* u) { (void)u; xmm_ret_f64(c, based_log(xmm_arg_f64(c, 0), arg_i32(c, 0))); return 0; }
static int64_t shim_libc_FCosh(Wd2ImportCall* c, void* u) { (void)u; xmm_ret_f32(c, (float)(xmm_arg_f32(c, 1) * wd2_libc_cosh(xmm_arg_f32(c, 0)))); return 0; }
static int64_t shim_libc_FSinh(Wd2ImportCall* c, void* u) { (void)u; xmm_ret_f32(c, (float)(xmm_arg_f32(c, 1) * wd2_libc_sinh(xmm_arg_f32(c, 0)))); return 0; }
static int64_t shim_libc_FDtest(Wd2ImportCall* c, void* u) { (void)u; float v; memcpy(&v, arg_ptr(c, 0), 4); return fp_class(v, v < 1.17549435e-38f && v > -1.17549435e-38f); }
static int64_t shim_libc_Dtest(Wd2ImportCall* c, void* u) { (void)u; double v; memcpy(&v, arg_ptr(c, 0), 8); return fp_class(v, v < 2.2250738585072014e-308 && v > -2.2250738585072014e-308); }

static int64_t shim_libc_fatal_message(Wd2ImportCall* c, void* u) {
    (void)u;
    const char* msg = (const char*)arg_ptr(c, 0);
    fprintf(stderr, "[libc] fatal: %s\n", msg ? msg : "(null)");
    fflush(stderr);
    wd2_libc_abort();
    return 0;
}

static int64_t shim_libc_noreturn_abort(Wd2ImportCall* c, void* u) {
    (void)c; (void)u;
    wd2_libc_abort();
    return 0;
}

#define SHIM_MATH1F(name) \
    static int64_t shim_libc_##name(Wd2ImportCall* c, void* u) { \
        (void)u; xmm_ret_f32(c, wd2_libc_##name(xmm_arg_f32(c, 0))); return 0; \
    }
#define SHIM_MATH2F(name) \
    static int64_t shim_libc_##name(Wd2ImportCall* c, void* u) { \
        (void)u; xmm_ret_f32(c, wd2_libc_##name(xmm_arg_f32(c, 0), xmm_arg_f32(c, 1))); return 0; \
    }
#define SHIM_MATH1D(name) \
    static int64_t shim_libc_##name(Wd2ImportCall* c, void* u) { \
        (void)u; xmm_ret_f64(c, wd2_libc_##name(xmm_arg_f64(c, 0))); return 0; \
    }
#define SHIM_MATH2D(name) \
    static int64_t shim_libc_##name(Wd2ImportCall* c, void* u) { \
        (void)u; xmm_ret_f64(c, wd2_libc_##name(xmm_arg_f64(c, 0), xmm_arg_f64(c, 1))); return 0; \
    }

SHIM_MATH1F(acosf)
SHIM_MATH1F(asinf)
SHIM_MATH1F(atanf)
SHIM_MATH2F(atan2f)
SHIM_MATH1F(expf)
SHIM_MATH1F(exp2f)
SHIM_MATH2F(fmodf)
SHIM_MATH2F(powf)
SHIM_MATH1F(tanf)
SHIM_MATH1F(tanhf)
SHIM_MATH1D(acos)
SHIM_MATH1D(asin)
SHIM_MATH1D(atan)
SHIM_MATH2D(atan2)
SHIM_MATH1D(exp)
SHIM_MATH1D(exp2)
SHIM_MATH2D(pow)
SHIM_MATH1D(tan)
SHIM_MATH2D(fmod)
SHIM_MATH2D(fmin)

static int64_t shim_libc_ldexpf(Wd2ImportCall* c, void* u) {
    (void)u;
    xmm_ret_f32(c, wd2_libc_ldexpf(xmm_arg_f32(c, 0), arg_i32(c, 0)));
    return 0;
}
static int64_t shim_libc_modff(Wd2ImportCall* c, void* u) {
    (void)u;
    xmm_ret_f32(c, wd2_libc_modff(xmm_arg_f32(c, 0), (float*)arg_ptr(c, 0)));
    return 0;
}
static int64_t shim_libc_frexpf(Wd2ImportCall* c, void* u) {
    (void)u;
    xmm_ret_f32(c, wd2_libc_frexpf(xmm_arg_f32(c, 0), (int*)arg_ptr(c, 0)));
    return 0;
}
static int64_t shim_libc_modf(Wd2ImportCall* c, void* u) {
    (void)u;
    xmm_ret_f64(c, wd2_libc_modf(xmm_arg_f64(c, 0), (double*)arg_ptr(c, 0)));
    return 0;
}
static int64_t shim_libc_frexp(Wd2ImportCall* c, void* u) {
    (void)u;
    xmm_ret_f64(c, wd2_libc_frexp(xmm_arg_f64(c, 0), (int*)arg_ptr(c, 0)));
    return 0;
}

/* ---------------- libkernel / libScePosix ---------------- */

static int64_t shim_k_get_process_time(Wd2ImportCall* c, void* u) { (void)c; (void)u; return (int64_t)wd2_kernel_get_process_time(); }
static int64_t shim_k_clock_gettime(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_clock_gettime(arg_i32(c, 0), arg_ptr(c, 1)); }
static int64_t shim_k_gettimeofday(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_gettimeofday(arg_ptr(c, 0)); }
static int64_t shim_k_get_tsc_frequency(Wd2ImportCall* c, void* u) { (void)c; (void)u; return (int64_t)wd2_kernel_get_tsc_frequency(); }
static int64_t shim_k_usleep(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_usleep(arg_u32(c, 0)); }
static int64_t shim_k_allocate_direct_memory(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_allocate_direct_memory(arg_i64(c, 0), arg_i64(c, 1), (size_t)arg_u64(c, 2), (size_t)arg_u64(c, 3), arg_i32(c, 4), (int64_t*)arg_ptr(c, 5)); }
static int64_t shim_k_release_direct_memory(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_release_direct_memory(arg_i64(c, 0), (size_t)arg_u64(c, 1)); }
static int64_t shim_k_map_direct_memory(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_map_direct_memory((void**)arg_ptr(c, 0), (size_t)arg_u64(c, 1), arg_i32(c, 2), arg_i32(c, 3), arg_i64(c, 4), (size_t)arg_u64(c, 5)); }
static int64_t shim_k_allocate_main_direct_memory(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_allocate_main_direct_memory((size_t)arg_u64(c, 0), (size_t)arg_u64(c, 1), arg_i32(c, 2), (int64_t*)arg_ptr(c, 3)); }
static int64_t shim_k_map_flexible_memory(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_map_flexible_memory((void**)arg_ptr(c, 0), (size_t)arg_u64(c, 1), arg_i32(c, 2), arg_i32(c, 3)); }
static int64_t shim_k_available_flexible_memory(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_available_flexible_memory_size((size_t*)arg_ptr(c, 0)); }
static int64_t shim_k_get_direct_memory_size(Wd2ImportCall* c, void* u) { (void)c; (void)u; return (int64_t)wd2_kernel_get_direct_memory_size(); }
static int64_t shim_k_reserve_virtual_range(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_reserve_virtual_range((void**)arg_ptr(c, 0), (size_t)arg_u64(c, 1), arg_i32(c, 2), (size_t)arg_u64(c, 3)); }
static int64_t shim_k_munmap(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_munmap(arg_ptr(c, 0), (size_t)arg_u64(c, 1)); }
static int64_t shim_k_mprotect(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_mprotect(arg_ptr(c, 0), (size_t)arg_u64(c, 1), arg_i32(c, 2)); }
static int64_t shim_k_query_memory_protection(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_query_memory_protection(arg_ptr(c, 0), (void**)arg_ptr(c, 1), (void**)arg_ptr(c, 2), (int*)arg_ptr(c, 3)); }
static int64_t shim_k_is_stack(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_is_stack(arg_ptr(c, 0), (void**)arg_ptr(c, 1), (void**)arg_ptr(c, 2)); }
static int64_t shim_k_batch_map(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_batch_map(arg_ptr(c, 0), (size_t)arg_u64(c, 1), arg_ptr(c, 2)); }
static int64_t shim_k_virtual_query(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_virtual_query(arg_ptr(c, 0), arg_i32(c, 1), arg_ptr(c, 2), (size_t)arg_u64(c, 3)); }

static uint64_t shim_last_retaddr(void);
static int64_t shim_k_open(Wd2ImportCall* c, void* u) {
    (void)u;
    const char* path = (const char*)arg_ptr(c, 0);
    int64_t r = wd2_kernel_open(path, arg_i32(c, 1), arg_u32(c, 2));
    if (r >= 0 && path) {
        fprintf(stderr, "[ret] open %s -> %lld ret=%#llx\n", path, (long long)r,
                (unsigned long long)shim_last_retaddr());
    }
    return r;
}
static int64_t shim_k_read(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_read(arg_i32(c, 0), arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_k_write(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_write(arg_i32(c, 0), arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_k_lseek(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_lseek(arg_i32(c, 0), arg_i64(c, 1), arg_i32(c, 2)); }
static int64_t shim_k_close(Wd2ImportCall* c, void* u) {
    (void)u;
    int fd = arg_i32(c, 0);
    int64_t r = wd2_kernel_close(fd);
    fprintf(stderr, "[ret] close fd=%d -> %lld ret=%#llx\n", fd, (long long)r,
            (unsigned long long)shim_last_retaddr());
    return r;
}
static int64_t shim_k_fstat(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_fstat(arg_i32(c, 0), arg_ptr(c, 1)); }
static int64_t shim_k_stat(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_stat((const char*)arg_ptr(c, 0), arg_ptr(c, 1)); }
static int64_t shim_k_getdents(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_getdents(arg_i32(c, 0), arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_k_mkdir(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_mkdir((const char*)arg_ptr(c, 0), arg_u32(c, 1)); }
static int64_t shim_k_rmdir(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_rmdir((const char*)arg_ptr(c, 0)); }
static int64_t shim_k_unlink(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_unlink((const char*)arg_ptr(c, 0)); }
static int64_t shim_k_rename(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_rename((const char*)arg_ptr(c, 0), (const char*)arg_ptr(c, 1)); }
static int64_t shim_k_fsync(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_fsync(arg_i32(c, 0)); }
static int64_t shim_k_ftruncate(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_ftruncate(arg_i32(c, 0), arg_i64(c, 1)); }

static int64_t shim_k_is_neo_mode(Wd2ImportCall* c, void* u) { (void)c; (void)u; return wd2_kernel_is_neo_mode(); }
static int64_t shim_k_get_module_info(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_get_module_info(arg_ptr(c, 0), arg_ptr(c, 1), (size_t)arg_u64(c, 2)); }
static int64_t shim_k_get_module_list(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_get_module_list((int*)arg_ptr(c, 0), (size_t)arg_u64(c, 1), (size_t*)arg_ptr(c, 2)); }

static int64_t shim_k_create_sema(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_create_sema(arg_ptr(c, 0), arg_i32(c, 1), arg_i32(c, 2), (const char*)arg_ptr(c, 3)); }
static int64_t shim_k_delete_sema(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_delete_sema(arg_i32(c, 0)); }
static int64_t shim_k_signal_sema(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_signal_sema(arg_i32(c, 0), arg_i32(c, 1)); }
static int64_t shim_k_wait_sema(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_wait_sema(arg_i32(c, 0), arg_i32(c, 1), arg_ptr(c, 2)); }
static int64_t shim_k_poll_sema(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_poll_sema(arg_i32(c, 0), arg_i32(c, 1)); }
static int64_t shim_k_create_ef(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_create_event_flag(arg_ptr(c, 0), (const char*)arg_ptr(c, 1)); }
static int64_t shim_k_delete_ef(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_delete_event_flag(arg_i32(c, 0)); }
static int64_t shim_k_set_ef(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_set_event_flag(arg_i32(c, 0), arg_u64(c, 1), arg_i32(c, 2)); }
static int64_t shim_k_clear_ef(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_clear_event_flag(arg_i32(c, 0), arg_u64(c, 1)); }
static int64_t shim_k_wait_ef(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_wait_event_flag(arg_i32(c, 0), arg_u64(c, 1), arg_i32(c, 2), (uint64_t*)arg_ptr(c, 3), arg_ptr(c, 4)); }
static int64_t shim_k_poll_ef(Wd2ImportCall* c, void* u) { (void)u; return wd2_kernel_poll_event_flag(arg_i32(c, 0), arg_u64(c, 1), arg_i32(c, 2), (uint64_t*)arg_ptr(c, 3)); }

static int64_t shim_k_pthread_attr_init(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_pthread_attr_init(arg_ptr(c, 0)); }
static int64_t shim_k_pthread_attr_destroy(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_pthread_attr_destroy(arg_ptr(c, 0)); }
static int64_t shim_k_pthread_attr_setdetachstate(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_pthread_attr_setdetachstate(arg_ptr(c, 0), arg_i32(c, 1)); }
static int64_t shim_k_pthread_attr_setstacksize(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_pthread_attr_setstacksize(arg_ptr(c, 0), (size_t)arg_u64(c, 1)); }
static int64_t shim_k_pthread_mutexattr_init(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_pthread_mutexattr_init(arg_ptr(c, 0)); }
static int64_t shim_k_pthread_mutexattr_destroy(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_pthread_mutexattr_destroy(arg_ptr(c, 0)); }
static int64_t shim_k_pthread_mutexattr_settype(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_pthread_mutexattr_settype(arg_ptr(c, 0), arg_i32(c, 1)); }
static int64_t shim_k_pthread_mutex_init(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_pthread_mutex_init(arg_ptr(c, 0), arg_ptr(c, 1)); }
static int64_t shim_k_pthread_mutex_destroy(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_pthread_mutex_destroy(arg_ptr(c, 0)); }
static int64_t shim_k_pthread_mutex_lock(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_pthread_mutex_lock(arg_ptr(c, 0)); }
static int64_t shim_k_pthread_mutex_trylock(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_pthread_mutex_trylock(arg_ptr(c, 0)); }
static int64_t shim_k_pthread_mutex_unlock(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_pthread_mutex_unlock(arg_ptr(c, 0)); }
static int64_t shim_k_pthread_self(Wd2ImportCall* c, void* u) { (void)c; (void)u; return (int64_t)wd2_posix_pthread_self(); }
static int64_t shim_k_pthread_join(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_pthread_join(arg_u64(c, 0), (void**)arg_ptr(c, 1)); }
static int64_t shim_k_pthread_setschedparam(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_pthread_setschedparam(arg_u64(c, 0), arg_i32(c, 1), arg_ptr(c, 2)); }
static int64_t shim_k_sce_pthread_cond_init(Wd2ImportCall* c, void* u) { (void)u; return wd2_sce_pthread_cond_init(arg_ptr(c, 0), arg_ptr(c, 1)); }
static int64_t shim_k_sce_pthread_mutex_init(Wd2ImportCall* c, void* u) { (void)u; return wd2_sce_pthread_mutex_init(arg_ptr(c, 0), arg_ptr(c, 1)); }
static int64_t shim_k_sem_init(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_sem_init(arg_ptr(c, 0), arg_i32(c, 1), arg_u32(c, 2)); }
static int64_t shim_k_sem_destroy(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_sem_destroy(arg_ptr(c, 0)); }
static int64_t shim_k_sem_post(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_sem_post(arg_ptr(c, 0)); }
static int64_t shim_k_sem_wait(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_sem_wait(arg_ptr(c, 0)); }
static int64_t shim_k_sem_timedwait(Wd2ImportCall* c, void* u) { (void)u; return wd2_posix_sem_timedwait(arg_ptr(c, 0), arg_ptr(c, 1)); }
static int64_t shim_k_getpid(Wd2ImportCall* c, void* u) { (void)c; (void)u; return 0x1001; }

/*
 * Single-threaded approximations for the Orbis C++ runtime's sync primitives.
 * The condvar-style wait takes (object, &object->mutex); flag byte +0x11 is the
 * "signaled" latch and +0x10 selects auto-reset. In the single-threaded trace
 * we mark the object signaled so the waiter does not spin forever.
 */
static int64_t shim_k_cond_wait_fake(Wd2ImportCall* c, void* u) {
    (void)u;
    uint8_t* obj = (uint8_t*)arg_ptr(c, 0);
    if (obj) obj[0x11] = 1;
    return 0;
}
static int64_t shim_k_get_thread_id(Wd2ImportCall* c, void* u) {
    (void)c; (void)u;
    return 0x1001;
}
static int64_t shim_k_read_tsc(Wd2ImportCall* c, void* u) {
    (void)c; (void)u;
    return (int64_t)wd2_kernel_read_tsc();
}
static int64_t shim_k_pthread_getaffinity(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t* mask = (uint64_t*)arg_ptr(c, 1);
    if (mask) *mask = 0x7f;
    return 0;
}
static uint64_t (*g_shim_retaddr_provider)(void);
void wd2_shim_set_retaddr_provider(uint64_t (*fn)(void)) { g_shim_retaddr_provider = fn; }
static uint64_t shim_last_retaddr(void) {
    return g_shim_retaddr_provider ? g_shim_retaddr_provider() : 0;
}
uint64_t wd2_shim_last_retaddr(void) { return shim_last_retaddr(); }
static int64_t shim_k_pthread_create(Wd2ImportCall* c, void* u) {
    /* Report success but do not spawn a guest thread in single-thread mode. */
    (void)u;
    uint64_t* out = (uint64_t*)arg_ptr(c, 0);
    static int create_logs = 0;
    if (create_logs < 40) {
        create_logs++;
        void* entry = arg_ptr(c, 2);
        void* arg = arg_ptr(c, 3);
        uint64_t fn = 0, farg = 0;
        if (entry == (void*)0x203c70f50ull && arg) {
            fn = ((uint64_t*)arg)[1];
            farg = ((uint64_t*)arg)[2];
        }
        fprintf(stderr, "[pthread] create#%d out=%p attr=%p entry=%p arg=%p ret=%#llx fn=%#llx farg=%p\n", create_logs,
                (void*)out, arg_ptr(c, 1), entry, arg,
                (unsigned long long)shim_last_retaddr(), (unsigned long long)fn, (void*)(uintptr_t)farg);
    }
    if (out && *out == 0) *out = 0x1007;
    return 0;
}
/* libkernel TLS slot API: allocate(out_index, flags), get(index),
 * set(index, value), free(index). Identified from G4::Tls call sites. */
static int64_t shim_k_tls_alloc(Wd2ImportCall* c, void* u) {
    (void)u;
    return wd2_kernel_tls_alloc((int32_t*)arg_ptr(c, 0), arg_i32(c, 1));
}
static int64_t shim_k_tls_get(Wd2ImportCall* c, void* u) {
    (void)u;
    return (int64_t)(uintptr_t)wd2_kernel_tls_get(arg_i32(c, 0));
}
static int64_t shim_k_tls_set(Wd2ImportCall* c, void* u) {
    (void)u;
    return wd2_kernel_tls_set(arg_i32(c, 0), arg_ptr(c, 1));
}
static int64_t shim_k_tls_free(Wd2ImportCall* c, void* u) {
    (void)u;
    return wd2_kernel_tls_free(arg_i32(c, 0));
}
static int64_t shim_scestub_init(Wd2ImportCall* c, void* u) { (void)c; (void)u; return 0; }
static int64_t shim_scestub_fail(Wd2ImportCall* c, void* u) { (void)c; (void)u; return -1; }

/* ---------------- PSN and system dialogs, offline ---------------- */
#define NP_STATE_SIGNED_OUT 1
#define NP_ERROR_SIGNED_OUT ((int64_t)(int32_t)0x80550006)
static int64_t shim_np_get_state(Wd2ImportCall* c, void* u) {
    (void)u;
    int32_t* state = arg_ptr(c, 1);
    if (state) *state = NP_STATE_SIGNED_OUT;
    return 0;
}
static int64_t shim_np_signed_out(Wd2ImportCall* c, void* u) { (void)c; (void)u; return NP_ERROR_SIGNED_OUT; }

/* Asynchronous requests: accepted, and finished at the first poll with "signed out". */
static int64_t shim_np_create_request(Wd2ImportCall* c, void* u) {
    static int32_t last;
    (void)c; (void)u;
    return __atomic_add_fetch(&last, 1, __ATOMIC_RELAXED) & 0x7FFFFFFF;
}
static int64_t shim_np_poll(Wd2ImportCall* c, void* u) {
    (void)u;
    int32_t* result = arg_ptr(c, 1);
    if (result) *result = (int32_t)NP_ERROR_SIGNED_OUT;
    return 0; /* 1 = still running */
}

/* NpToolkit's allocator of char, the one its std::string parameters use. The object has no
 * state. Identified by the calls in the game, the names are unknown. */
static int64_t shim_npalloc_max_size(Wd2ImportCall* c, void* u) { (void)c; (void)u; return -1; }
static int64_t shim_npalloc_allocate(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)(intptr_t)wd2_libc_malloc(arg_u64(c, 1)); }
static int64_t shim_npalloc_deallocate(Wd2ImportCall* c, void* u) { (void)u; wd2_libc_free(arg_ptr(c, 1)); return 0; }
/* Constructor of a request; the game then assigns the string at +0x30 (buffer at +0x38,
 * length at +0x48, capacity at +0x50) and fields up to +0x70. */
static int64_t shim_np_request_init(Wd2ImportCall* c, void* u) {
    (void)u;
    uint8_t* r = arg_ptr(c, 0);
    const uint64_t capacity = 15;
    memset(r, 0, 0x70);
    memcpy(r + 0x50, &capacity, 8);
    return 0;
}

/* Constructor of the toolkit's start parameters: string at +8 (capacity at +0x28), the
 * game writes a field at +0x110 and frees the string itself. */
static int64_t shim_np_params_init(Wd2ImportCall* c, void* u) {
    (void)u;
    uint8_t* p = arg_ptr(c, 0);
    const uint64_t capacity = 15;
    memset(p, 0, 0x114);
    memcpy(p + 0x28, &capacity, 8);
    return 0;
}

/* Dialogs of the console. Nobody sees them, so they count as answered once opened. */
enum { DIALOG_NONE, DIALOG_INITIALIZED, DIALOG_RUNNING, DIALOG_FINISHED };
static int32_t g_error_dialog, g_msg_dialog;
static int64_t shim_dialog_init(Wd2ImportCall* c, void* u) { (void)c; __atomic_store_n((int32_t*)u, DIALOG_INITIALIZED, __ATOMIC_RELEASE); return 0; }
static int64_t shim_dialog_close(Wd2ImportCall* c, void* u) { (void)c; __atomic_store_n((int32_t*)u, DIALOG_FINISHED, __ATOMIC_RELEASE); return 0; }
static int64_t shim_dialog_terminate(Wd2ImportCall* c, void* u) { (void)c; __atomic_store_n((int32_t*)u, DIALOG_NONE, __ATOMIC_RELEASE); return 0; }
static int64_t shim_dialog_status(Wd2ImportCall* c, void* u) { (void)c; return __atomic_load_n((int32_t*)u, __ATOMIC_ACQUIRE); }
static int64_t shim_error_dialog_open(Wd2ImportCall* c, void* u) {
    const uint32_t* p = arg_ptr(c, 0); /* size, error code, user */
    if (p) printf("[dialog] system error message %#x\n", p[1]);
    return shim_dialog_close(c, u);
}
static int64_t shim_msg_dialog_open(Wd2ImportCall* c, void* u) { printf("[dialog] system message, answered with OK\n"); return shim_dialog_close(c, u); }
static int64_t shim_msg_dialog_result(Wd2ImportCall* c, void* u) {
    (void)u;
    int32_t* r = arg_ptr(c, 0); /* mode, result (0 = OK), button (1 = OK or yes) */
    if (r) { r[1] = 0; r[2] = 1; }
    return 0;
}

/* These never return in the original library; going on would run into invalid code. */
static int64_t shim_std_throw(Wd2ImportCall* c, void* u) {
    const char* what = arg_ptr(c, 0);
    fprintf(stderr, "[libc] %s: %s\n", (const char*)u, what ? what : "");
    wd2_libc_abort();
    return 0;
}

/* ---------------- libSceSaveData ---------------- */
static int64_t shim_save_setup(Wd2ImportCall* c, void* u) { (void)u; return wd2_save_setup(arg_ptr(c, 0), arg_ptr(c, 1)); }
static int64_t shim_save_get(Wd2ImportCall* c, void* u) { (void)u; return wd2_save_get(arg_ptr(c, 0)); }
static int64_t shim_save_set(Wd2ImportCall* c, void* u) { (void)u; return wd2_save_set(arg_ptr(c, 0)); }
static int64_t shim_save_sync(Wd2ImportCall* c, void* u) { (void)c; (void)u; return wd2_save_sync(); }

/* ---------------- libScePad ---------------- */
static int64_t shim_pad_open(Wd2ImportCall* c, void* u) { (void)u; return wd2_pad_open(arg_i32(c, 0), arg_i32(c, 1), arg_i32(c, 2)); }
static int64_t shim_pad_close(Wd2ImportCall* c, void* u) { (void)u; return wd2_pad_close(arg_i32(c, 0)); }
static int64_t shim_pad_info(Wd2ImportCall* c, void* u) { (void)u; return wd2_pad_info(arg_i32(c, 0), arg_ptr(c, 1)); }
static int64_t shim_pad_read(Wd2ImportCall* c, void* u) { (void)u; return wd2_pad_read_state(arg_i32(c, 0), arg_ptr(c, 1)); }
static int64_t shim_pad_vibrate(Wd2ImportCall* c, void* u) { (void)u; return wd2_pad_vibrate(arg_i32(c, 0), arg_ptr(c, 1)); }
static int64_t shim_pad_motion(Wd2ImportCall* c, void* u) { (void)u; return wd2_pad_motion(arg_i32(c, 0), (arg_u32(c, 1) & 0xFF) != 0); }

static int64_t shim_nop_ok(Wd2ImportCall* c, void* u) { (void)c; (void)u; return 0; }

/*
 * Queries whose out-parameters the engine reads back unconditionally. One
 * local user, offline, no add-on content.
 */
#define WD2_LOCAL_USER_ID 0x10000000
static int64_t shim_user_get_initial(Wd2ImportCall* c, void* u) {
    (void)u;
    int32_t* out = arg_ptr(c, 0);
    if (out) *out = WD2_LOCAL_USER_ID;
    return 0;
}
static int64_t shim_user_get_name(Wd2ImportCall* c, void* u) {
    (void)u;
    static const char name[] = "Player";
    char* out = arg_ptr(c, 1);
    if (!out) return (int64_t)(int32_t)0x80960005; /* SCE_USER_SERVICE_ERROR_INVALID_ARGUMENT */
    if (arg_u64(c, 2) < sizeof name) return (int64_t)(int32_t)0x8096000A; /* ..._BUFFER_TOO_SHORT */
    memcpy(out, name, sizeof name);
    return 0;
}
static int64_t shim_user_get_login_list(Wd2ImportCall* c, void* u) {
    (void)u;
    int32_t* out = arg_ptr(c, 0);
    if (out) { out[0] = WD2_LOCAL_USER_ID; out[1] = out[2] = out[3] = -1; }
    return 0;
}
/* ---- PlayGo: the dump is a complete install ---- */
static int64_t shim_playgo_open(Wd2ImportCall* c, void* u) {
    (void)u;
    uint32_t* h = (uint32_t*)arg_ptr(c, 0);
    if (!h) return (int64_t)(int32_t)0x80B20004;
    *h = 1;
    return 0;
}
static int64_t shim_playgo_get_locus(Wd2ImportCall* c, void* u) {
    (void)u;
    int8_t* loci = (int8_t*)arg_ptr(c, 3);
    uint32_t n = arg_u32(c, 2);
    if (!loci || !arg_ptr(c, 1)) return (int64_t)(int32_t)0x80B20004;
    memset(loci, 3, n); /* SCE_PLAYGO_LOCUS_LOCAL_FAST */
    return 0;
}
static int64_t shim_playgo_get_progress(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t* p = (uint64_t*)arg_ptr(c, 3); /* { progressSize, totalSize } */
    if (!p) return (int64_t)(int32_t)0x80B20004;
    p[0] = p[1] = (uint64_t)arg_u32(c, 2) << 20;
    return 0;
}
static int64_t shim_playgo_get_speed(Wd2ImportCall* c, void* u) {
    (void)u;
    int32_t* s = (int32_t*)arg_ptr(c, 1);
    if (s) *s = 2; /* SCE_PLAYGO_INSTALL_SPEED_FULL */
    return 0;
}
static int64_t shim_ok(Wd2ImportCall* c, void* u) { (void)c; (void)u; return 0; }

/* The initial user logs in once; 0 means "an event was stored". */
static int64_t shim_user_get_event(Wd2ImportCall* c, void* u) {
    static int reported;
    int32_t* event = (int32_t*)arg_ptr(c, 0); /* type (0 = login), user id */
    if (event && !__atomic_exchange_n(&reported, 1, __ATOMIC_RELAXED)) {
        Wd2ImportCall id = *c;
        uint64_t args[1] = { (uint64_t)(uintptr_t)&event[1] };
        id.args = args;
        id.argc = 1;
        event[0] = 0;
        return shim_user_get_initial(&id, u);
    }
    return (int64_t)(int32_t)0x80960007; /* SCE_USER_SERVICE_ERROR_NO_EVENT */
}
static int64_t shim_safe_area(Wd2ImportCall* c, void* u) {
    (void)u;
    float* ratio = (float*)arg_ptr(c, 0); /* followed by 128 reserved bytes */
    if (!ratio) return (int64_t)(int32_t)0x80A10003;
    memset(ratio, 0, 132);
    *ratio = 1.0f;
    return 0;
}
/* 100 ns ticks since the Unix epoch, as in the Dinkumware runtime. */
static int64_t shim_xtime_ticks(Wd2ImportCall* c, void* u) {
    (void)c; (void)u;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 10000000 + ts.tv_nsec / 100;
}
static int64_t shim_system_get_status(Wd2ImportCall* c, void* u) {
    (void)u;
    uint8_t* s = (uint8_t*)arg_ptr(c, 0);
    if (!s) return (int64_t)(int32_t)0x80A10003;
    memset(s, 0, 9); /* eventNum, then five state flags: foreground, no overlay */
    return 0;
}

/* ---- AudioOut: no sound yet, but callers are paced by the output call ---- */
#define AUDIO_PORTS 32
static struct { int used; uint32_t frames, rate; uint64_t next_ns; } g_audio[AUDIO_PORTS];

static uint64_t audio_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
static int64_t shim_audio_open(Wd2ImportCall* c, void* u) {
    (void)u;
    for (int i = 0; i < AUDIO_PORTS; i++) {
        int expected = 0;
        if (__atomic_compare_exchange_n(&g_audio[i].used, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            g_audio[i].frames = arg_u32(c, 3) ? arg_u32(c, 3) : 256;
            g_audio[i].rate = arg_u32(c, 4) ? arg_u32(c, 4) : 48000;
            g_audio[i].next_ns = audio_now_ns();
            return i + 1;
        }
    }
    return (int64_t)(int32_t)0x80260005; /* port full */
}
static int64_t shim_audio_close(Wd2ImportCall* c, void* u) {
    (void)u;
    int h = arg_i32(c, 0) - 1;
    if (h < 0 || h >= AUDIO_PORTS || !g_audio[h].used) return (int64_t)(int32_t)0x80260003;
    __atomic_store_n(&g_audio[h].used, 0, __ATOMIC_RELEASE);
    return 0;
}
static int64_t audio_pace(int port) {
    int h = port - 1;
    if (h < 0 || h >= AUDIO_PORTS || !g_audio[h].used) return (int64_t)(int32_t)0x80260003;
    uint64_t now = audio_now_ns();
    if (g_audio[h].next_ns > now) usleep((useconds_t)((g_audio[h].next_ns - now) / 1000));
    else g_audio[h].next_ns = now;
    g_audio[h].next_ns += (uint64_t)g_audio[h].frames * 1000000000ULL / g_audio[h].rate;
    return g_audio[h].frames;
}
static int64_t shim_audio_output(Wd2ImportCall* c, void* u) { (void)u; return audio_pace(arg_i32(c, 0)); }
static int64_t shim_audio_outputs(Wd2ImportCall* c, void* u) {
    (void)u;
    const int32_t* p = (const int32_t*)arg_ptr(c, 0); /* { int32 handle; void* ptr; }[] */
    if (!p || !arg_u32(c, 1)) return (int64_t)(int32_t)0x80260004;
    return audio_pace(p[0]);
}
static int64_t shim_audio_port_state(Wd2ImportCall* c, void* u) {
    (void)u;
    uint8_t* s = (uint8_t*)arg_ptr(c, 1);
    if (!s) return (int64_t)(int32_t)0x80260004;
    memset(s, 0, 32);
    s[0] = 1;   /* primary output connected */
    s[2] = 2;   /* channels */
    s[4] = 127; /* volume */
    return 0;
}

static int64_t shim_system_param_get_int(Wd2ImportCall* c, void* u) {
    (void)u;
    int32_t* out = arg_ptr(c, 1);
    /* 1 = language: 1 is en-US. 1000 = enter button: 1 is Cross. */
    int32_t id = arg_i32(c, 0);
    if (out) *out = (id == 1 || id == 1000) ? 1 : 0;
    return 0;
}
static int64_t shim_app_param_get_int(Wd2ImportCall* c, void* u) {
    (void)u;
    int32_t* out = arg_ptr(c, 1);
    if (out) *out = arg_i32(c, 0) == 0 ? 3 : 0; /* SKU_FLAG: 3 = full game */
    return 0;
}
static int64_t shim_app_addcont_list(Wd2ImportCall* c, void* u) {
    (void)u;
    uint32_t* hits = arg_ptr(c, 3);
    if (hits) *hits = 0;
    return 0;
}

/* Locale and number facets of the C++ library: see wd2_libc_data.h. */
static int64_t shim_cxx_locale(Wd2ImportCall* c, void* u) { (void)c; (void)u; return (int64_t)wd2_libc_global_locale(); }
static int64_t shim_cxx_syslock(Wd2ImportCall* c, void* u) { (void)c; (void)u; wd2_libc_syslock(); return 0; }
static int64_t shim_cxx_sysunlock(Wd2ImportCall* c, void* u) { (void)c; (void)u; wd2_libc_sysunlock(); return 0; }
/* do_put(this, {failed, streambuf}, ios, fill, value): callers use only `failed` of the result. */
static int64_t shim_num_put_int(Wd2ImportCall* c, void* u) { (void)u; return wd2_num_put_int(arg_u64(c, 2), arg_ptr(c, 3), arg_i32(c, 4) & 0xFF, arg_u64(c, 5), true); }
static int64_t shim_num_put_uint(Wd2ImportCall* c, void* u) { (void)u; return wd2_num_put_int(arg_u64(c, 2), arg_ptr(c, 3), arg_i32(c, 4) & 0xFF, arg_u64(c, 5), false); }
static int64_t shim_num_put_double(Wd2ImportCall* c, void* u) { (void)u; return wd2_num_put_double(arg_u64(c, 2), arg_ptr(c, 3), arg_i32(c, 4) & 0xFF, xmm_arg_f64(c, 0)); }
/* do_get(this, first (2 registers), last (2 registers), ios; stack: state, value) */
static int64_t num_get(Wd2ImportCall* c, unsigned bytes) { wd2_num_get_int(arg_u64(c, 1), arg_ptr(c, 5), arg_ptr(c, 6), arg_ptr(c, 7), bytes); return (int64_t)arg_u64(c, 1); }
static int64_t shim_num_get_16(Wd2ImportCall* c, void* u) { (void)u; return num_get(c, 2); }
static int64_t shim_num_get_32(Wd2ImportCall* c, void* u) { (void)u; return num_get(c, 4); }
static int64_t shim_num_get_64(Wd2ImportCall* c, void* u) { (void)u; return num_get(c, 8); }
static int64_t shim_facet_missing(Wd2ImportCall* c, void* u) {
    (void)c; (void)u;
    fprintf(stderr, "[libc] a facet method that is not implemented, called from 0x%llx\n", (unsigned long long)shim_last_retaddr());
    fflush(stderr);
    return 0;
}

typedef struct ShimNameEntry {
    const char* name;
    Wd2ImportHandler handler;
} ShimNameEntry;

/*
 * NIDs whose names are not yet in the local database but whose role was
 * identified from the call sites in the eboot. Registered by NID so the
 * binding still carries an accurate log line.
 */
static const ShimNameEntry kShimNids[] = {
    /* Methods of C++ facets; the NIDs are those of wd2_libc_data_method_nid(). */
    { "NLwJ3q+64bY", shim_nop_ok },
    { "Cv+zC4EjGMA", shim_num_put_int },
    { "H4fcpQOpc08", shim_num_put_uint },
    { "Qoo175Ig+-k", shim_num_put_double },
    { "wiR+rIcbnlc", shim_num_get_16 },
    { "FQ9NFbBHb5Y", shim_num_get_32 },
    { "yLE5H3058Ao", shim_num_get_64 },
    { "-L+-8F0+gBc", shim_facet_missing },
    { "kALvdgEv5ME", shim_cxx_syslock },
    { "9nf8joUTSaQ", shim_cxx_sysunlock },
    { "hEQ2Yi4PJXA", shim_cxx_locale },              /* locale::_Getgloballocale */
    { "9rMML086SEE", shim_cxx_locale },              /* locale::_Init */
    { "P8F2oavZXtY", shim_nop_ok },                  /* ~ios_base: the shared locale stays */
    { "QW2jL1J5rwY", shim_nop_ok },                  /* facet::_Register: facets live until exit */
    { "hqi8yMOCmG0", shim_nop_ok },                  /* _Locinfo::_Locinfo */
    { "p6LrHjIQMdk", shim_nop_ok },                  /* ~_Locinfo */
    /* libSceNpToolkit */
    { "pWFx2bo5OuQ", shim_ok },                      /* char allocator: constructor */
    { "xKF1H20+f3c", shim_ok },                      /* destructor */
    { "MBYc6kmK11g", shim_npalloc_allocate },
    { "RGA+5Ya-Qv8", shim_npalloc_deallocate },
    { "Kh8dZZS0u0k", shim_npalloc_max_size },
    { "boJpV9blHHo", shim_np_params_init },
    { "t2a2r42erzA", shim_np_request_init },
    { "FifScKLv688", shim_np_signed_out },           /* sends that request */
    { "bzQExy189ZI", shim_nop_ok },                  /* libc startup init */
    { "XKRegsFpEpk", shim_nop_ok },                  /* libc exit path helper */
    { "F8bUHwAG284", shim_k_pthread_mutexattr_init },      /* scePthreadMutexattrInit */
    { "iMp8QpE+XO4", shim_k_pthread_mutexattr_settype },   /* scePthreadMutexattrSettype */
    { "smWEktiyyG0", shim_k_pthread_mutexattr_destroy },   /* scePthreadMutexattrDestroy */
    { "aI+OeCz8xrQ", shim_k_get_thread_id },         /* sceKernelGetThreadId / pthread_self */
    { "W0Hpm2X0uPE", shim_nop_ok },                  /* libkernel: TBD from call sites */

    /* libkernel: Orbis C++ sync primitives (single-thread approximations). */
    { "WKAXJ4XBPQ4", shim_k_cond_wait_fake },        /* condition wait (object, &mutex) */
    { "BmMjYxmew1w", shim_k_cond_wait_fake },        /* timed condition wait */
    { "9UK1vLZQft4", shim_nop_ok },                  /* mutex lock */
    { "tn3VlD0hG60", shim_nop_ok },                  /* mutex unlock */
    { "upoVrzMHFeE", shim_nop_ok },                  /* mutex trylock (0 = acquired) */
    { "IafI2PxcPnQ", shim_nop_ok },                  /* mutex timed lock */
    { "onNY9Byn-W8", shim_nop_ok },                  /* sync object destroy */
    { "2Of0f+3mhhE", shim_nop_ok },                  /* sync object release */
    { "g+PZd2hiacg", shim_nop_ok },                  /* sync handle release */
    { "nsYoNRywwNg", shim_nop_ok },                  /* scePthreadAttrInit */
    { "UTXzJbWhhTE", shim_nop_ok },                  /* scePthreadAttrSetstacksize */
    { "eXbUSpEaTsA", shim_nop_ok },                  /* scePthreadAttrSet... */
    { "-Wreprtu0Qs", shim_nop_ok },                  /* scePthreadAttrSet... */
    { "4+h9EzwKF4I", shim_nop_ok },                  /* scePthreadAttrSetdetachstate */
    { "DzES9hQF4f4", shim_nop_ok },                  /* scePthreadAttrSetschedparam */
    { "62KCwEMmzcM", shim_nop_ok },                  /* scePthreadAttrDestroy */
    { "6UgtwV+0zb4", shim_k_pthread_create },        /* scePthreadCreate */
    { "1FGvU0i9saQ", shim_nop_ok },                  /* libkernel: TBD from call sites */

    /* libkernel TLS slot API (G4::Tls / engine::AllocateThreadLocalStorage). */
    { "eoht7mQOCmo", shim_k_tls_get },               /* tls get(index) -> ptr */
    { "geDaqgH9lTg", shim_k_tls_alloc },             /* tls alloc(int* out, flags) */
    { "PrdHuuDekhY", shim_k_tls_free },              /* tls free(index) */
    { "+BzXYkqYeLE", shim_k_tls_set },               /* tls set(index, ptr) */

    /* libc imports whose names are not in the local NID database. */
    { "1uJgoVq3bQU", shim_libc_tolower_table },      /* tolower() lookup table */
    { "rcQCUr0EaRU", shim_libc_toupper_table },      /* toupper() lookup table */
    { "c41UEHVtiEA", shim_libc_strtod },             /* strtod */
    { "sUP1hBaouOw", shim_libc_ctype_table },        /* ctype classification table */
    { "eT2UsmTewbU", shim_libc_noreturn_abort },     /* noreturn abort/error helper */
    { "tQIo+GIPklo", shim_libc_fatal_message },      /* noreturn error with message */
    { "NVadfnzQhHQ", shim_libc_exp },                /* exp(double) */
};

static const ShimNameEntry kShims[] = {
    /* Fios2 */
    { "sceFiosInitialize", shim_fios_initialize },
    { "sceFiosTerminate", shim_fios_terminate },
    { "sceFiosStatSync", shim_fios_stat_sync },
    { "sceFiosFHOpenSync", shim_fios_fh_open_sync },
    { "sceFiosFHClose", shim_fios_fh_close },
    { "sceFiosFHCloseSync", shim_fios_fh_close_sync },
    { "sceFiosFHReadSync", shim_fios_fh_read_sync },
    { "sceFiosFHWriteSync", shim_fios_fh_write_sync },
    { "sceFiosFHSeek", shim_fios_fh_seek },
    { "sceFiosFHTell", shim_fios_fh_tell },
    { "sceFiosFHPread", shim_fios_fh_pread },
    { "sceFiosFHPwrite", shim_fios_fh_pwrite },
    { "sceFiosFHSyncSync", shim_fios_fh_sync_sync },
    { "sceFiosFHGetSize", shim_fios_fh_get_size },
    { "sceFiosDHOpen", shim_fios_dh_open },
    { "sceFiosDHOpenSync", shim_fios_dh_open_sync },
    { "sceFiosDHCloseSync", shim_fios_dh_close_sync },
    { "sceFiosDHReadSync", shim_fios_dh_read_sync },
    { "sceFiosDirectoryCreate", shim_fios_dir_create },
    { "sceFiosFileDeleteSync", shim_fios_file_delete_sync },
    { "sceFiosOpWait", shim_fios_op_wait },
    { "sceFiosOpDelete", shim_fios_op_delete },
    { "sceFiosOpGetActualCount", shim_fios_op_actual_count },
    { "sceFiosOpCancel", shim_fios_op_cancel },

    /* libc */
    { "malloc", shim_libc_malloc },
    { "calloc", shim_libc_calloc },
    { "realloc", shim_libc_realloc },
    { "free", shim_libc_free },
    { "memalign", shim_libc_memalign },
    { "memcpy", shim_libc_memcpy },
    { "memmove", shim_libc_memmove },
    { "memset", shim_libc_memset },
    { "memcmp", shim_libc_memcmp },
    { "memchr", shim_libc_memchr },
    { "strlen", shim_libc_strlen },
    { "strcpy", shim_libc_strcpy },
    { "strncpy", shim_libc_strncpy },
    { "strcat", shim_libc_strcat },
    { "strncat", shim_libc_strncat },
    { "strcmp", shim_libc_strcmp },
    { "strncmp", shim_libc_strncmp },
    { "strcasecmp", shim_libc_strcasecmp },
    { "strncasecmp", shim_libc_strncasecmp },
    { "strchr", shim_libc_strchr },
    { "strrchr", shim_libc_strrchr },
    { "strstr", shim_libc_strstr },
    { "strcspn", shim_libc_strcspn },
    { "strpbrk", shim_libc_strpbrk },
    { "strdup", shim_libc_strdup },
    { "strtok", shim_libc_strtok },
    { "strerror", shim_libc_strerror },
    { "wcslen", shim_libc_wcslen },
    { "wcscmp", shim_libc_wcscmp },
    { "wcscpy", shim_libc_wcscpy },
    { "wcsncpy", shim_libc_wcsncpy },
    { "wmemcpy", shim_libc_wmemcpy },
    { "wmemmove", shim_libc_wmemmove },
    { "wmemset", shim_libc_wmemset },
    { "wcschr", shim_libc_wcschr },
    { "wcsstr", shim_libc_wcsstr },
    { "abs", shim_libc_abs },
    { "srand", shim_libc_srand },
    { "rand", shim_libc_rand },
    { "strtol", shim_libc_strtol },
    { "wcstoll", shim_libc_wcstoll },
    { "wcstol", shim_libc_wcstol },
    { "mbstowcs", shim_libc_mbstowcs },
    { "wcstombs", shim_libc_wcstombs },
    { "wcsrtombs", shim_libc_wcsrtombs },
    { "fopen", shim_libc_fopen },
    { "fclose", shim_libc_fclose },
    { "fread", shim_libc_fread },
    { "fwrite", shim_libc_fwrite },
    { "fseek", shim_libc_fseek },
    { "ftell", shim_libc_ftell },
    { "fflush", shim_libc_fflush },
    { "fgets", shim_libc_fgets },
    { "fputs", shim_libc_fputs },
    { "fputc", shim_libc_fputc },
    { "getc", shim_libc_getc },
    { "ungetc", shim_libc_ungetc },
    { "feof", shim_libc_feof },
    { "ferror", shim_libc_ferror },
    { "clearerr", shim_libc_clearerr },
    { "fileno", shim_libc_fileno },
    { "fdopen", shim_libc_fdopen },
    { "setvbuf", shim_libc_setvbuf },
    { "perror", shim_libc_perror },
    { "printf", shim_libc_printf },
    { "vprintf", shim_libc_vprintf },
    { "fprintf", shim_libc_fprintf },
    { "sprintf", shim_libc_sprintf },
    { "snprintf", shim_libc_snprintf },
    { "puts", shim_libc_puts },
    { "time", shim_libc_time },
    { "clock", shim_libc_clock },
    { "localtime", shim_libc_localtime },
    { "gmtime", shim_libc_gmtime },
    { "gmtime_s", shim_libc_gmtime_s },
    { "localtime_s", shim_libc_localtime_s },
    { "mktime", shim_libc_mktime },
    { "strftime", shim_libc_strftime },
    { "exit", shim_libc_exit },
    { "abort", shim_libc_abort },
    { "_Assert", shim_libc_assert_fail },
    { "__stack_chk_fail", shim_libc_stack_chk_fail },
    { "__cxa_atexit", shim_libc_cxa_atexit },
    { "atexit", shim_libc_atexit },
    { "__cxa_guard_acquire", shim_libc_cxa_guard_acquire },
    { "__cxa_guard_release", shim_libc_cxa_guard_release },
    { "__cxa_guard_abort", shim_libc_cxa_guard_abort },
    { "__cxa_pure_virtual", shim_libc_cxa_pure_virtual },
    { "__error", shim_libc_error },

    { "vfprintf", shim_libc_vfprintf },
    { "vsprintf", shim_libc_vsprintf },
    { "vsnprintf", shim_libc_vsnprintf },
    { "sprintf_s", shim_libc_snprintf },
    { "vsprintf_s", shim_libc_vsnprintf },
    { "swprintf", shim_libc_swprintf },
    { "vswprintf", shim_libc_vswprintf },
    { "sscanf", shim_libc_sscanf },
    { "swscanf", shim_libc_swscanf },
    { "qsort", shim_libc_qsort },
    { "strcpy_s", shim_libc_strcpy_s },
    { "strncpy_s", shim_libc_strncpy_s },
    { "strcat_s", shim_libc_strcat_s },
    { "strcoll", shim_libc_strcoll },
    { "_Stoul", shim_libc_strtoull },
    { "_Stoull", shim_libc_strtoull },
    { "_Stoll", shim_libc_strtol },
    { "_Atomic_fetch_add_4", shim_libc_atomic_add4 },
    { "_FSin", shim_libc_FSin },
    { "_Sin", shim_libc_Sin },
    { "_FLog", shim_libc_FLog },
    { "_Log", shim_libc_Log },
    { "_FCosh", shim_libc_FCosh },
    { "_FSinh", shim_libc_FSinh },
    { "_FDtest", shim_libc_FDtest },
    { "_Dtest", shim_libc_Dtest },

    /* system queries with out-parameters */
    { "sceUserServiceGetInitialUser", shim_user_get_initial },
    { "sceUserServiceGetLoginUserIdList", shim_user_get_login_list },
    { "sceSystemServiceParamGetInt", shim_system_param_get_int },
    { "sceSystemServiceGetStatus", shim_system_get_status },
    { "sceSystemServiceGetDisplaySafeAreaInfo", shim_safe_area },
    { "sceSystemServiceHideSplashScreen", shim_ok },
    { "sceUserServiceGetEvent", shim_user_get_event },
    { "sceUserServiceGetUserName", shim_user_get_name },
    { "_Xtime_get_ticks", shim_xtime_ticks },
    { "scePlayGoInitialize", shim_ok },
    { "scePlayGoTerminate", shim_ok },
    { "scePlayGoOpen", shim_playgo_open },
    { "scePlayGoClose", shim_ok },
    { "scePlayGoSetLanguageMask", shim_ok },
    { "scePlayGoSetToDoList", shim_ok },
    { "scePlayGoSetInstallSpeed", shim_ok },
    { "scePlayGoGetInstallSpeed", shim_playgo_get_speed },
    { "scePlayGoGetLocus", shim_playgo_get_locus },
    { "scePlayGoGetProgress", shim_playgo_get_progress },
    { "sceAudioOutInit", shim_ok },
    { "sceAudioOutOpen", shim_audio_open },
    { "sceAudioOutClose", shim_audio_close },
    { "sceAudioOutSetVolume", shim_ok },
    { "sceAudioOutOutput", shim_audio_output },
    { "sceAudioOutOutputs", shim_audio_outputs },
    { "sceAudioOutGetPortState", shim_audio_port_state },
    { "sceAppContentAppParamGetInt", shim_app_param_get_int },
    { "sceAppContentGetAddcontInfoList", shim_app_addcont_list },

    /* libm */
    { "acosf", shim_libc_acosf },
    { "asinf", shim_libc_asinf },
    { "atanf", shim_libc_atanf },
    { "atan2f", shim_libc_atan2f },
    { "expf", shim_libc_expf },
    { "exp2f", shim_libc_exp2f },
    { "fmodf", shim_libc_fmodf },
    { "powf", shim_libc_powf },
    { "tanf", shim_libc_tanf },
    { "tanhf", shim_libc_tanhf },
    { "ldexpf", shim_libc_ldexpf },
    { "modff", shim_libc_modff },
    { "frexpf", shim_libc_frexpf },
    { "acos", shim_libc_acos },
    { "asin", shim_libc_asin },
    { "atan", shim_libc_atan },
    { "atan2", shim_libc_atan2 },
    { "exp", shim_libc_exp },
    { "exp2", shim_libc_exp2 },
    { "pow", shim_libc_pow },
    { "tan", shim_libc_tan },
    { "fmod", shim_libc_fmod },
    { "fmin", shim_libc_fmin },
    { "modf", shim_libc_modf },
    { "frexp", shim_libc_frexp },

    /* libkernel / libScePosix */
    { "sceKernelGetProcessTime", shim_k_get_process_time },
    { "sceKernelClockGettime", shim_k_clock_gettime },
    { "sceKernelGettimeofday", shim_k_gettimeofday },
    { "sceKernelUsleep", shim_k_usleep },
    { "sceKernelGetTscFrequency", shim_k_get_tsc_frequency },
    { "sceKernelIsNeoMode", shim_k_is_neo_mode },
    { "sceKernelGetModuleInfo", shim_k_get_module_info },
    { "sceKernelGetModuleList", shim_k_get_module_list },
    { "sceKernelAllocateDirectMemory", shim_k_allocate_direct_memory },
    { "sceKernelReleaseDirectMemory", shim_k_release_direct_memory },
    { "sceKernelMapDirectMemory", shim_k_map_direct_memory },
    { "sceKernelAllocateMainDirectMemory", shim_k_allocate_main_direct_memory },
    { "sceKernelMapFlexibleMemory", shim_k_map_flexible_memory },
    { "sceKernelAvailableFlexibleMemorySize", shim_k_available_flexible_memory },
    { "sceKernelGetDirectMemorySize", shim_k_get_direct_memory_size },
    { "sceKernelReserveVirtualRange", shim_k_reserve_virtual_range },
    { "sceKernelMunmap", shim_k_munmap },
    { "sceKernelMprotect", shim_k_mprotect },
    { "sceKernelQueryMemoryProtection", shim_k_query_memory_protection },
    { "sceKernelIsStack", shim_k_is_stack },
    { "sceKernelBatchMap", shim_k_batch_map },
    { "sceKernelVirtualQuery", shim_k_virtual_query },
    { "sceKernelOpen", shim_k_open },
    { "sceKernelRead", shim_k_read },
    { "sceKernelWrite", shim_k_write },
    { "sceKernelLseek", shim_k_lseek },
    { "sceKernelClose", shim_k_close },
    { "sceKernelFstat", shim_k_fstat },
    { "sceKernelStat", shim_k_stat },
    { "sceKernelGetdents", shim_k_getdents },
    { "sceKernelMkdir", shim_k_mkdir },
    { "sceKernelRmdir", shim_k_rmdir },
    { "sceKernelUnlink", shim_k_unlink },
    { "sceKernelRename", shim_k_rename },
    { "sceKernelFsync", shim_k_fsync },
    { "sceKernelFtruncate", shim_k_ftruncate },
    { "sceKernelCreateSema", shim_k_create_sema },
    { "sceKernelDeleteSema", shim_k_delete_sema },
    { "sceKernelSignalSema", shim_k_signal_sema },
    { "sceKernelWaitSema", shim_k_wait_sema },
    { "sceKernelPollSema", shim_k_poll_sema },
    { "sceKernelCreateEventFlag", shim_k_create_ef },
    { "sceKernelDeleteEventFlag", shim_k_delete_ef },
    { "sceKernelSetEventFlag", shim_k_set_ef },
    { "sceKernelClearEventFlag", shim_k_clear_ef },
    { "sceKernelWaitEventFlag", shim_k_wait_ef },
    { "sceKernelPollEventFlag", shim_k_poll_ef },
    { "clock_gettime", shim_k_clock_gettime },
    { "gettimeofday", shim_k_gettimeofday },
    { "getpid", shim_k_getpid },
    { "read", shim_k_read },
    { "rename", shim_k_rename },
    { "stat", shim_k_stat },
    { "usleep", shim_k_usleep },
    { "pthread_attr_init", shim_k_pthread_attr_init },
    { "pthread_attr_destroy", shim_k_pthread_attr_destroy },
    { "pthread_attr_setdetachstate", shim_k_pthread_attr_setdetachstate },
    { "pthread_attr_setstacksize", shim_k_pthread_attr_setstacksize },
    { "pthread_mutexattr_init", shim_k_pthread_mutexattr_init },
    { "pthread_mutexattr_destroy", shim_k_pthread_mutexattr_destroy },
    { "pthread_mutexattr_settype", shim_k_pthread_mutexattr_settype },
    { "pthread_mutex_init", shim_k_pthread_mutex_init },
    { "pthread_mutex_destroy", shim_k_pthread_mutex_destroy },
    { "pthread_mutex_lock", shim_k_pthread_mutex_lock },
    { "pthread_mutex_trylock", shim_k_pthread_mutex_trylock },
    { "pthread_mutex_unlock", shim_k_pthread_mutex_unlock },
    { "pthread_self", shim_k_pthread_self },
    { "pthread_join", shim_k_pthread_join },
    { "pthread_setschedparam", shim_k_pthread_setschedparam },
    { "scePthreadCondInit", shim_k_sce_pthread_cond_init },
    { "scePthreadMutexInit", shim_k_sce_pthread_mutex_init },
    { "scePthreadAttrSetaffinity", shim_nop_ok },
    { "scePthreadSetaffinity", shim_nop_ok },
    { "scePthreadGetaffinity", shim_k_pthread_getaffinity },
    { "sceKernelReadTsc", shim_k_read_tsc },
    /* System service stubs (single-thread boot trace). */
    { "scePadInit", shim_scestub_init },
    { "scePadOpen", shim_pad_open },
    { "scePadClose", shim_pad_close },
    { "scePadGetControllerInformation", shim_pad_info },
    { "scePadReadState", shim_pad_read },
    { "sceSaveDataInitialize3", shim_scestub_init },
    { "sceNpGetState", shim_np_get_state },
    { "sceNpCreateAsyncRequest", shim_np_create_request },
    { "sceNpPollAsync", shim_np_poll },
    { "sceNpDeleteRequest", shim_ok },
    { "sceNpAbortRequest", shim_ok },
    { "sceNpCheckNpAvailability", shim_ok },         /* the answer comes from sceNpPollAsync */
    { "sceNpGetOnlineId", shim_np_signed_out },
    { "sceNpGetNpId", shim_np_signed_out },
    { "sceNpGetAccountId", shim_np_signed_out },
    { "sceCommonDialogInitialize", shim_ok },
    { "sceMsgDialogGetResult", shim_msg_dialog_result },
    { "sceSaveDataTerminate", shim_scestub_init },
    { "sceSaveDataSetupSaveDataMemory2", shim_save_setup },
    { "sceSaveDataGetSaveDataMemory2", shim_save_get },
    { "sceSaveDataSetSaveDataMemory2", shim_save_set },
    { "sceSaveDataSyncSaveDataMemory", shim_save_sync },
    { "scePadSetVibration", shim_pad_vibrate },
    { "scePadSetMotionSensorState", shim_pad_motion },
    { "sceUserServiceInitialize", shim_scestub_init },
    { "sceUserServiceTerminate", shim_scestub_init },
    { "sceAppContentInitialize", shim_scestub_init },
    { "sceSysmoduleLoadModule", shim_scestub_init },
    { "sceSysmoduleUnloadModule", shim_scestub_init },
    { "sceRemoteplayInitialize", shim_scestub_fail },
    { "sceRemoteplayTerminate", shim_scestub_init },
    { "sem_init", shim_k_sem_init },
    { "sem_destroy", shim_k_sem_destroy },
    { "sem_post", shim_k_sem_post },
    { "sem_wait", shim_k_sem_wait },
    { "sem_timedwait", shim_k_sem_timedwait },
};

unsigned wd2_register_runtime_shims(Wd2ImportDispatcher* dispatcher) {
    if (!dispatcher) return 0;
    unsigned bound = 0;
    size_t count = sizeof(kShims) / sizeof(kShims[0]);
    for (size_t i = 0; i < count; i++) {
        bound += wd2_dispatcher_register_name(dispatcher, kShims[i].name,
                                              kShims[i].handler, NULL);
    }
    size_t nid_count = sizeof(kShimNids) / sizeof(kShimNids[0]);
    for (size_t i = 0; i < nid_count; i++) {
        bound += wd2_dispatcher_register_nid(dispatcher, kShimNids[i].name,
                                             kShimNids[i].handler, NULL);
    }
    static const struct { const char* name; Wd2ImportHandler handler; void* user; } bound_data[] = {
        { "sceErrorDialogInitialize", shim_dialog_init, &g_error_dialog },
        { "sceErrorDialogOpen", shim_error_dialog_open, &g_error_dialog },
        { "sceErrorDialogUpdateStatus", shim_dialog_status, &g_error_dialog },
        { "sceErrorDialogClose", shim_dialog_close, &g_error_dialog },
        { "sceErrorDialogTerminate", shim_dialog_terminate, &g_error_dialog },
        { "sceMsgDialogInitialize", shim_dialog_init, &g_msg_dialog },
        { "sceMsgDialogOpen", shim_msg_dialog_open, &g_msg_dialog },
        { "sceMsgDialogUpdateStatus", shim_dialog_status, &g_msg_dialog },
        { "sceMsgDialogClose", shim_dialog_close, &g_msg_dialog },
        { "sceMsgDialogTerminate", shim_dialog_terminate, &g_msg_dialog },
        { "_ZSt14_Xlength_errorPKc", shim_std_throw, "std::length_error" },
        { "_ZSt14_Xout_of_rangePKc", shim_std_throw, "std::out_of_range" },
    };
    for (size_t i = 0; i < sizeof bound_data / sizeof *bound_data; i++)
        bound += wd2_dispatcher_register_name(dispatcher, bound_data[i].name, bound_data[i].handler, bound_data[i].user);
    return bound + wd2_register_gnm_shims(dispatcher);
}
