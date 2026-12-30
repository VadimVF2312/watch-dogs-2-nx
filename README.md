# WD2 Recomp — Watch Dogs 2 (PS4) -> Nintendo Switch bootstrap

**Status: research prototype. Not a playable port.**
On a PC the original code now runs through the title, the menu and "New Game" into the first
mission (HUD and hints are drawn; **the 3D world is still black**). Recompiled code gets there on the PC as well, and the
Switch NRO contains the same functions. On a Switch
an earlier NRO ran the start-up for 1,800 frames at 30 fps with a black screen: no compiled shaders were found
on the card, and a function was missing (now all are included). The mission needs more memory than the console
gives (`docs/STATUS.md`). Input and saves work on the PC; there is no sound and no network.

This workspace targets **Watch Dogs 2 (CUSA04295, v01.18, PS4)** for eventual
static recompilation to **Nintendo Switch (AArch64 / Horizon OS, libnx homebrew)**.
It was built from inspection of the legally owned local dump at
`D:\games\WD2\[CUSA04295] [Game] [v01.18] WATCH_DOGS® 2\`.

> Legal: use only with your own dump. No DRM circumvention, no proprietary
> Sony SDKs/keys, no game data or extracted assets in this repository.

## What is actually working now

1. **Reproducible dump analysis** (`tools/run_pipeline.py`)
   - Parses `eboot.elf`: 118,230,466 bytes, SHA256
     `0AF97B449D52F1DCBCC419E766A4C962BC86F06D27471AB52913573250966414`,
     entry `0x2850`, 11 segments.
   - Decodes SCE dynamic tables: 57 needed modules, 59 import libs, 0 exports,
     813 dynsym entries, 790 JMPREL slots, 525,379 RELA entries.
   - Decodes `<NID>#<base64 import-lib index>#<link token>` symbol names:
     811/813 symbols assigned to their import library/category.
2. **NID -> human name resolution by hashing open wordlists** (`tools/resolve_nids.py`)
   - Uses pinned `pedrocluis/sce-elf` wordlists (MIT/Apache-2.0, 4,905 names)
     plus 160 hash-verified additions: 5,063 hashes.
   - **706/790 JMPREL slots (89.4%) resolved**, 0 collisions.
   - `libSceFios2` **24/24**, `libSceGnmDriver` **81/81**, `libSceNet` 37/37,
     `libSceHttp` 28/28, `libScePosix` 40/41, `libSceAudioOut/AudioIn/Ajm`,
     `Pad`, `SaveData`, dialogs, `SystemService`/`UserService` are named.
   - Remaining 84 are tracked in `analysis/unknown_nids.txt`: `libSceNpToolkit` 68, `libc` 11, `libSceShareUtility` 3, `libScePosix` 1, `libSceFiber` 1.
   - Details: `docs/NID_STATUS.md`.
3. **Host loader + relocator + import dispatcher** (`loader/`)
   - Maps PT_LOAD + PT_SCE_RELRO into a 108,969,984-byte zeroed guest-memory
     image (RW BSS zero-filled).
   - Applies all 525,379 RELA entries in a host memory model:
     518,658 `R_X86_64_RELATIVE`, 6,721 symbolic imports (type 1/6), 0 unhandled.
   - Patches all 790 JMPREL slots to synthetic dispatcher stubs
     `0x10000000000 + sym_index*16`.
   - Dispatcher resolves stub -> symbol (NID, library, category, resolved name),
     invokes registered handlers, and logs/counts unresolved imports.
   - `wd2_loader_probe`: prints full parse/relocation/dispatcher report and
     verifies **790/790** mapped slots match dispatcher bindings.
   - `wd2_dispatcher_smoke`: **27/27 checks pass**, including real invocation of
     test handlers for `strlen`, `memcpy`, `sceKernelGetProcessTime`, unknown
     import fallback logging, and invalid-stub rejection.
   - These two programs do not execute guest code; `wd2_host_runner` does (see 8).
