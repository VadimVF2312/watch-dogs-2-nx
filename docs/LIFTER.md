# x86-64 -> C -> AArch64 lifter

`tools/wd2_lift.py` turns guest functions into C; `recomp/wd2_lift_rt.h` supplies the
instruction semantics. GCC then builds the same C for AArch64 (Switch) or x86-64 (tests).
The emitted C, objects and self-test NRO are derived from the game: never commit or share them.

## How it works

- Function bounds come from `.eh_frame_hdr`: 247,657 functions, 82.6 MB, 20.0 M instructions.
  No entry has an LSDA, so C++ exception unwinding does not have to be reproduced.
- One guest function becomes `void f_<va>(Wd2Cpu*)`. Registers are C locals, written back around
  calls. The guest stack is kept exactly, including return addresses.
- Flags are computed only where a liveness pass says they are read.
- PIC jump tables become `switch`; any other indirect jump or call goes to `wd2_call_indirect()`,
  imports go to `wd2_call_import()`. The embedder has to provide both.
- x86 rules kept on ARM: memory ordering (barriers on non-stack accesses, `WD2_NO_TSO` drops them),
  out-of-range float-to-int results, min/max operand order, no fused multiply-add.

## Coverage and test results (2026-12-30)

`wd2_lift.py survey`: **247,639 of 247,657 functions (99.99%)** lift. This means "C was emitted",
not "proved correct". Correctness is tested on samples by `tools/run_lift_test.py`: the same random
state runs through the original code on the PC's CPU, the lifted C on the PC, and the lifted C for
AArch64 on an emulated Cortex-A57 (Unicorn) with guest memory at different addresses. All registers,
data, stack and global writes are compared.

| Sample (`--count 3000`) | Cases compared | Mismatches x86-64 | Mismatches AArch64 |
|---|---|---|---|
| `--seed 2` | 79,546 | 0 | 0 |
| `--seed 77` | 79,811 | 0 | 0 |

About 59,000 cases of each run are the same 3,700 or so single instructions on edge values (NaN, infinities,
denormals, INT_MIN), with defined flags compared; the rest are whole functions.

Limits of this evidence:

- about 38% of the sampled functions' basic blocks are reached; random pointers stop many runs early;
- these mnemonics are not verified: `cpuid rdtscp int ud2 pause sfence pushfq popfq rdtsc vldmxcsr
  vstmxcsr vrcpps vrsqrtps vrsqrtss`;
- `rcp`/`rsqrt` are computed exactly, while real CPUs return a 12-bit estimate;
- NaN sign and payload differ on ARM and are ignored;
- single-threaded: barriers and atomics are not tested under contention;
- rounding mode and flush-to-zero follow MXCSR outside the tests, but no test covers them;
- a misaligned `lock` operation works on x86 and faults on the A57.

## Size

A uniform sample of 4,000 functions in release mode gives 3.2 bytes of AArch64 per byte of x86-64
(`-O2`; 3.1 with `-Os`, 2.9 without barriers): roughly **270 MB of code for the whole game**.

## Booting the game from lifted code (PC)

`tools/build_lifted_boot.py` links lifted functions with the host runner (`recomp/lifted_host.c`).
Every host-to-guest call enters lifted code; C frames stay on the host stack (fibers get their own)
and the guest stack is plain memory. Functions that were not lifted would run as original code and
are listed in `wd2_lifted_missing.txt`.

Results (2026-12-30): the 39,779 functions in `analysis/boot_functions.txt` (16% of the game) are enough
to reach the title screen. Two final 40 s runs made **0 calls into original code** and flipped 1,137
and 1,150 times; native runs of the same length gave 1,169 and 1,171. Frame 650, drawn from a capture, is
pixel-identical to a native frame. The "Press X" text pulses, so frames of either kind differ there
between runs. The same functions compile for AArch64 to 50 MB of code; that build was not run.

