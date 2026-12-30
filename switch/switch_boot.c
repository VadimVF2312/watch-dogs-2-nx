/*
 * Boots the game from lifted code on the Switch (tools/build_lifted_boot.py --switch).
 *
 *   sdmc:/switch/wd2/eboot.elf      decrypted user dump
 *   sdmc:/switch/wd2/data_orbis/    game data
 *   sdmc:/switch/wd2/settings.ini   optional
 *   sdmc:/switch/wd2/shaders/       compiled shaders (tools/build_shaders.py); texts of
 *                                   the ones that are missing appear in shaders/missing
 *   sdmc:/switch/wd2/boot_test.txt  optional: "MS [FLIP]" stops after MS milliseconds and
 *                                   captures the commands of frame FLIP to frame.cap; the
 *                                   last picture on the screen goes to screen.raw
 *
 * Everything is logged to sdmc:/switch/wd2/boot.log. The console shows the state until
 * the first picture is ready. Buttons keep their place: B is Cross, A Circle, Y Square,
 * X Triangle; Plus is Options, Minus the touch pad. Plus and Minus held together for a
 * second stop the program.
 */
#include <switch.h>
#include <setjmp.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "gnm_shims.h"
#include "gpu_dk.h"
#include "host_fibers.h"
#include "host_threads.h"
#include "import_dispatch.h"
#include "loader.h"
#include "native_bridge.h"
#include "orbis_libc.h"
#include "shim_registry.h"
#include "wd2_gpu.h"
#include "wd2_os.h"
#include "wd2_pad.h"
#include "wd2_libc_data.h"
#include "wd2_runtime.h"
#include "wd2_savedata.h"
#include "wd2_settings.h"
#include "wd2_vmem.h"

#define ROOT "sdmc:/switch/wd2/"
#define GUEST_STACK (8u << 20)

void* wd2_lifted_memory(size_t* size);
bool wd2_lifted_init(uint64_t base, const Wd2Image* img);
void wd2_lifted_report(void);
extern u8 __start__[]; /* load address of this program */

static Wd2Image g_img;
static Wd2ImportDispatcher g_dispatcher;
static bool g_started, g_rendering;
static u64 g_t0;

static __attribute__((noreturn)) void finish(const char* reason, int code) {
    static volatile LONG once;
    if (InterlockedExchange(&once, 1)) for (;;) Sleep(1000);
    if (g_started && code != 5) wd2_save_sync(); /* not after a crash: its lock may be held */
    printf("[boot] %s, code %d, after %llu ms\n", reason, code, (unsigned long long)(GetTickCount64() - g_t0));
    if (g_started) {
        wd2_host_threads_dump();
        wd2_gpu_dump(stdout);
        if (g_rendering) wd2_dk_dump(stdout);
        wd2_lifted_report();
    }
    wd2_vmem_dump(stdout);
    u64 used = 0;
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    printf("[boot] imports: %llu calls, %llu unhandled; memory of the process %llu MB\nBOOT END\n",
           (unsigned long long)wd2_native_bridge_dispatch_count(),
           (unsigned long long)__atomic_load_n(&g_dispatcher.unhandled_calls, __ATOMIC_RELAXED), (unsigned long long)(used >> 20));
    fflush(stdout);
    fflush(stderr);
    fsdevCommitDevice("sdmc");
    wd2_os_exit(code);
}

/* ---- crashes ---- */

alignas(16) u8 __nx_exception_stack[0x8000];
u64 __nx_exception_stack_size = sizeof __nx_exception_stack;
void __libnx_exception_handler(ThreadExceptionDump* e) {
    const u64 base = (u64)__start__;
    printf("\n*** CRASH %#x: pc +%#llx lr +%#llx sp %#llx far %#llx esr %#x\n", e->error_desc, (unsigned long long)(e->pc.x - base),
           (unsigned long long)(e->lr.x - base), (unsigned long long)e->sp.x, (unsigned long long)e->far.x, e->esr);
    for (int i = 0; i < 29; i++) printf("  x%-2d %016llx%s", i, (unsigned long long)e->cpu_gprs[i].x, i % 4 == 3 ? "\n" : "");
    printf("\n");
    u64 fp = e->fp.x;
    for (int i = 0; i < 24 && fp > 0x10000 && !(fp & 15); i++) {
        MemoryInfo m;
        u32 page;
        if (R_FAILED(svcQueryMemory(&m, &page, fp)) || !(m.perm & Perm_R)) break;
        const u64* f = (const u64*)fp;
        printf("  called from +%#llx\n", (unsigned long long)(f[1] - base));
        if (f[0] <= fp) break;
        fp = f[0];
    }
    finish("crash", 5);
}

