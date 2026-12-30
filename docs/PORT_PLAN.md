# Watch Dogs 2 (CUSA04295 v01.18) PS4 -> Switch static recompilation plan

This plan is grounded in the inspected local dump (`eboot.elf` + `data_orbis`) and is intentionally explicit about unknowns.

## 0. Confirmed input facts

- Game: Watch Dogs 2, CUSA04295, `01.18` (param.sfo: `EP0001-CUSA04295_00-WD2FULLGAME00000`).
- Binary: `eboot.elf` (decrypted SCE ELF64, LE, x86-64, FreeBSD ABI, type `0xFE10`), size 118,230,466, SHA256 `0AF97B449D52F1DCBCC419E766A4C962BC86F06D27471AB52913573250966414`.
- Entry: `0x2850`.
- Segments:
  - `PT_LOAD` RX: VA `0x0`, filesz/memsz `0x5F8FCD4` (~100.2 MB)
  - `PT_SCE_RELRO`: VA `0x5F90000`, filesz `0x497F08`
  - `PT_LOAD` RW: VA `0x6428000`, filesz `0x7E168`, memsz `0x3C36B0` (BSS ~3.77 MB)
  - `PT_TLS`: filesz `0x4`, memsz `0x60`
  - `PT_GNU_EH_FRAME`: VA `0x5DAC180`, size `0x1E3B54`
  - `PT_SCE_DYNLIBDATA`: fileoff `0x64AA180`, size `0xC15830` (contains module name strings)
- SCE dynamic (decoded): 57 needed modules, 59 import libs, 0 export libs, ~813 dynsyms, ~790 JMPREL, ~525,379 RELA.
- Import surface (major): kernel/libc/fios2, GnmDriver+VideoOut, Pad, AudioOut/AudioIn/Ajm, SaveData, Net/Http/Ssl, many Np* modules, dialogs/IME/system/user services, PlayGo/AppContent.
- Data: Disrupt `.fat/.dat` packs (world `san_francisco`, `shadersobj.dat` 239 MB, `videos.dat` 3.2 GB, large localized audio/video/world packs).

## 1. Feasibility / risk summary

- **CPU static recompilation:** technically possible, very hard. 100 MB stripped x86-64 C++ code, 525k relocations, indirect calls/vtables, EH frames, TLS, SSE/atomics.
- **OS/runtime shim:** hard but modular. Must implement/approximate Orbis imports by NID.
- **Graphics (GNM/GNMX -> NVN):** critical blocker. Requires command translation + shader extraction/recompilation.
- **Performance/memory on Switch:** critical blocker. WD2 open world is far above Switch budgets; needs aggressive downscale/streaming.
- **Assets:** very large; Disrupt fat/dat must be indexed/repacked/streamed.

Conclusion: feasible only as a staged R&D prototype, not an automatic one-shot port.

## 2. Target architecture

```text
PS4 dump (legal) -> offline analysis/lift -> AArch64 recomp object(s)
                                 |                    |
                                 |                    +--> Switch/Horizon runtime
                                 |                          (libnx/Atmosphere homebrew)
                                 +--> Orbis shim (NID dispatch)
                                      |- libkernel/libc/threads/mem/tls
                                      |- libSceFios2 -> VFS/RomFS/SD
                                      |- libScePad -> hid
                                      |- libSceAudioOut/Ajm -> audren
                                      |- libSceSaveData -> Horizon save
                                      |- libSceVideoOut/GnmDriver -> NVN backend
                                      \- libSceNp*/dialogs -> stubs (offline mode)

Data pipeline:
  data_orbis/*.fat+*.dat -> extractor/indexer -> repacked/streamed assets
  shadersobj.dat (GCN)  -> decode/translate -> NVN shader cache
```

## 3. Execution plan (prioritized)

Status legend: **[done]** = implemented and verified locally; **[partial]** = prototype only; **[todo]** = not started.

### P0 — Reproducible analysis baseline — **[done]**
- **Input:** `eboot.elf`, `sce_sys/param.sfo`, module names, `data_orbis` index.
- **Actions:** parse ELF/SCE segments, decode module/import names, export reports.
- **Output:** `analysis/*.json/txt`; regenerate with `tools/run_pipeline.py`.
- **Done when:** reports regenerate from the dump. (Verified.)

### P0 — SCE NID/symbol/relocation map — **[done]**
- **Input:** eboot + open NID wordlists (`third_party/sce-elf-names/`) + SCE dynlib structures.
- **Actions:** parse SCE symtab/jmprel/rela; resolve NID→name by Orbis hash; emit `nid_map.json`, `imports.csv`, `unknown_nids.txt`, `rela*.json`.
- **Output:** all 790 JMPREL slots have library+category+NID; 706 (89.4%) also have a human name; 525,379 RELA decoded, 0 unhandled.
- **Done when:** every JMPREL slot has module+NID (+name where known). (Verified; remaining 84 names tracked in `docs/NID_STATUS.md`.)