4. **Switch/Horizon cross-build** (`switch/`)
   - `cmake -S switch ...` with devkitA64/libnx builds a valid AArch64 PIE and
     `wd2_switch_probe.nro` (542,917 bytes, `NRO0` header, SHA256
     `9c3a8af2a201dd143fdb32a0cc7432c1eb87912495bb7b1609216c417a0a56de`).
     A copy of the locally built NRO is in `dist/wd2_switch_probe.nro`
     (git-ignored).
   - On Switch it reads `sdmc:/switch/wd2/eboot.elf`, runs the same loader /
     relocator / dispatcher checks, registers the Fios2 runtime shims, checks
     that the split `san_francisco.dat` opens as one 7,822,942,107-byte file,
     prints results via console and waits for Plus/B. It needs ~230 MB free
     heap (recommend launching via title override, not album applet mode).
     Passes in the Eden emulator; **not tested on a real Switch.**
5. **FAT32 split-file support (4 GiB limit)** (`tools/split_fat32.py`,
   `runtime/src/wd2_split_file.c`, `runtime/src/stubs_fios2.c`,
   `loader/shim_registry.c`)
   - Only one game file exceeds FAT32's 4 GiB limit:
     `data_orbis/worlds/san_francisco/san_francisco.dat` (7,822,942,107 B).
     It was split (in `out/fat32_split/...`, original untouched) into
     `san_francisco.dat.part000` (4,294,901,760 B) and
     `san_francisco.dat.part001` (3,528,040,347 B) plus `san_francisco.dat.wd2split`
     manifest with per-part and whole-file SHA-256.
   - `wd2_split_*` layer presents the parts as one contiguous read-only file
     across part boundaries. The Fios2 shim (all 24 imported functions) opens
     files through it; `wd2_register_runtime_shims()` binds the handlers to the
     dispatcher by resolved name. Writes are rejected; plain files fall back to
     normal stdio.
   - Verified: `split_fat32.py --verify-manifest ... --original ...` PASS
     (original SHA-256 `9b329ea9...07d18`), C test `wd2_split_smoke` **79/79
     checks pass** on synthetic 3-part files and on the real 7.29 GiB split
     around the boundary at `0xFFFF0000`, both via C API and via dispatched
     Fios2 calls. Details and SD-card layout: `docs/FAT32_SPLIT.md`.
6. **Static-analysis preparation** (`tools/make_normalized_elf.py`, `tools/ghidra/`)
   - Emits standard x86-64 `ET_EXEC` with `.text`, `.eh_frame`, `.relro`,
     `.data`, `.bss` sections preserving guest VAs; verified with GNU objdump
     disassembling entry `0x2850`.
   - `tools/ghidra/LabelImports.java` labels all 790 import slots and adds
     library/category/NID/name comments. Ghidra itself is not run here.
7. **Runtime shim skeleton** (`runtime/`) — Fios2 files with
   async callbacks, guest memory, `libkernel` files/time, `libc` formatting.
   GNM/VideoOut run on a null GPU. Pad and SaveData work, NP answers "offline";
   Ajm (sound) and network are still missing.
8. **PC host boot trace** (`wd2_host_runner`) — runs the real x86-64 code up to
   its title screen, with a null GPU (30 fps) or a Vulkan renderer (`--render`,
   slow and incomplete).
   Details: `docs/STATUS.md`.

9. **Recompiler prototype** (`tools/wd2_lift.py`, `recomp/`) — x86-64 -> C -> AArch64 for 99.99%
   of the functions, with a differential test. `tools/build_lifted_boot.py` boots the game from it. Details: `docs/LIFTER.md`.

## What is NOT done (required for a real port)