/* ---- picture ---- */

static void leave_console(void) { consoleExit(NULL); }
static void show_frame(int32_t buffer) {
    static u64 frames, last;
    wd2_dk_flip(wd2_gnm_display_buffer(buffer));
    if (++frames % 300) return;
    const u64 now = GetTickCount64();
    printf("[boot] frame %llu, %.1f per second\n", (unsigned long long)frames, 300000.0 / (double)(now - last + 1));
    wd2_dk_dump(stdout);
    wd2_vmem_dump(stdout);
    last = now;
}
static bool start_renderer(const Wd2Settings* s) {
    static const Wd2GpuBackend backend = { wd2_dk_packet, show_frame, wd2_dk_sync };
    static const Wd2VmemPinHooks pins = { wd2_dk_hold, wd2_dk_release, wd2_dk_resume };
    const Wd2DkConfig cfg = { .next_area = wd2_gnm_next_area, .shader_dir = ROOT "shaders", .settings = *s, .before_screen = leave_console };
    if (!wd2_dk_init(&cfg)) return false;
    wd2_vmem_set_pin_hooks(&pins);
    wd2_gpu_set_backend(&backend);
    wd2_gpu_limit_fps(s->fps_limit);
    return true;
}

/* ---- controller ---- */

static PadState g_pad;
static Mutex g_pad_lock;
static HidVibrationDeviceHandle g_motors[3][2]; /* handheld, Joy-Con pair, Pro Controller */
static bool g_motors_ready[3];

static u64 pad_update(HidAnalogStickState* left, HidAnalogStickState* right, bool* connected) {
    mutexLock(&g_pad_lock);
    padUpdate(&g_pad);
    const u64 held = padGetButtons(&g_pad);
    if (left) *left = padGetStickPos(&g_pad, 0);
    if (right) *right = padGetStickPos(&g_pad, 1);
    if (connected) *connected = padIsConnected(&g_pad);
    mutexUnlock(&g_pad_lock);
    return held;
}
static void pad_read(Wd2PadInput* out) {
    static const struct { u64 from; u32 to; } map[] = {
        { HidNpadButton_B, WD2_PAD_CROSS }, { HidNpadButton_A, WD2_PAD_CIRCLE }, { HidNpadButton_Y, WD2_PAD_SQUARE }, { HidNpadButton_X, WD2_PAD_TRIANGLE },
        { HidNpadButton_L, WD2_PAD_L1 }, { HidNpadButton_R, WD2_PAD_R1 }, { HidNpadButton_ZL, WD2_PAD_L2 }, { HidNpadButton_ZR, WD2_PAD_R2 },
        { HidNpadButton_StickL, WD2_PAD_L3 }, { HidNpadButton_StickR, WD2_PAD_R3 }, { HidNpadButton_Plus, WD2_PAD_OPTIONS }, { HidNpadButton_Minus, WD2_PAD_TOUCHPAD },
        { HidNpadButton_Up, WD2_PAD_UP }, { HidNpadButton_Down, WD2_PAD_DOWN }, { HidNpadButton_Left, WD2_PAD_LEFT }, { HidNpadButton_Right, WD2_PAD_RIGHT },
    };
    HidAnalogStickState l, r;
    const u64 held = pad_update(&l, &r, &out->connected);
    for (unsigned i = 0; i < sizeof map / sizeof *map; i++)
        if (held & map[i].from) out->buttons |= map[i].to;
    out->lx = (int16_t)l.x; out->ly = (int16_t)l.y;
    out->rx = (int16_t)r.x; out->ry = (int16_t)r.y;
}
static void pad_vibrate(uint8_t large, uint8_t small) {
    const HidVibrationValue v = { .amp_low = large / 255.0f, .freq_low = 160.0f, .amp_high = small / 255.0f, .freq_high = 320.0f };
    const HidVibrationValue both[2] = { v, v };
    mutexLock(&g_pad_lock);
    const u32 style = padGetStyleSet(&g_pad);
    mutexUnlock(&g_pad_lock);
    const int i = style & HidNpadStyleTag_NpadHandheld ? 0 : style & HidNpadStyleTag_NpadJoyDual ? 1 : 2;
    if (g_motors_ready[i]) hidSendVibrationValues(g_motors[i], both, 2);
}
static void pad_start(void) {
    static const Wd2PadBackend backend = { pad_read, pad_vibrate };
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);
    g_motors_ready[0] = R_SUCCEEDED(hidInitializeVibrationDevices(g_motors[0], 2, HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld));
    g_motors_ready[1] = R_SUCCEEDED(hidInitializeVibrationDevices(g_motors[1], 2, HidNpadIdType_No1, HidNpadStyleTag_NpadJoyDual));
    g_motors_ready[2] = R_SUCCEEDED(hidInitializeVibrationDevices(g_motors[2], 2, HidNpadIdType_No1, HidNpadStyleTag_NpadFullKey));
    wd2_pad_set_backend(&backend);
}

