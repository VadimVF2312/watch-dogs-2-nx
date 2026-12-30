# Risks / blockers (Watch Dogs 2 PS4 -> Switch static recompilation)

## Critical blockers

1. **GNM/GNMX graphics translation**
   - WD2 uses `libSceGnmDriver` and PS4 GPU resource/shader model.
   - Mitigated for the title screen: `runtime/src/wd2_gcn.c` translates GCN2 shaders to GLSL (Vulkan on PC) and `switch/gpu_dk.c` draws the same workload with deko3d/DKS; the saved title frame matched the PC reference pixel for pixel in the Eden emulator, and the 115 shaders are cached. On a PC live rendering shows the start-up video and loading console.
   - Open: full-title/gameplay coverage (tessellation/geometry/embedded shaders/MSAA unsupported), shadows, speed on hardware, and a real console run.

2. **Code size and binary complexity**
   - `eboot.elf` text is ~100 MB stripped x86-64 with 525k relocations and C++ RTTI/EH patterns.
   - Mitigated: 99.99% of functions lift to C, samples are verified and the PC boots from lifted code (`docs/LIFTER.md`). C++ unwinding is not needed (no LSDA).
   - Open: about 270 MB of AArch64 code for the whole game, and its speed on a console is not measured.

3. **Performance/memory budget on Switch**
   - WD2 targets PS4-class CPU/GPU/memory. Switch has much smaller memory/perf envelope.
   - Open-world San Francisco data is huge (world/sound/hires/video packs in GB range).
   - Requires aggressive streaming, LOD/texture downscale, reduced simulation.

4. **NID resolution and SCE format details** (mostly mitigated)
   - SCE symtab/JMPREL/RELA parsing is implemented and verified (813 symbols, 790 slots, 525,379 RELA, 0 unhandled).
   - 706/790 JMPREL slots (89.4%) have hash-verified human names. 84 remain unnamed: `libSceNpToolkit` 68, `libc` 11, `libSceShareUtility` 3, `libScePosix` 1, `libSceFiber` 1. Unnamed imports still dispatch and log NID/library/category.

## High risks

- **Fios2 / Disrupt archive I/O**: the engine depends on Fios2 async callbacks (confirmed; implemented on the host).
- **Address-space layout**: solved for the title screen. The program has only 9 instructions with absolute heap addresses and the lifter relocates them (`docs/LIFTER.md`). Code past the title screen could still hold a dependency the scan missed; it would fault on an unmapped address. `analysis/boot_functions.txt` is the boot set; new screens may need functions added with `wd2_host_runner --func-trace`.
- **Threading/scheduling**: PS4 kernel primitives differ from Horizon; race behavior may change. All threads have one priority on Switch, so the game's own priorities have no effect.
- **Platform differences in C types**: `wchar_t` differs between PS4 and Switch (fixed); similar cases would show only on Switch.
- **TLS/ABI mismatches**: guest x86-64 expectations vs AArch64 runtime.
- **Exception/unwind paths**: `PT_GNU_EH_FRAME` exists; C++ exceptions may be used.
- **Atomics/memory ordering**: x86-64 TSO assumptions vs ARM weak ordering. Lifted code uses barriers; their cost on a Cortex-A57 is not measured, and misaligned locked operations would fault.
- **Online/NP dependencies during boot**: may block offline boot unless stubbed carefully.

- **Memory in gameplay**: on the PC the game maps 3,700 MB in the first mission. The Switch pool is at most 3,072 MB, so the mission is expected to run out of memory on a console. The title screen peaked at 1,429 MB.
- **Code coverage on Switch**: solved with `--all` (three functions cannot be lifted: `0x3b1e5a0`, `0x4571430`, `0x4571440`); the price is a 281 MB program and about 165 MB less memory for the game.

## Medium risks

- Audio middleware behavior (Ajm/AudioOut) and latency.
- Save data mount/schema compatibility.
- UI/dialog flows (system dialogs replaced by stubs may alter game flow).
- Video playback (`videos.dat` 3.2 GB) codec/container support.

## Legal / process risks

- Must not use/distribute proprietary Sony SDKs, decrypted keys, or game assets.
- Must not bypass DRM. Work only from user-owned dump.
- Keep generated artifacts reproducible and source-only.

## Current unknowns (need data)

- Remaining 84 unnamed JMPREL NIDs (see `analysis/unknown_nids.txt`).
- Why the first mission submits no opaque geometry for the main camera (`docs/STATUS.md`, "First mission"). The host renderer has no window and is slow (over 1 s per mission frame).
- Disrupt fat/dat format and patch stacking behavior.
- Actual GNM feature usage and shader metadata format.
- Offline path past the first mission (Ajm, NpParty, NetCtl and Http calls still return 0).
- On-device behavior/memory of `wd2_switch_probe.nro`, `wd2_switch_layer.nro`, `wd2_switch_replay.nro` and `wd2_boot.nro` (run only in an emulator; the rebuilt NRO not yet re-run there). The memory backend needs `svcMapProcessCodeMemory` on the own process; a console may refuse it. Eden 0.2.1 crashes on any deko3d program; earlier runs used a patched test copy, and the plan is to verify on a real console.