- A test on a real Switch (only the Eden emulator and a PC so far).
- The 3D world: the game submits no opaque geometry for the main camera (`docs/STATUS.md`).
- Memory: 3,700 MB mapped in the first mission; the Switch pool is at most 3,072 MB.
- Remaining shims: Ajm/network, and sound output on Switch.
- Switch renderer polish: `shadows` is not wired, and the console speed is unknown.
- Disrupt `.fat/.dat` unpacking/streaming/repacking.
- Performance/memory downscale.
- A single executable/game is far beyond one session; this repo is the
  reproducible foundation for the staged plan in `docs/PORT_PLAN.md`.

A realistic full port is a multi-month/multi-person R&D effort; see
`docs/RISKS.md` and `docs/STATUS.md` for blockers and exact next steps.

## Repository layout

- `analysis/` — generated reports: `eboot_report.json`, `import_modules.json`,
  `sce_tables.json`, `symbols_nid.*`, `jmprel_import_slots.*`, `imports.csv`,
  `nid_map.json`, `nid_db_resolved.json`, `nid_resolution_summary.json`,
  `dispatch_tables.h`, `unknown_nids.txt`, `rela_summary.json`,
  `rela_relative.bin`, `rela_symbolic.*`, `data_orbis_index.json`, ...
- `tools/` — pipeline scripts, NID resolver, normalized-ELF generator,
  Ghidra script (`tools/ghidra/`).
- `third_party/sce-elf-names/` — pinned MIT/Apache-2.0 wordlists + provenance.
- `loader/` — ELF/SCE image loader, relocator, import dispatcher, probes/tests.
- `recomp/` — runtime header for lifted code and its differential test.
- `runtime/` — Orbis->Switch runtime shim skeleton + generated NID name table.
- `switch/` — horizon CMake project for the probe and layer-test NROs, `switch_boot.c` (the game
  itself) and `settings.ini` (graphics and resolution).
- `docs/` — `PORT_PLAN.md`, `STATUS.md`, `NID_STATUS.md`, `RISKS.md`, `FAT32_SPLIT.md`,
  `LIFTER.md`, `NEXT_SESSION.md`.
- `out/fat32_split/` — local split parts + manifest for `san_francisco.dat` (git-ignored, ~7.29 GiB).
- `dist/` — local build artifact drop (git-ignored).

## Reproduce

### 1. Analysis pipeline (PowerShell)

```powershell
$py  = "py"
$elf = "eboot.elf"   # copy of your eboot.elf
& $py -3 tools\run_pipeline.py --elf $elf --data-orbis "D:\games\WD2\<game dir>\data_orbis"
```

Individual steps (also run by `run_pipeline.py`):

```powershell
& $py -3 tools\analyze_eboot.py --elf $elf --out analysis
& $py -3 tools\parse_sce_tables.py --elf $elf --out analysis
& $py -3 tools\resolve_nids.py --analysis analysis --wordlists third_party\sce-elf-names
& $py -3 tools\export_recomp_inputs.py --analysis analysis
& $py -3 tools\index_data_orbis.py --data-orbis <data_orbis> --out analysis\data_orbis_index.json
```

### 2. Host build + tests

From devkitPro MSYS2 bash (or any environment with CMake + Ninja + gcc):

```bash
cmake -S . -B build_host -G Ninja -DCMAKE_C_COMPILER=gcc
cmake --build build_host
./build_host/wd2_loader_probe.exe <eboot.elf> <data_orbis>
./build_host/wd2_dispatcher_smoke.exe <eboot.elf> <data_orbis>
./build_host/wd2_runtime_smoke.exe
./build_host/wd2_split_smoke.exe
./build_host/wd2_split_smoke.exe \
  --real out/fat32_split/data_orbis/worlds/san_francisco/san_francisco.dat \
  "<game>/data_orbis/worlds/san_francisco/san_francisco.dat" \
  --vfs-root out/fat32_split/data_orbis \
  --guest-path /app0/worlds/san_francisco/san_francisco.dat
```

Direct gcc compile also works (add `runtime/src/wd2_split_file.c` and
`loader/shim_registry.c` to the source list).