CPU time varied between 19 and 34 s per 40 s run (native: 16 s in the one comparable run) because of
spin-waits, so it is not a usable speed measurement.

```bash
wd2_host_runner eboot.elf data_orbis --threads --base 0x200000000 --max-ms 50000 --func-trace trace.txt
py -3 tools/build_lifted_boot.py --work out/lift --functions analysis/boot_functions.txt   # about 2 min
out/lift/wd2_lifted_runner eboot.elf data_orbis --threads --max-ms 40000
```

If the run reports functions that were not lifted, add `wd2_lifted_missing.txt` to `--functions`.

`analysis/boot_functions.txt` has since been extended to 69,747 functions with traces through the menu
into the first mission. For Switch, `--callees 12` adds functions that these call directly (12 levels):
84,649 in total, all lifted.

With the first 69,638 of them, the PC runner went through the menu into the first mission (200 s, exit code 0,
no exception; frame 3600 shows the same HUD). 109 functions were missing and ran as original code; they are in the
list now. That run has not been repeated with the full list.

`tools/run_lift_test.py --count 1200` (66,918 cases): 0 mismatches on emulated AArch64, 1 on x86-64, where
`vaddpd` returns a NaN with another payload.

### Guest memory at other addresses

The PS4 layout needs addresses up to 0xE07D000000 (40 bits); Horizon gives a process 39 bits and a
random layout. No translation per access is needed, because only 9 instructions in 3 functions of
the program depend on absolute addresses: five heaps at fixed addresses, two map hints and one test
"is this pointer in 0x50.. - 0x51.." (`HEAP_ADDRESSES`, `HEAP_TEST` in `tools/wd2_lift.py`). They were
found by scanning all functions for 64-bit constants, shifts compared with heap prefixes, and data
words. The lifter checks the expected constants and stops on another game version.

With `WD2_RELOCATED` (always set by `build_lifted_boot.py`):

- the image is an array of the program (`wd2_image_space`), so its addresses are PC-relative code;
- import stub addresses follow the image instead of being at 2^40;
- all heaps are in one 29 GiB arena (addresses, not memory) with a base chosen at run time.

Generated AArch64 code grows by 1.7% (20 units compared). The PC runner puts the arena at a random
2 MiB boundary below 2^39; `WD2_ARENA=0x...` fixes it. Four runs reached the title screen with no
call into original code: random bases, the arena ending exactly at 2^39, and a program linked at
0x2340000000. Frame 650 was pixel-identical to a native frame in one of them; in the others it
differed only inside the pulsing button, as between native runs. In a concurrent run flips were 1,120
and 1,121 against 1,124 native. Only four imports returned values above 2^39: three C library buffers of
the PC and a time counter.

To draw a capture of such a run: `wd2_gpu_replay CAPTURE OUT.png --show ADDRESS`, with the display buffer
address from the log.

The differential test keeps the original addresses, because it compares with the original code.

## Use

```bash
py -3 tools/wd2_lift.py survey image.bin meta.txt          # files from wd2_image_dump
py -3 tools/run_lift_test.py --elf eboot.elf --work out/lift --unicorn <dir with unicorn>
# optional: the same test on a console (MSYS path, not C:/...)
cmake -S switch -B build_switch -G Ninja -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/Switch.cmake \
      -DWD2_LIFT_DIR=/d/path/to/out/lift
```

The PC boot command above with `--switch` builds `DIR/wd2_boot.nro`, the same boot for Switch.
`sdmc:/switch/wd2/boot_test.txt` holding `MILLISECONDS [FLIP]` stops it after that time and writes
the GPU commands of that frame to `frame.cap`, for `wd2_gpu_replay` on the PC.

Copy the NRO, `eboot.elf`, and `results.bin` renamed to `lift_results.bin` into `sdmc:/switch/wd2/`.
The NRO and `lift_results.bin` must come from the same run. Expected last line: `LIFTED CODE: PASS`.
