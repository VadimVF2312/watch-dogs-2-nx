# Status — bootstrap / analysis / loader / dispatch

Date: 2026-12-30 (local workspace). **Not a playable port. The recompiled game boots to
its title screen on a PC and, as an NRO, in the Eden emulator, where frames are captured and drawn on
the PC. No real Switch was tested.**

## Recompiler prototype

**The game boots to its title screen from lifted code on the PC**, without executing any original
x86-64 game code, at about 30 fps and with an identical picture. 39,779 functions are involved.
Guest memory can be anywhere in a 39-bit address space, as Horizon requires, at no cost per access.

`tools/wd2_lift.py` emits C for 247,639 of 247,657 functions. Two samples of 3,000 functions plus
3,703 single instructions match the original code on a PC and on an emulated Cortex-A57 with no
mismatches. Details, limits and usage: `docs/LIFTER.md`.

## Switch layer

`loader/wd2_os.h` separates the kernel shims from the operating system. Threads, mutexes, conditions,
event flags, semaphores and fibers are the same code on both platforms; `wd2_os_windows.c` and
`wd2_os_switch.c` supply the primitives, `native_switch.S` the fiber switch.

- **Memory** (`runtime/src/wd2_vmem_switch.h`): a pool from the heap (at most 3 GB, 640 MB stay for the
  C library), mapped in 16 KB pages at arena addresses with `svcMapProcessCodeMemory`. Protection
  changes are ignored: guest memory is always readable and writable.
- **Threads**: all at priority 0x3B, the only one Horizon time-slices, on cores 0-2.
- `switch/switch_boot.c` runs the game; `wd2_switch_layer.nro` and `wd2_layer_smoke` run the layer test.
- **Settings**: `switch/settings.ini` (`runtime/src/wd2_settings.c`). The Switch renderer uses
  resolution (handheld and docked), frame limit, vsync, upscaling, textures and anisotropy;
  `shadows` is read but not wired yet.
- **Switch renderer** (`switch/gpu_dk.c`, deko3d): draws the GNM/GCN workload on the console with
  DKS. Shaders are translated to DKS and cached (`wd2_gcn_translate_cached`, `tools/build_shaders.py`);
  the saved title frame in Eden matched the PC reference pixel for pixel, and the presentation
  shaders are separate. `wd2_switch_replay.nro` replays `frame.cap`. It has not been run on a
  real console. The last live run in Eden was before the shader cache and deferred labels:
  about 18 fps on loading, not at the title after 115 s, no picture, 8 shaders missing. The
  current NRO was rebuilt after those fixes but not re-run in Eden (Eden 0.2.1 crashes on any
  deko3d program; earlier checks used a patched test copy).

Result in Eden: about 40 threads, title screen, no call into original code, no crash. It is slower than
on the PC: the title screen needs about 85 s instead of about 20 s. Memory use peaks at 1,429 MB of the
2,016 MB pool, plus the program and the C library.

Two differences between the platforms were found this way. `wchar_t` has 2 bytes on the PS4 and Cygwin but
4 on Switch, so the C library's wide functions are not used any more (text had the wrong font shader).
Eden computes `FRINTX` wrongly, so lifted code rounds with `FRINTI`, which is equivalent here.

## Boot trace on the PC host

The original x86-64 code runs natively on a Windows/Cygwin PC in
`wd2_host_runner` (tracing backend: `loader/host_runner_main.c`,
`native_bridge.c`, `native_trampoline.S`, `host_threads.c`, `host_fibers.c`).
This is a way to learn what the game needs from the OS and to test the shims.
**It does not run on Switch**: there the lifted code has to be used instead.

Reached so far (8 of 8 runs of 40 s, no exception, no hang):

- engine start-up, about 40 guest threads, fibers, Wwise audio initialisation;
- all archives open and stream, including the `san_francisco` world cache;
- the start-up video phase ends and the main loop runs once per frame;
- the renderer submits about 50 draws and 90 dispatches per frame and flips at a
  steady 30 fps, the rate the game asks for with `sceVideoOutSetFlipRate(1)`.

By default nothing is drawn: the null GPU (`runtime/src/wd2_gpu.c`, bound by
`loader/gnm_shims.c`) walks the graphics queue and the compute rings and performs
only what the CPU can observe: labels, timestamps, memory waits, semaphores, DMA
copies and flips. `--render` attaches the host renderer below.

`sceGnm*` packet builders store their arguments in a NOP packet
(`WD2_GNM_MAGIC`), not in Sony's packet layout, so the renderer can read them back.

**Current state:** with scripted input the game goes from the title through the menu and
"New Game" into the first mission; see the next section.

## First run of the game on a Switch (log of 2026-12-30)

The user's `boot.log`: the game started, opened its archives, and flipped 1,800 frames at up to 30 fps with a pool of
2,016 MB. Two problems:

