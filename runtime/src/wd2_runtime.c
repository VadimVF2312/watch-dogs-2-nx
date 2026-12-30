#include "wd2_runtime.h"
#include <stdio.h>
#include <string.h>

static Wd2RuntimeConfig g_cfg;
static FILE* g_log;
static Wd2ExitHook g_exit_hook;

void wd2_runtime_set_exit_hook(Wd2ExitHook hook) {
    g_exit_hook = hook;
}

void wd2_runtime_request_exit(int code, int aborted) {
    if (g_log) {
        fprintf(g_log, "[wd2] process %s code=%d\n", aborted ? "abort" : "exit", code);
        fflush(g_log);
    }
    if (g_exit_hook) g_exit_hook(code, aborted);
}

static void wd2_log(const char* msg) {
    if (g_log) {
        fputs(msg, g_log);
        fputc('\n', g_log);
        fflush(g_log);
    }
}

SceResult wd2_runtime_init(const Wd2RuntimeConfig* cfg) {
    if (cfg) g_cfg = *cfg;
    if (g_cfg.log_path && g_cfg.log_path[0]) {
        g_log = fopen(g_cfg.log_path, "wb");
    }
    wd2_log("[wd2] runtime init");
    if (g_cfg.host_data_orbis_dir) {
        wd2_log("[wd2] data_orbis mounted (logical)");
    }
    return SCE_OK;
}

void wd2_runtime_shutdown(void) {
    wd2_log("[wd2] runtime shutdown");
    if (g_log) {
        fclose(g_log);
        g_log = NULL;
    }
}

uint64_t wd2_orbis_unresolved(uint16_t module_id, uint64_t nid, uint64_t* args, unsigned arg_count, void* guest_retaddr) {
    (void)args;
    (void)arg_count;
    if (g_log) {
        fprintf(g_log, "[wd2] UNRESOLVED import module=%u nid=0x%llx ret=%p\n",
                (unsigned)module_id,
                (unsigned long long)nid,
                guest_retaddr);
        fflush(g_log);
    }
    /* Safe default: return SCE_OK. Many functions require specific nonzero codes;
       this must be replaced by per-NID stubs as traces are collected. */
    return 0;
}

static char g_mount_guest[64];
static char g_mount_host[1024];

SceResult wd2_vfs_mount(const char* guest_mount, const char* host_path) {
    if (!guest_mount || !host_path) return -1;
    strncpy(g_mount_guest, guest_mount, sizeof(g_mount_guest) - 1);
    strncpy(g_mount_host, host_path, sizeof(g_mount_host) - 1);
    g_mount_guest[sizeof(g_mount_guest) - 1] = 0;
    g_mount_host[sizeof(g_mount_host) - 1] = 0;
    return SCE_OK;
}

static char g_user_root[1024] = "wd2_userdata";

void wd2_vfs_set_user_root(const char* host_path) {
    if (host_path) snprintf(g_user_root, sizeof(g_user_root), "%s", host_path);
}

static char g_cmdline_path[1100];

int wd2_vfs_set_command_line(const char* options) {
    g_cmdline_path[0] = 0;
    if (!options || !options[0]) return 1;
    char path[sizeof g_cmdline_path];
    snprintf(path, sizeof path, "%s/cmdline.txt", g_user_root);
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    const int ok = fputs(options, f) >= 0;
    if (fclose(f) || !ok) return 0;
    memcpy(g_cmdline_path, path, sizeof path);
    return 1;
}

/*
 * /app0/data_orbis/x, /app0/x and relative paths -> read-only game data mount.
 * Every other absolute path (/savedata0, /temp0, ...) -> writable user root.
 */
static const char* vfs_resolve(const char* p, char* out, size_t out_sz, int write) {
    if (!p || !out || out_sz == 0) return NULL;
    for (const char* q = strstr(p, ".."); q; q = strstr(q + 2, "..")) {
        if ((q == p || q[-1] == '/' || q[-1] == '\\') && (!q[2] || q[2] == '/' || q[2] == '\\'))
            return NULL; /* never leave the mounts */
    }
    int app = p[0] != '/' || strncmp(p, "/app0", 5) == 0;
    int n;
    if (app) {
        if (write) return NULL;
        if (strncmp(p, "/app0", 5) == 0) p += 5;
        while (*p == '/') p++;
        if (strncmp(p, "data_orbis/", 11) == 0) p += 11;
        if (g_cmdline_path[0] && !strcmp(p, "cmdline.txt")) n = snprintf(out, out_sz, "%s", g_cmdline_path);
        else
        n = g_mount_host[0] ? snprintf(out, out_sz, "%s/%s", g_mount_host, p)
                            : snprintf(out, out_sz, "%s", p);
    } else {
        n = snprintf(out, out_sz, "%s%s", g_user_root, p);
    }
    return n >= 0 && (size_t)n < out_sz ? out : NULL;
}

const char* wd2_vfs_resolve(const char* guest_path, char* out, size_t out_sz) {
    return vfs_resolve(guest_path, out, out_sz, 0);
}

const char* wd2_vfs_resolve_write(const char* guest_path, char* out, size_t out_sz) {
    return vfs_resolve(guest_path, out, out_sz, 1);
}