Expected: probe exits 0 with `Slot integrity: 790/790 ... verified`; dispatcher
smoke exits 0 with `PASSED: 27 checks, 0 failed`; split smoke exits 0 with
`PASSED: 79 checks, 0 failed`; runtime smoke exits 0 with `PASSED: 62 checks, 0 failed`;
layer smoke exits 0 with `PASSED: 19 checks, 0 failed`.

Boot trace of the real eboot (stops itself after 20 s and prints every thread's state; add
`--sample-ms 5000` for periodic GPU and thread dumps):

```bash
./build_host/wd2_host_runner.exe <eboot.elf> <data_orbis> --threads --base 0x200000000 --max-ms 20000
```

### 2b. FAT32 split for the 7.8 GB world archive

```powershell
$py = "py"

# split every file above 0xFFFF0000 bytes, mirroring relative paths into out/
& $py -3 tools\split_fat32.py --input-dir "<game>\data_orbis" `
  --out-dir out\fat32_split\data_orbis

# verify full SHA-256 of parts + manifest against the original
& $py -3 tools\split_fat32.py `
  --verify-manifest out\fat32_split\data_orbis\worlds\san_francisco\san_francisco.dat.wd2split `
  --original "<game>\data_orbis\worlds\san_francisco\san_francisco.dat"
```

Copy `out\fat32_split\data_orbis\...` into the SD card's `data_orbis` directory
(the original `san_francisco.dat` cannot be stored on FAT32 and stays off the
card). The Fios2 shim presents `.wd2split` + `.partNNN` as one file. See
`docs/FAT32_SPLIT.md`.

### 3. Switch NRO build

From devkitPro MSYS2 bash (`DEVKITPRO=/opt/devkitpro`):

```bash
cmake -S switch -B build_switch -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/Switch.cmake
cmake --build build_switch
# -> build_switch/wd2_switch_probe.nro
```

Copy `wd2_switch_probe.nro` and your own `eboot.elf` to the SD card:

```text
sdmc:/switch/wd2/wd2_switch_probe.nro
sdmc:/switch/wd2/eboot.elf
sdmc:/switch/wd2/data_orbis/                        (other packs as-is)
sdmc:/switch/wd2/data_orbis/worlds/san_francisco/
    san_francisco.dat.wd2split
    san_francisco.dat.part000
    san_francisco.dat.part001
```

To boot the game from recompiled code (`docs/LIFTER.md` prepares `out/lift`):

```bash
py -3 tools/build_lifted_boot.py --work out/lift --all --switch   # about 30 min the first time
# -> out/lift/wd2_boot.nro ; the log is sdmc:/switch/wd2/boot.log ; Plus+Minus for 1 s stops it
```

`switch/gpu_dk.c` is the Switch renderer (deko3d): it translates the GCN2 shaders that the game
writes, draws the graphics and compute workload, and reads the settings file. Copy
`switch/settings.ini` to `sdmc:/switch/wd2/settings.ini` to set resolution (handheld and docked),
frame limit, vsync, upscaling, textures and anisotropy; `shadows` is not wired yet.
Compiled shaders go to `sdmc:/switch/wd2/shaders/` (`tools/build_shaders.py`); texts of shaders
that are missing at runtime are written to `shaders/missing`. `wd2_switch_replay.nro` replays a
captured frame (`frame.cap`), and `tools/raw_to_png.py` converts the `.raw` output.

### 4. Ghidra preparation

```powershell
& $py -3 tools\make_normalized_elf.py --elf $elf --out "eboot.normalized.elf"
```

Then follow `tools/ghidra/README.md` to import into Ghidra headless and run
`LabelImports.java` with `analysis/imports.csv`.

### 5. Refresh pinned wordlists (optional)

```powershell
& $py -3 tools\fetch_nid_wordlists.py   # re-downloads pinned commit 2b7c12d8...
```

## Immediate next engineering steps

See "Next concrete steps" and `docs/NEXT_SESSION.md`: the black 3D world,
memory in the mission, the console check, and sound.

See `docs/PORT_PLAN.md` for the staged plan and acceptance criteria.