- all 115 shaders used were "not compiled yet": no matching `.dksh` in `sdmc:/switch/wd2/shaders`, so nothing
  was drawn. The program now stops at the start and says so in the log if that folder has no `.dksh`;
- it stopped at `0x2911020`, a virtual method that no trace had seen. The NRO is now built with `--all`:
  247,654 of 247,657 functions, 281 MB. That leaves an estimated 1,850 MB for the pool. This NRO has not been run.

## First mission (PC, original code)

```bash
wd2_host_runner eboot.elf data_orbis --threads --base 0x200000000 --max-ms 146000 \
  --press "28000:4000,35000:2000,..."      # time in ms : buttons in hex [: hold in ms]
```

Title, news, main menu, New Game, loading, then the mission "Infiltrate the ctOS data center" with HUD
and control hints. 146-170 s runs with the null GPU end without an exception at about 30 fps.

What it took: a Pad layer (`runtime/src/wd2_pad.c`), save data in a file (`wd2_savedata.c`), real C++
library data objects and number formatting (`wd2_libc_data.c`), offline answers for PSN and dialogs,
multi-draw indirect, and `DS_SWIZZLE_B32` in pixel shaders.

**Open: the 3D world is black.** 2D is right, and the renderer skips nothing. Findings:

- the frame has about 450 shadow draws, but no opaque draws for the main camera, so the depth buffer
  stays empty. The game does not submit them; the reason is not known;
- 49 objects go through box occlusion queries and are drawn later with `SET_PREDICATION`, which the
  renderers ignore. Queries used to answer "0 samples"; they now always answer "visible" (nothing is
  counted). That did not bring the world back;
- three indirect draws per frame have zero instances (their arguments come from memory);
- not the cause alone: with the null GPU the exposure buffer (`0xc100c00200`) becomes infinite. A frame
  with a normal value put in, and live runs that execute the compute shaders, are black too;
- images drawn by the GPU are not written back to guest memory. The depth pyramid (1024x512 to 1x1)
  has no reader among the shaders of the frame; whether the CPU reads it is not checked.

**Open: memory.** The game maps 3,700 MB in the mission (`[vmem]` line at the end of a run), more than the
3,072 MB that the Switch memory pool can have.

Debug options: `--render-from FLIP[:MS]` renders from a flip on (with MS only compute shaders until that
time), `WD2_VK_STATS=DRAW` with `wd2_gpu_replay --dump DIR` prints value ranges of the targets.

## Host renderer (PC, Vulkan)

First picture: the title screen (frame 650) is drawn correctly from a capture:
52 draws, 82 dispatches, 0 skipped, nothing reported by the validation layer.
There is no reference image from a console to compare colours with.

- `runtime/src/wd2_gcn.c`: GCN2 shader binary -> GLSL 4.60, one lane per invocation;
  shaderc turns the text into SPIR-V. The Switch side reuses the same translator with a cached
  DKS/DKSH output path (`switch/gpu_dk.c`).
- `runtime/src/wd2_tile.c`: linear, 1D and 2D surface layouts.
- `loader/gpu_vk.c`: imports guest memory into Vulkan and runs draws and dispatches.
- `wd2_host_runner --capture FLIP FILE` saves one frame,
  `wd2_gpu_replay FILE OUT.png [--dump DIR] [--repeat N] [--validate]` draws it.
- `wd2_host_runner --render DIR EVERY` draws the running game and saves every Nth
  frame as PNG. Built only with Cygwin and the Vulkan SDK (`VULKAN_SDK`).

Live runs of 50 s reach frame 360 without errors. They show the Ubisoft start-up
video and then the loading console, both correct. Some video frames look like a 1-bit
raster; the luma plane decoded by the game already has it. Known problems:

- slow: about 13 frames per second at first, 3.6 later. Every operation is submitted
  and waited for. The live run has not reached the title screen yet;
- there is no window, only PNG files;
- not supported: tessellation and geometry shaders, embedded shaders, real MSAA.
  GPU-drawn images are not written back to guest memory;
- the 2D bank/pipe layout is tested for overlaps, not against real console data.

Facts learned: literal SMRD offsets count dwords, not bytes; an explicit linear
pitch is used as given (the video is 2880 bytes wide, not padded to 256); macro tile width
includes the bank aspect; a 64-bit encoded `v_mov` can negate its source.

Bug worth remembering: `sceKernelWaitEventFlag` had its clear modes swapped
(`0x10` = clear all, `0x20` = clear the waited bits). Job workers share one flag,
so wake-ups were lost and about one boot in several hung.

## Done

- **Reproducible analysis pipeline** (`tools/run_pipeline.py`):
  `analyze_eboot.py` → `parse_sce_tables.py` → `resolve_nids.py` → `export_recomp_inputs.py` → `index_data_orbis.py`.
