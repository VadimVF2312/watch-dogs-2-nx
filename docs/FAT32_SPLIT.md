# FAT32 split archive support (san_francisco.dat and any >4 GiB file)

FAT32 cannot store a file larger than **4,294,967,295 bytes (4 GiB - 1)**.
In Watch Dogs 2 (CUSA04295 v01.18) only one file in `data_orbis` exceeds that
limit:

| File | Size | Result |
|---|---:|---|
| `worlds/san_francisco/san_francisco.dat` | 7,822,942,107 B (7.29 GiB) | split into 2 parts |

All other `data_orbis` files are <= 3.17 GB and stay as ordinary files.

## What the tool writes

`tools/split_fat32.py` never modifies the original. For every file larger than
the chunk size it writes next to the destination path:

- `<name>.wd2split` — ASCII manifest (total size, SHA-256, part list)
- `<name>.part000`, `<name>.part001`, ... — each at most `chunk_size` bytes

Default chunk size: **0xFFFF0000 = 4,294,901,760 bytes** (4 GiB - 64 KiB),
safely below the FAT32 limit.

Local split output for this dump (git-ignored, generated in `out/`):

```text
out/fat32_split/data_orbis/worlds/san_francisco/
  san_francisco.dat.wd2split        347 B
  san_francisco.dat.part000   4,294,901,760 B
  san_francisco.dat.part001   3,528,040,347 B
```

Manifest contents:

```text
WD2SPLIT 1
size 7822942107
chunk_size 4294901760
sha256 9b329ea9017175c78f36911cf72cec97f17a2fc63bf3e75644608b64b8e07d18
parts 2
part 0 san_francisco.dat.part000 4294901760 85943553020f74e75c0fec93463c27cb0a910ab3deb04e890dd64fbddbd34da9
part 1 san_francisco.dat.part001 3528040347 7dfc573038b8a74ac5a6850443e97bd35b9dc9286b9140461734a93d9e14d43a
```

The whole-file SHA-256 equals the original `san_francisco.dat`
(`9b329ea9...07d18`); each part hash is verified by the tool.

## Copying to the Switch SD card

Copy the rest of `data_orbis` as-is and, in
`<SD>/switch/wd2/data_orbis/worlds/san_francisco/`, place:

```text
san_francisco.fat
san_francisco.dat.part000
san_francisco.dat.part001
san_francisco.dat.wd2split
... (other existing files in that directory)
```

The original `san_francisco.dat` does not go on the FAT32 card (it cannot fit);
the runtime never expects it to exist.

To regenerate the split directly into a mounted SD directory:

```powershell
$py = "py"
& $py -3 tools\split_fat32.py `
  --input "<game>\data_orbis\worlds\san_francisco\san_francisco.dat" `
  --out-dir "<SD>\switch\wd2\data_orbis\worlds\san_francisco"
```

`--input-dir "<game>\data_orbis" --out-dir <out>` scans the whole tree and
splits every file above the chunk size while mirroring relative paths. Use
`--dry-run` to preview and `--force` to overwrite previous output.

## How the game sees one file

- **`runtime/src/wd2_split_file.c`** (`runtime/include/wd2_split_file.h`):
  opens `<path>.wd2split` next to the requested path and presents all parts as
  one contiguous read-only file with the original name and size.
  `wd2_split_read` transparently crosses part boundaries; 64-bit offsets via
  `_fseeki64` on Windows hosts and `fseeko` on Switch/POSIX. Plain unsplit files
  fall back to normal `fopen` behavior. Max 16 parts per file (~64 GiB at 4 GiB
  parts).
- **`runtime/src/stubs_fios2.c`** (all 24 imported `libSceFios2` names):
  `sceFiosFHOpenSync` resolves `/app0/...` through the VFS and calls
  `wd2_split_open`; `FHReadSync`, `FHPread` + `OpWait/OpGetActualCount/OpDelete`,
  `FHSeek`, `FHTell`, `FHGetSize`, `FHCloseSync`, `StatSync` all operate on the
  merged size/contents. Writes are rejected (read-only shim).
- **`loader/shim_registry.c`**: `wd2_register_runtime_shims(dispatcher)` binds
  the 24 Fios2 handlers by resolved NID name; the Switch probe registers them
  on startup and prints whether the split archive opens as one file
  (`Split archive as one file: ... = 7822942107 bytes`).

The engine's `san_francisco.fat` keeps its original 64-bit offsets into
`san_francisco.dat`; offsets >= 4 GiB map to `part001` automatically.

## Verification

```powershell
$py = "py"

# Full manifest + original SHA-256 verification (reads both parts and original)
& $py -3 tools\split_fat32.py `
  --verify-manifest out\fat32_split\data_orbis\worlds\san_francisco\san_francisco.dat.wd2split `
  --original "<game>\data_orbis\worlds\san_francisco\san_francisco.dat"
# -> VERIFY: PASS

# Host C test: synthetic 3-part self-test + real 7.8 GB file windows around
# the 0xFFFF0000 boundary, through both the C API and dispatched Fios2 stubs
build_host\wd2_split_smoke.exe `
  --real out\fat32_split\data_orbis\worlds\san_francisco\san_francisco.dat `
  "<game>\data_orbis\worlds\san_francisco\san_francisco.dat" `
  --vfs-root out\fat32_split\data_orbis `
  --guest-path /app0/worlds/san_francisco/san_francisco.dat
# -> PASSED: 79 checks, 0 failed
```

Observed results (2026-12-28):
- `split_fat32.py --input-dir <data_orbis>`: 1 file split, 12.9 s, ~582 MiB/s.
- `--verify-manifest ... --original ...`: `VERIFY: PASS`, original SHA-256
  `9b329ea9017175c78f36911cf72cec97f17a2fc63bf3e75644608b64b8e07d18`.
- `wd2_split_smoke --real ...`: 79/79 checks pass, including 256 KiB windows at
  offsets `0`, `123456789`, `4294770688`, `4294901759`, `4294901760`,
  `4295032832`, `3000000000`, `6000000000`, `7822679963`, a 2-byte read across
  the boundary, and Fios2 `FHOpenSync/FHGetSize/FHPread` on `/app0/worlds/...`
  returning the merged 7,822,942,107-byte size.
- On-target check is built into `dist/wd2_switch_probe.nro`; it has not been
  run on Switch hardware or an emulator in this environment.

## Limitations / notes

- The C runtime validates manifest consistency (sequential part indices, sum of
  part sizes == total) but does not hash parts on open; use
  `split_fat32.py --verify-manifest` to verify integrity offline.
- Split archives are read-only. Writes/saves should go to separate writable
  locations, not to split game data.
- Async-style Fios2 entry points execute synchronously and return an already
  completed op handle (no callbacks/RAM cache/overlays/PSARC yet).
- If you change `--chunk-size`, regenerate parts and manifest with `--force`.