### P0 — Host loader prototype — **[partial]**
- **Input:** ELF segments + reloc/import map.
- **Actions:** map RX/RW/BSS into a 108,969,984-byte guest image, apply all RELA, bind 790 JMPREL slots to synthetic dispatcher stubs, register/execute handlers (`loader/import_dispatch.c`).
- **Output:** `wd2_loader_probe` (790/790 slot integrity) and `wd2_dispatcher_smoke` (27/27 checks). Switch build: `switch/` → `wd2_switch_probe.nro` (passes in Eden, not run on hardware).
- **Done when:** entry can be called in a controlled host harness with a repeatable trace. **Done on a PC:** `wd2_host_runner` executes the entry with TLS, threads and fibers up to its steady main loop (30 fps, null GPU, no picture).

### P1 — Code lifting / recompilation — **[done on a PC: boots to the title screen from lifted code]**
- **Done:** `tools/wd2_lift.py` emits C for 99.99% of all functions; samples match the original on x86-64 and emulated AArch64 (`docs/LIFTER.md`).
- **Prep done:** `tools/make_normalized_elf.py` produces a standard x86-64 ELF for Ghidra/objdump; `tools/ghidra/LabelImports.java` labels all 790 import slots from `analysis/imports.csv`.
- **Input:** code segment, relocation map, CFG.
- **Actions:**
  - Ghidra headless import (raw x86-64, base 0) + auto-analysis.
  - Export functions/indirect jump tables/vtables/strings.
  - Lift x86-64 -> LLVM IR (preferred) or C for selected units.
  - Handle: SysV-like calls, SSE->NEON helpers, atomics, TLS (`FS:`), indirect branches, EH.
  - Compile IR to AArch64 objects (`-target aarch64-none-elf` / Horizon target).
- **Output:** recomp objects + dispatcher for unresolved indirect targets.
- **Done when:** selected boot-path functions execute on host/AArch64 test harness.

### P1 — Minimal runtime shims — **[partial: boot reaches the main loop on a PC]**
- **Done:** `runtime/` interfaces, generated NID name table, module/category map, log file; dispatcher can register real handler functions per stub/name. Real host-side `libSceFios2` subset (all 24 imported functions: open/read/seek/tell/getsize/stat/pread+op/DH) registered by `wd2_register_runtime_shims()`, backed by the FAT32 split-file layer (`docs/FAT32_SPLIT.md`). `libkernel` memory/files/time and `libc` formatting are implemented; threads, sync and fibers exist for both PC and Switch (`loader/wd2_os_windows.c`, `loader/wd2_os_switch.c`, `native_switch.S`). GNM/VideoOut run on a null GPU by default; the PC Vulkan renderer and the Switch deko3d renderer attach to the same GNM shims. Pad and SaveDataMemory2 work, NP answers "offline"; Ajm remains a placeholder.
- **Order:** `libkernel` -> `libc` -> `libSceFios2` -> `libSceSystemService/UserService/Rtc` -> `libScePad` -> `libSceSaveData` -> graphics/audio.
- **Done when:** process reaches graphics init without fatal unknown NIDs.

### P1 — Disrupt asset access — **[partial]**
- **Input:** `.fat/.dat` pairs.
- **Done:** FAT5 v11 (magic `5TAF`/`FAT5`, 20-byte entry: 64-bit name hash, 30-bit compressed size + 2 offset bits, 32-bit offset high, 30-bit uncompressed size + 2-bit scheme; zlib/none observed) decoded and cross-checked against the public Gibbed.Disrupt format description (Zlib); `data_orbis_index.json` lists 54 files. FAT32 split layer + Fios2 shim allow the 7.8 GB world `.dat` to live on FAT32 as parts seen as one file (`docs/FAT32_SPLIT.md`).
- **Actions:** finish FAT reader/indexer (zlib decode, path hash naming), provide VFS-backed reader; optionally unpack to host cache.
- **Output:** `fatdat_indexer` tool + runtime reader.
- **Done when:** engine can open startup/common/shadersobj resources.

### P2 — Graphics vertical slice
- **Input:** GNM/GNMX calls, `shadersobj.dat`.
- **Actions:**
  - Log/wrap GnmDriver and VideoOut calls.
  - Build host Vulkan backend first; then NVN backend for Switch.
  - Decode/translate GCN shaders to SPIR-V/NVN cache.
  - Map resources, render targets, tiling, synchronization.
- **Done when:** first frame / boot logo scene renders. **Done on a PC** for the title
  screen (`wd2_gpu_replay`); live rendering also shows the start-up video, but is slow.
  **Done on Switch in an emulator:** `switch/gpu_dk.c` renders the title frame with deko3d
  pixel-identical to the PC reference; `WD2_SWITCH_SHADERS` / `tools/build_shaders.py` collect
  and compile the shaders (301 now, up to the first mission), and cached translation cut the frame replay from 345 to 46 ms.
  Not yet run on hardware; `shadows` is not wired.