- **Dump inventory**: `eboot.elf` 118,230,466 B, SHA256
  `0AF97B449D52F1DCBCC419E766A4C962BC86F06D27471AB52913573250966414`,
  entry `0x2850`, 11 segments; `PT_LOAD` RX `0x0` (filesz `0x5F8FCD4`),
  `PT_SCE_RELRO` `0x5F90000`, `PT_LOAD` RW `0x6428000`
  (filesz `0x7E168`, memsz `0x3C36B0`), `PT_GNU_EH_FRAME` `0x5DAC180`
  (filesz `0x1E3B54`), TLS filesz 4 / memsz 96.
- **SCE tables decoded** (`analysis/sce_tables.json`, `symbols_nid.json`,
  `jmprel_import_slots.json`): 57 needed modules, 59 import libs, 0 exports,
  813 symbols, 790 JMPREL slots, 525,379 RELA
  (518,658 `R_X86_64_RELATIVE`, 6,699 type 1, 22 type 6 → 6,721 symbolic).
  `<NID>#<base64 lib index>#<link token>` suffix decoded: 811/813 symbols
  assigned to an import library and category; all 790 JMPREL slots mapped.
- **NID → name resolution** (`tools/resolve_nids.py`, Orbis SHA-1 salt hash):
  wordlists = pinned `pedrocluis/sce-elf` `sce.txt`+`libc.txt` (MIT/Apache-2.0)
  plus `third_party/sce-elf-names/extra_verified.txt` (160 names, hash-verified)
  = 5,063 hashed names, 0 collisions.
  - 709/811 unique NIDs resolved; **706/790 JMPREL slots (89.4%)** named.
  - 100% named: `libSceGnmDriver` 81/81, `libSceNet` 37/37, `libSceHttp` 28/28,
    `libSceFios2` 24/24, `libSceNpUtility` 12/12, `libSceAjm` 10/10,
    `libSceSsl` 10/10, `libScePlayGo` 10/10, `libSceNpWebApi` 9/9,
    `libSceNpParty` 8/8, `libScePad` 7/7, `libSceAudioOut/AudioIn`,
    `libSceSaveData`, `libSceSystemService`, `libSceUserService`, dialogs.
  - Remaining 84 JMPREL slots: `libSceNpToolkit` 68, `libc` 11, `libSceShareUtility` 3, `libScePosix` 1, `libSceFiber` 1.
  - Details: `docs/NID_STATUS.md`, `analysis/unknown_nids.txt`.
- **Host loader + relocator + import dispatcher** (`loader/`):
  - Maps PT_LOAD + PT_SCE_RELRO into a 108,969,984-byte zero-filled guest image
    (BSS zeroed), applies all 525,379 RELA entries (0 unhandled), patches all
    790 JMPREL slots to synthetic stubs `0x10000000000 + sym_index*16`.
  - `wd2_loader_probe`: reloads the real dump, verifies 790/790 slot integrity
    against the dispatcher (RC 0, gcc `-Wall -Wextra -Wpedantic` clean).
  - `wd2_dispatcher_smoke`: 27/27 checks pass — real handlers dispatched for
    `strlen`, `memcpy`, `sceKernelGetProcessTime`; unresolved imports log a
    structured fallback line and return 0; invalid/misaligned stubs rejected.
  - CMake host build (`CMakeLists.txt`, targets `wd2_loader_probe`,
    `wd2_dispatcher_smoke`) builds cleanly with Ninja + GCC 16.2.
- **FAT32 split support for >4 GiB game files** (`tools/split_fat32.py`,
  `runtime/src/wd2_split_file.c`, `runtime/src/stubs_fios2.c`,
  `loader/shim_registry.c`, `docs/FAT32_SPLIT.md`):
  - Only `data_orbis/worlds/san_francisco/san_francisco.dat` exceeds the FAT32
    limit (7,822,942,107 B). Split locally into `out/fat32_split/data_orbis/...`:
    `san_francisco.dat.part000` 4,294,901,760 B, `.part001` 3,528,040,347 B
    (chunk 0xFFFF0000), plus `.wd2split` manifest. Original dump untouched.
  - `wd2_split_*` layer exposes parts as one contiguous read-only file with
    64-bit offsets and boundary-crossing reads; plain files fall back to stdio.
  - Fios2 shim rewritten around it (all 24 imported `libSceFios2` functions:
    open/read/seek/tell/getsize/stat/pread+op/pwrite-reject/DH dir listing);
    `wd2_register_runtime_shims()` binds them to the dispatcher by name.
  - Verified: `split_fat32.py --verify-manifest ... --original ...` PASS
    (whole SHA-256 `9b329ea9017175c78f36911cf72cec97f17a2fc63bf3e75644608b64b8e07d18`,
    identical to original); `wd2_split_smoke` **79/79 checks pass** on synthetic
    files and on the real split file around the `0xFFFF0000` boundary through
    both the C API and dispatched Fios2 stubs (`/app0/worlds/.../san_francisco.dat`
    reports size 7,822,942,107 as one file).