/* ---- start ---- */

static void exit_hook(int code, int aborted) { finish(aborted ? "the game aborted" : "the game exited", code); }

static void log_import(void* user, const char* message) {
    (void)user;
    fprintf(stderr, "[import] %s\n", message);
}

/* PT_TLS: the initial values of the guest's thread-local variables. */
static void load_tls_template(const char* path) {
    struct { u32 type, flags; u64 offset, vaddr, paddr, filesz, memsz, align; } ph;
    static u8 data[4096];
    u8 eh[64];
    u64 phoff;
    u16 phentsize, phnum;
    FILE* f = fopen(path, "rb");
    if (!f) return;
    if (fread(eh, sizeof eh, 1, f) == 1) {
        memcpy(&phoff, eh + 32, 8);
        memcpy(&phentsize, eh + 54, 2);
        memcpy(&phnum, eh + 56, 2);
        for (u16 i = 0; i < phnum; i++) {
            if (fseek(f, (long)(phoff + (u64)i * phentsize), SEEK_SET) || fread(&ph, sizeof ph, 1, f) != 1) break;
            if (ph.type != 7) continue;
            if (ph.filesz && ph.filesz <= sizeof data && !fseek(f, (long)ph.offset, SEEK_SET) && fread(data, ph.filesz, 1, f) == 1)
                wd2_host_threads_set_tls_template(data, ph.filesz, ph.memsz, ph.align);
            break;
        }
    }
    fclose(f);
}

static void* game_main(void* arg) {
    (void)arg;
    const u64 stack = (u64)wd2_os_alloc_pages(GUEST_STACK), tls = wd2_host_threads_alloc_tls();
    if (!stack || !tls) finish("no memory for the main thread", 1);
    wd2_native_bridge_set_guest_fs_base(tls);
    wd2_host_threads_set_main(stack, GUEST_STACK, tls);
    const u64 top = stack + GUEST_STACK - 0x1000, block = wd2_host_build_args(top, "eboot.bin", "");
    const int64_t r = wd2_guest_enter(g_img.load_bias + g_img.entry_va, block, 0, top);
    finish("the game's entry point returned", (int)r);
}

/* Without compiled shaders the game runs, but the screen stays black. */
static unsigned count_shaders(void) {
    unsigned n = 0;
    DIR* d = opendir(ROOT "shaders");
    if (!d) return 0;
    for (struct dirent* e; (e = readdir(d));) {
        const size_t len = strlen(e->d_name);
        n += len > 5 && !strcmp(e->d_name + len - 5, ".dksh");
    }
    closedir(d);
    return n;
}

