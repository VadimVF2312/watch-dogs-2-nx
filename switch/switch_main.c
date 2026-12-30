/*
 * Horizon (Nintendo Switch) bootstrap probe for the Watch Dogs 2 PS4 ->
 * Switch static-recompilation effort.
 *
 * It loads a user-supplied (legally owned) eboot.elf from the SD card,
 * runs the same SCE parser / guest-memory relocation model / import
 * dispatcher as the host probe, and prints coverage on the console.
 *
 * It is not a playable port. Built with WD2_LIFT_DIR it also runs a sample of
 * lifted game functions as a self-test (switch_lift_test.c).
 *
 * Expected SD layout:
 *   sdmc:/switch/wd2/eboot.elf      (decrypted user dump, not shipped here)
 *   sdmc:/switch/wd2/data_orbis/    (optional for this probe)
 *   sdmc:/switch/wd2/settings.ini   (optional: graphics and resolution, see switch/settings.ini)
 *   sdmc:/switch/wd2/auto           (optional: write to probe.txt there and exit at once)
 *
 * The 109 MB guest-memory model plus 118 MB raw file need ~230 MB free heap;
 * launching via title override (full app memory) is recommended over applet
 * (album) mode. A future loader will stream segments to cut peak memory.
 */
#include <switch.h>
#include "loader.h"
#include "import_dispatch.h"
#include "shim_registry.h"
#include "orbis_fios2.h"
#include "wd2_runtime.h"
#include "wd2_settings.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define WD2_SWITCH_EBOOT "sdmc:/switch/wd2/eboot.elf"
#define WD2_SWITCH_DATA  "sdmc:/switch/wd2/data_orbis"
#define WD2_SWITCH_SETTINGS "sdmc:/switch/wd2/settings.ini"
#define WD2_SWITCH_LOG   "sdmc:/switch/wd2/wd2_runtime.log"

static bool g_auto;

#ifdef WD2_HAVE_LIFTED
int wd2_switch_lift_test(const char* eboot);
#endif

static void wait_for_exit(void) {
    if (g_auto) return;
    PadState pad;
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
    consoleUpdate(NULL);
    for (;;) {
        padUpdate(&pad);
        u64 down = padGetButtonsDown(&pad);
        if (down & (HidNpadButton_Plus | HidNpadButton_B)) break;
        consoleUpdate(NULL);
        svcSleepThread(16000000LL); /* 16 ms */
    }
}

