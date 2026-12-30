# Ghidra headless workflow (lifting preparation)

This directory contains a Ghidra script that labels the 790 Watch Dogs 2
import slots in a local analysis project. It does not bypass DRM and does not
modify game files.

## 1. Normalize the SCE ELF

Ghidra's ELF loader (and GNU objdump) do not understand Sony's SCE program
header types. Produce a standard x86-64 `ET_EXEC` with `.text`, `.eh_frame`,
`.relro`, `.data`, `.bss` sections:

```powershell
$py = "py"
& $py -3 tools\make_normalized_elf.py `
  --elf "eboot.elf" `
  --out "eboot.normalized.elf"
```

The output preserves guest virtual addresses (entry `0x2850`, RX at `0x0`,
RELRO at `0x5F90000`, RW/BSS at `0x6428000`) so labels from `analysis/imports.csv`
line up with the 790 JMPREL `slot_va` addresses.

## 2. Run Ghidra headless

Requirements: Ghidra 11.x with a JDK, 8+ GB heap for the ~100 MB text segment,
and `tools/ghidra` on the script path. From the repository root:

```bash
export MAXMEM=8G
analyzeHeadless /path/to/ghidra-project WD2 \
  -import /path/to/eboot.normalized.elf \
  -processor x86:LE:64:default -cspec gcc \
  -analysisTimeoutPerFile 7200 \
  -scriptPath tools/ghidra \
  -postScript LabelImports.java "$(pwd)/analysis/imports.csv"
```

On Windows use `analyzeHeadless.bat` (or Git Bash/WSL) and pass absolute paths.
`LabelImports.java` is compiled automatically by Ghidra from `tools/ghidra`.
It labels each GOT/PLT slot address with `wd2_imp_<name>_<nid>` and adds a plate
comment with library/category/NID metadata. Unresolved NIDs keep their encoded
name (`NID#lib#link`).

## 3. What to export next

After auto-analysis:

1. Confirm entry `0x2850` and PLT/init stubs near `0x20` and `0x50C25C0..`.
2. Export direct call graph and unresolved indirect calls/jump tables.
3. Start lifting boot-path functions from `entry` and `libkernel`/`libc`/
   `Fios2` call sites first; keep output in IR/disassembly form for the
   AArch64 backend stage.

Coverage at the time of writing: 586/790 JMPREL slots (74.2%) have resolved
human names from open hash-verified wordlists; `libSceFios2` 24/24,
`libSceGnmDriver` 81/81, `libSceAudioOut`/`AudioIn`/`Ajm`, `Pad`, `SaveData`,
and all dialogs are 100% named. `libSceNpToolkit` (68) is unresolved and is
planned to be stubbed for offline mode.