static const char* boot(void) {
    const unsigned shaders = count_shaders();
    printf("[boot] %u compiled shaders in " ROOT "shaders\n", shaders);
    if (!shaders) return "no .dksh files in " ROOT "shaders: copy the folder \"shaders\" there";
    size_t room = 0;
    void* memory = wd2_lifted_memory(&room);
    if (!memory) return "no guest memory";
    if (!wd2_image_load_into(ROOT "eboot.elf", memory, room, &g_img)) return "cannot load eboot.elf";
    if (!wd2_image_bind_imports(&g_img) || !wd2_image_apply_relocations(&g_img)) return "cannot link eboot.elf";
    if (!wd2_dispatcher_init(&g_dispatcher, &g_img)) return "cannot prepare the imports";
    wd2_dispatcher_set_logger(&g_dispatcher, log_import, NULL);
    unsigned n = wd2_register_runtime_shims(&g_dispatcher);
    wd2_native_bridge_init(&g_dispatcher);
    wd2_libc_set_guest_call2(wd2_native_guest_call2);
    wd2_libc_data_set_guest_call2(wd2_native_guest_call2);
    n += wd2_host_register_thread_shims(&g_dispatcher);
    n += wd2_host_register_fiber_shims(&g_dispatcher);
    load_tls_template(ROOT "eboot.elf");
    if (!wd2_lifted_init(g_img.load_bias, &g_img)) return "cannot install the lifted code";
    printf("[boot] ready after %llu ms, %u imports provided\n", (unsigned long long)(GetTickCount64() - g_t0), n);
    g_started = true;
    Wd2ThreadHandle t;
    if (wd2_os_thread_start(&t, 16u << 20, true, game_main, NULL)) return "cannot start the main thread";
    return NULL;
}

int main(void) {
    g_t0 = GetTickCount64();
    consoleInit(NULL);
    printf("Watch Dogs 2\n\nLoading. The first picture takes a while.\nLog: " ROOT "boot.log\nPlus and Minus together: stop\n");
    consoleUpdate(NULL);
    pad_start();

    static char out_buffer[1 << 16];
    freopen(ROOT "boot.log", "w", stdout);
    setvbuf(stdout, out_buffer, _IOLBF, sizeof out_buffer);
    dup2(fileno(stdout), fileno(stderr));

    unsigned long long limit = 0, flip = 0;
    FILE* f = fopen(ROOT "boot_test.txt", "r");
    if (f) {
        fscanf(f, "%llu %llu", &limit, &flip);
        fclose(f);
    }
    if (flip) wd2_gnm_capture_frame(flip, ROOT "frame.cap");

    Wd2Settings settings;
    wd2_settings_defaults(&settings);
    wd2_settings_load(&settings, ROOT "settings.ini", stdout);
    wd2_settings_print(&settings, stdout);
    const Wd2Resolution size = wd2_settings_resolution(&settings, appletGetOperationMode() == AppletOperationMode_Console);
    char options[64];
    snprintf(options, sizeof options, "-resolution %ux%u", size.width, size.height);

    Wd2RuntimeConfig cfg = { .log_path = ROOT "wd2_runtime.log", .host_data_orbis_dir = ROOT "data_orbis" };
    wd2_runtime_init(&cfg);
    wd2_vfs_mount("/app0", ROOT "data_orbis");
    mkdir(ROOT "user", 0777);
    wd2_vfs_set_user_root(ROOT "user");
    if (!wd2_vfs_set_command_line(options)) printf("[boot] cannot write the game options; the picture stays 1920x1080\n");
    wd2_runtime_set_exit_hook(exit_hook);
    wd2_host_threads_init();

    g_rendering = start_renderer(&settings);
    if (!g_rendering) printf("[boot] no renderer: the game runs without a picture\n");
    const char* error = boot();
    if (error) finish(error, 1);
    const u64 end = GetTickCount64() + limit;
    const u64 stop = HidNpadButton_Plus | HidNpadButton_Minus;
    u64 stop_since = 0;
    while (appletMainLoop()) {
        if ((pad_update(NULL, NULL, NULL) & stop) != stop) stop_since = 0;
        else if (!stop_since) stop_since = GetTickCount64();
        else if (GetTickCount64() - stop_since >= 1000) finish("stopped by the player", 0);
        if (limit && GetTickCount64() >= end) {
            if (g_rendering) wd2_dk_save_screen(ROOT "screen.raw");
            finish("time limit", 0);
        }
        Sleep(16);
    }
    finish("closed", 0);
}