### P2 — Audio/Input/Save
- **Actions:** Pad->HID, AudioOut/Ajm->audren ring buffers, SaveData->Horizon save.
- **Done:** Pad (HID on Switch, `--press` scripts on the PC), save data written to a file. On the PC the menu is interactive and a new game starts. Not checked: loading a save again, anything on a console.
- **Todo:** sound (Ajm/AudioOut).
- **Done when:** menu scene is interactive and save/load works.

### P3 — Switch bring-up — **[partial: boots to the title screen in an emulator, now with a deko3d renderer]**
- **Toolchain:** devkitA64/libnx/CMake (configured via `switch/CMakeLists.txt`).
- **Done:** `wd2_switch_probe.nro` and `wd2_switch_layer.nro` cross-compiled; read `sdmc:/switch/wd2/eboot.elf`, run loader/relocator/dispatcher/layer checks. `wd2_boot.nro` runs the recompiled game with a Switch memory backend, threads, synchronization and fibers; `switch/gpu_dk.c` draws the GNM/GCN workload through deko3d and reads `settings.ini` (resolution, fps limit, vsync, upscale, textures, anisotropy; not shadows). `wd2_switch_replay.nro` replays `frame.cap`. All work in Eden on a patched deko3d copy; **not yet run on hardware**. The latest NRO is rebuilt but not re-run in Eden (Eden 0.2.1 crashes on any deko3d program).
- **Actions:** link recomp + runtime; configure heap; RomFS/SD for assets; nxlink logging.
- **Done when:** `.nro` boots on Atmosphère/yuzu/ryujinx with logs.

### P4 — Performance/content downscale
- **Actions:** 30 FPS cap, lower internal resolution, trim NPC density/effects, texture LOD, stream world chunks, strip hi-res videos/packs where needed.
- **Done when:** test scene fits memory and maintains stable frametime.

## 4. Per-stage acceptance criteria

| Stage | Exit criteria |
|---|---|
| Analysis | ELF report regenerates; module/import counts match; data index generated. |
| NID/Reloc map | 100% JMPREL/RELA decoded; import slots emitted; unresolved names listed. |
| Loader | Image mapped; relocations applied; entry reached; unknown imports logged. |
| Recomp | Boot-path functions translated; indirect dispatcher works; no silent memory corruption in tests. |
| Shims | Fios2 opens real game packs; no fatal syscall/NID gaps in boot trace. |
| Graphics | One repeatable frame on host backend; shader cache built. |
| Switch | Boots on target; logs + crash capture available. |
| Perf | Stable 30 FPS in bounded test scene within memory budget. |

## 5. Critical technical decisions

- **Do not emulate x86_64 on Switch at runtime** except tiny fallback interpreter for unsupported blocks (last resort).
- **Use NID-based dispatch** (PS4 imports are NID-based; string names are not available for all symbols).
- **Host-first backend** for graphics/runtime debugging (Linux/Windows + Vulkan), then Switch NVN.
- **Data stays external** (RomFS/SD). Never embed full game data in executable.
- **Offline-only first**: stub `Np*`, commerce, web, social, playgo-online features.

## 6. Artifacts produced / next

Produced:
- `analysis/imports.csv`, `analysis/jmprel_import_slots.json`, `analysis/rela_summary.json` (+ `rela_relative.bin`, `rela_symbolic.csv`)
- `analysis/nid_map.json`, `nid_db_resolved.json`, `nid_resolution_summary.json`, `unknown_nids.txt`
- `tools/make_normalized_elf.py`, `tools/ghidra/LabelImports.java`
- `loader/` image loader, relocator, import dispatcher, probes (`wd2_loader_probe`, `wd2_dispatcher_smoke`)
- `switch/` devkitA64/libnx bootstrap probe (`wd2_switch_probe.nro`)
- `runtime/` shim ABI/skeleton + generated NID name table
- `docs/NID_STATUS.md`, `docs/STATUS.md`

Next artifacts:
- console logs (`boot.log`, `replay.log`, `shaders/missing`) from a real Switch
- the missing opaque geometry of the first mission; memory below 3 GB in gameplay
- `shadows` wiring in the Switch renderer; audio
- `fatdat_indexer` for Disrupt archives
- host renderer speed / window; captured GNM calls replay

## 7. Unknowns that must be resolved from the real game behavior

- Complete NID->symbol mapping for all imported modules (706/790 JMPREL slots named; 84 remain).
- Disrupt fat/dat container format details and patch layering.
- GNM feature subset actually used (compute, tess, UAV usage, async queues).
- Which imports are required for offline boot-to-menu.
- Actual memory peaks and streaming behavior in target scenes.
- Shader blob format inside `shadersobj.dat` (GCN ISA/metadata layout).
- Runtime behavior of `wd2_switch_probe.nro` and `wd2_boot.nro` on real Switch hardware (system calls allowed, heap headroom, SD speed).