- **Switch/Horizon cross-build** (`switch/`):
  - `switch/CMakeLists.txt` + `switch/switch_main.c` built with devkitA64 +
    libnx via `$DEVKITPRO/cmake/Switch.cmake` → AArch64 static-PIE ELF and
    `wd2_switch_probe.nro` (542,917 B, valid `NRO0` homebrew header, SHA256
    `9c3a8af2a201dd143fdb32a0cc7432c1eb87912495bb7b1609216c417a0a56de`).
    Local copy: `dist/wd2_switch_probe.nro` (git-ignored; not committed).
  - On target it mounts SD, loads `sdmc:/switch/wd2/eboot.elf`, runs the same
    parse/relocate/dispatch checks, registers the Fios2 shims and tries to open
    the split world archive as one file, then waits for Plus/B.
    Needs ~230 MB free heap → launch via title override, not album applet.
    Passes in the Eden emulator; not run on real hardware.
- **Static-analysis tooling**:
  - `tools/make_normalized_elf.py`: SCE ELF → standard x86-64 `ET_EXEC` with
    `.text`/`.eh_frame`/`.relro`/`.data`/`.bss`, guest VAs preserved; verified
    with GNU objdump disassembling entry `0x2850`.
  - `tools/ghidra/LabelImports.java` + `tools/ghidra/README.md`: headless
    post-script labeling all JMPREL slots from `analysis/imports.csv`.
- **Runtime shims** (`runtime/`): 
  - `libSceFios2` file subset (see above). Async reads now post their completion
    callback to a separate guest thread; without it streaming never finished.
  - Guest memory (`wd2_vmem.c`): one reserved arena with a 16 KiB page map;
    direct/flexible/reserved memory, fixed maps, batch map, query, protect.
  - `libkernel` files, time and memory; `libc` printf/scanf family, `qsort`.
  - `/app0` is read-only; saves and other paths go to a separate user directory.
  - Threads, mutexes, conditions, event flags, semaphores, fibers (PC and Switch);
    PlayGo ("fully installed") and paced, silent AudioOut.
  - Null GPU and VideoOut (see above). Ajm, SaveData, NP and network are still
    unhandled; Pad reports no controller. Generated NID name table
  (`wd2_nid_names_generated.c`), module/category map (`wd2_ps4_modules.h`), log
  file support.

## Not done (required for an actual port)

- A run on a real Switch. Open there: whether the process may use the code-memory calls, how much memory
  is free, and the speed. The boot set is 50 MB of AArch64 code, the whole game about 270 MB.
- A complete renderer (see its known problems above), and shims for Ajm, Pad, SaveData, NP and network; sound output on Switch.
- A Switch renderer: the GNM and GCN translation exists only for Vulkan on a PC.
- Disrupt `.fat/.dat` unpacking/streaming/repacking.
- Memory/performance downscale.

## Checks (2026-12-30)

| Program | Result |
|---|---|
| `wd2_loader_probe` | 790/790 slots, exit 0 |
| `wd2_dispatcher_smoke` | 27/27 |
| `wd2_split_smoke --real` (7.8 GB archive) | 79/79 |
| `wd2_runtime_smoke` (memory, printf, files, Fios callback, null GPU, tiling, shader translation, wide text, settings) | 62/62 |
| `wd2_layer_smoke` on the PC | 19/19 |
| `tools/run_lift_test.py --count 3000`, seeds 5 and 77 | 0 mismatches, x86-64 and AArch64 |
| `wd2_lifted_runner`, 4 runs with different memory layouts | title screen, 0 calls into original code |
| `wd2_layer_smoke` on the PC and `wd2_switch_layer.nro` in Eden | 19/19 each |
| Lifter self-test NRO in Eden | 79,546 cases of 6,703 functions, 0 mismatches |
| `wd2_boot.nro` in Eden, 115 s | title screen (2,870 flips), 0 calls into original code; frame 2,450 equals the PC frame outside the pulsing button |

Not covered by an automated test: the callback thread itself (exercised only by the boots).

## Next concrete steps

1. Run the layer test, replay and `wd2_boot.nro` on the console (title override, log files and
   `shaders/missing` back). See `docs/NEXT_SESSION.md`.
2. Switch renderer: wire `shadows`, measure speed on hardware, fix what the log shows.
3. Controller input (`scePad*`) on the host and via HID on Switch, to move past the title screen.
4. Offline answers for Ajm audio decoding, SaveData, NP and network calls.
5. Host renderer: batch submissions for speed, show a window.