int main(int argc, char** argv) {
    consoleInit(NULL);
    g_auto = access("sdmc:/switch/wd2/auto", F_OK) == 0;
    if (g_auto) freopen("sdmc:/switch/wd2/probe.txt", "w", stdout);
    printf("WD2 recomp bootstrap probe (Switch/Horizon, AArch64)\n");
    printf("Bootstrap only: the game itself is NOT started.\n\n");

    Result rc = fsdevMountSdmc();
    if (R_FAILED(rc)) {
        printf("fsdevMountSdmc failed: 0x%08x\n", (unsigned)rc);
    }

    /* Read and checked only: there is no Switch renderer to apply them yet. */
    Wd2Settings settings;
    wd2_settings_defaults(&settings);
    if (wd2_settings_load(&settings, WD2_SWITCH_SETTINGS, stdout) < 0)
        printf("No settings.ini, using defaults.\n");
    wd2_settings_print(&settings, stdout);
    const bool docked = appletGetOperationMode() == AppletOperationMode_Console;
    const Wd2Resolution res = wd2_settings_resolution(&settings, docked);
    printf("Mode: %s, resolution %ux%u\n", docked ? "docked" : "handheld", res.width, res.height);

    const char* eboot_path = (argc > 1 && argv[1] && argv[1][0]) ? argv[1] : WD2_SWITCH_EBOOT;
    const char* data_dir = (argc > 2 && argv[2] && argv[2][0]) ? argv[2] : WD2_SWITCH_DATA;

    Wd2RuntimeConfig cfg = {0};
    cfg.log_path = WD2_SWITCH_LOG;
    cfg.host_data_orbis_dir = data_dir;
    wd2_runtime_init(&cfg);
    wd2_vfs_mount("/app0", data_dir);

    printf("eboot: %s\n", eboot_path);
    Wd2Image img;
    if (!wd2_image_load(eboot_path, &img)) {
        printf("FAILED to load ELF (missing file or out of memory).\n");
        printf("Put your own eboot.elf at %s\n", WD2_SWITCH_EBOOT);
        goto done;
    }
    printf("File size: %zu  Entry VA: 0x%llx\n",
           img.raw_size, (unsigned long long)img.entry_va);
    printf("Mapped guest image: %zu bytes (span 0x%llx)\n",
           img.mapped_size, (unsigned long long)img.image_span);

    if (!wd2_image_bind_imports(&img)) {
        printf("FAILED to bind SCE imports.\n");
        wd2_image_free(&img);
        goto done;
    }
    printf("Symbols: %u  JMPREL slots: %u  RELA entries: %llu\n",
           img.symbol_count, img.import_slot_count,
           (unsigned long long)img.rela_count);

    int reloc_ok = wd2_image_apply_relocations(&img) ? 1 : 0;
    printf("RELA applied: relative=%llu import=%llu unhandled=%llu\n",
           (unsigned long long)img.reloc_relative_applied,
           (unsigned long long)img.reloc_import_applied,
           (unsigned long long)img.reloc_unhandled);

    Wd2ImportDispatcher dispatcher;
    int dispatcher_ok = wd2_dispatcher_init(&dispatcher, &img) ? 1 : 0;
    if (dispatcher_ok) {
        printf("Dispatcher: %u PLT symbols, %u resolved names (%.1f%%)\n",
               dispatcher.plt_binding_count, dispatcher.resolved_plt_count,
               dispatcher.plt_binding_count
                   ? 100.0 * (double)dispatcher.resolved_plt_count /
                         (double)dispatcher.plt_binding_count
                   : 0.0);
        unsigned shim_bindings = wd2_register_runtime_shims(&dispatcher);
        printf("Runtime shims registered: %u (Fios2 + FAT32 split-file layer)\n",
               shim_bindings);
    }

    /* FAT32 split archive check: the Fios2 shim should expose
     * san_francisco.dat.wd2split + .part000/.part001 as one 7.8 GB file. */
    {
        const char* guest_archive = "/app0/worlds/san_francisco/san_francisco.dat";
        SceFiosFH fh = 0;
        int32_t rc = sceFiosFHOpenSync(NULL, &fh, guest_archive, NULL);
        if (rc == SCE_OK) {
            SceFiosSize sz = sceFiosFHGetSize(fh);
            printf("Split archive as one file: %s = %lld bytes\n", guest_archive,
                   (long long)sz);
            sceFiosFHCloseSync(NULL, fh);
        } else {
            printf("Split archive not opened (rc=%d): %s\n", (int)rc, guest_archive);
        }
    }

    unsigned failures = 0;
    for (uint32_t i = 0; i < img.import_slot_count; i++) {
        const Wd2ImportSlot* sl = &img.import_slots[i];
        uint64_t in_mem = 0;
        if ((uint64_t)sl->slot_va + 8 > (uint64_t)img.mapped_size) {
            failures++;
            continue;
        }
        memcpy(&in_mem, img.mapped + (size_t)sl->slot_va, 8);
        Wd2ImportBinding* binding =
            dispatcher_ok ? wd2_dispatcher_find_by_stub(&dispatcher, sl->stub_addr) : NULL;
        if (in_mem != sl->stub_addr || !binding || binding->symbol_index != sl->sym_index) {
            failures++;
        }
    }
    printf("Slot integrity: %u/%u verified\n",
           img.import_slot_count - failures, img.import_slot_count);
    reloc_ok = reloc_ok && (failures == 0);
    printf("\n%s\n", (reloc_ok && dispatcher_ok) ? "BOOTSTRAP PROBE: PASS" : "BOOTSTRAP PROBE: FAIL");

    if (dispatcher_ok) wd2_dispatcher_shutdown(&dispatcher);
    wd2_image_free(&img);

#ifdef WD2_HAVE_LIFTED
    consoleUpdate(NULL);
    printf("LIFTED CODE: %s\n", (const char*[]){"NOT RUN", "FAIL", "PASS"}[wd2_switch_lift_test(eboot_path) + 1]);
#endif

done:
    wd2_runtime_shutdown();
    printf("\nPress Plus or B to exit.\n");
    wait_for_exit();
    consoleExit(NULL);
    return 0;
}
