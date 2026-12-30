#!/usr/bin/env python3
"""Split files that exceed FAT32's 4 GiB per-file limit into parts + manifest.

FAT32 cannot store a file larger than 4,294,967,295 bytes. Watch Dogs 2's
`data_orbis/worlds/san_francisco/san_francisco.dat` is 7,822,942,107 bytes.

This tool writes each oversized file as:

    <name>.wd2split          text manifest (total size, SHA-256, part list)
    <name>.part000           part 0 (<= chunk size)
    <name>.part001           part 1
    ...

The original file is never modified. The Switch runtime
(runtime/src/wd2_split_file.c, used by the Fios2 shim) recognizes
`<path>.wd2split` and presents all parts to the game as one virtual file with
the original name, size and byte contents.

Default chunk size is 0xFFFF0000 (4,294,901,760 bytes = 4 GiB - 64 KiB),
safely below the FAT32 limit.

Usage:
  # split one file into a directory
  py -3 tools/split_fat32.py --input data_orbis/worlds/san_francisco/san_francisco.dat \
      --out-dir out/fat32_split/data_orbis/worlds/san_francisco

  # scan a whole data_orbis tree and split every file above the threshold,
  # mirroring relative paths into --out-dir
  py -3 tools/split_fat32.py --input-dir "<game>/data_orbis" \
      --out-dir out/fat32_split/data_orbis

  # verify an existing split output against its manifest and original
  py -3 tools/split_fat32.py --verify-manifest out/.../san_francisco.dat.wd2split \
      --original "<game>/data_orbis/worlds/san_francisco/san_francisco.dat"
"""
from __future__ import annotations

import argparse
import hashlib
import os
import sys
import time
from pathlib import Path

DEFAULT_CHUNK_SIZE = 0xFFFF0000  # 4 GiB - 64 KiB = 4,294,901,760 bytes
MANIFEST_SUFFIX = ".wd2split"
MANIFEST_MAGIC = "WD2SPLIT 1"
COPY_BUF = 8 * 1024 * 1024
FAT32_LIMIT = 0xFFFFFFFF


def fmt_size(n: int) -> str:
    return f"{n:,} B ({n / (1024 ** 3):.2f} GiB)"


def sha256_file(path: Path) -> tuple[int, str]:
    h = hashlib.sha256()
    total = 0
    with open(path, "rb") as f:
        while True:
            block = f.read(COPY_BUF)
            if not block:
                break
            h.update(block)
            total += len(block)
    return total, h.hexdigest()


def part_name(base_name: str, index: int) -> str:
    return f"{base_name}.part{index:03d}"


def manifest_path_for(base_out: Path) -> Path:
    return base_out.with_name(base_out.name + MANIFEST_SUFFIX)


def render_manifest(size: int, chunk_size: int, total_sha: str, parts: list[dict]) -> str:
    lines = [
        MANIFEST_MAGIC,
        f"size {size}",
        f"chunk_size {chunk_size}",
        f"sha256 {total_sha}",
        f"parts {len(parts)}",
    ]
    for p in parts:
        lines.append(f"part {p['index']} {p['name']} {p['size']} {p['sha256']}")
    return "\n".join(lines) + "\n"


def parse_manifest(path: Path) -> dict:
    text = path.read_text(encoding="ascii")
    lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
    if not lines or lines[0] != MANIFEST_MAGIC:
        raise ValueError(f"{path}: bad manifest magic (expected '{MANIFEST_MAGIC}')")
    info: dict = {"manifest": path, "size": None, "chunk_size": None,
                  "sha256": None, "parts": []}
    for ln in lines[1:]:
        tok = ln.split()
        if tok[0] == "size":
            info["size"] = int(tok[1])
        elif tok[0] == "chunk_size":
            info["chunk_size"] = int(tok[1])
        elif tok[0] == "sha256":
            info["sha256"] = tok[1].lower()
        elif tok[0] == "parts":
            info["expected_parts"] = int(tok[1])
        elif tok[0] == "part":
            info["parts"].append({
                "index": int(tok[1]),
                "name": tok[2],
                "size": int(tok[3]),
                "sha256": tok[4].lower() if len(tok) > 4 else None,
            })
        else:
            raise ValueError(f"{path}: unknown manifest line: {ln!r}")
    if info["size"] is None or not info["parts"]:
        raise ValueError(f"{path}: manifest missing size/parts")
    if "expected_parts" in info and info["expected_parts"] != len(info["parts"]):
        raise ValueError(f"{path}: parts count mismatch")
    if sum(p["size"] for p in info["parts"]) != info["size"]:
        raise ValueError(f"{path}: sum of part sizes != size")
    for i, p in enumerate(info["parts"]):
        if p["index"] != i:
            raise ValueError(f"{path}: part indices not sequential")
        if "/" in p["name"] or "\\" in p["name"] or p["name"] in (".", ".."):
            raise ValueError(f"{path}: invalid part filename {p['name']!r}")
    return info


def split_file(src: Path, base_out: Path, chunk_size: int, force: bool) -> dict | None:
    size = src.stat().st_size
    if size <= chunk_size:
        return None
    if chunk_size > FAT32_LIMIT:
        raise SystemExit(f"chunk size {chunk_size} exceeds FAT32 file limit {FAT32_LIMIT}")
    part_count = (size + chunk_size - 1) // chunk_size
    if part_count > 999:
        raise SystemExit(f"{src}: {part_count} parts exceeds .partNNN naming (999)")

    mpath = manifest_path_for(base_out)
    targets = [mpath] + [base_out.with_name(part_name(base_out.name, i)) for i in range(part_count)]
    existing = [t for t in targets if t.exists()]
    if existing and not force:
        raise SystemExit(
            f"output already exists: {existing[0]} (use --force to overwrite)"
        )
    base_out.parent.mkdir(parents=True, exist_ok=True)

    total_hash = hashlib.sha256()
    remaining = size
    done = 0
    parts: list[dict] = []
    last_report = time.time()
    t0 = time.time()
    print(f"split {src} ({fmt_size(size)}) -> {base_out} in {part_count} parts, chunk {fmt_size(chunk_size)}", flush=True)
    with open(src, "rb") as fin:
        for i in range(part_count):
            want = min(chunk_size, remaining)
            pname = part_name(base_out.name, i)
            ppath = base_out.with_name(pname)
            tmp = base_out.with_name(pname + ".tmp")
            ph = hashlib.sha256()
            written = 0
            try:
                with open(tmp, "wb") as fout:
                    while written < want:
                        block = fin.read(min(COPY_BUF, want - written))
                        if not block:
                            raise RuntimeError(f"unexpected EOF in {src}")
                        fout.write(block)
                        ph.update(block)
                        total_hash.update(block)
                        written += len(block)
                        done += len(block)
                        if time.time() - last_report >= 10.0 and done < size:
                            elapsed = max(time.time() - t0, 1e-6)
                            print(f"  progress {done / size * 100:5.1f}%  {fmt_size(done)}  {done / elapsed / (1024 ** 2):.0f} MiB/s", flush=True)
                            last_report = time.time()
                os.replace(tmp, ppath)
            except BaseException:
                if tmp.exists():
                    tmp.unlink()
                raise
            parts.append({"index": i, "name": pname, "size": want, "sha256": ph.hexdigest()})
            print(f"  wrote {pname}: {fmt_size(want)} sha256={ph.hexdigest()}", flush=True)
            remaining -= want

    total_sha = total_hash.hexdigest()
    text = render_manifest(size, chunk_size, total_sha, parts)
    mtmp = mpath.with_name(mpath.name + ".tmp")
    mtmp.write_text(text, encoding="ascii", newline="\n")
    os.replace(mtmp, mpath)
    elapsed = max(time.time() - t0, 1e-6)
    print(f"  manifest {mpath.name}: size={size} sha256={total_sha} parts={len(parts)}  ({elapsed:.1f}s, {size / elapsed / (1024 ** 2):.0f} MiB/s)", flush=True)
    return {"size": size, "sha256": total_sha, "parts": parts, "manifest": str(mpath)}


def verify_manifest(manifest: Path, original: Path | None) -> int:
    info = parse_manifest(manifest)
    base_dir = manifest.parent
    errors = 0
    print(f"manifest: {manifest}")
    print(f"  size={info['size']} chunk_size={info['chunk_size']} parts={len(info['parts'])}")
    total = 0
    for p in info["parts"]:
        pp = base_dir / p["name"]
        if not pp.is_file():
            print(f"  FAIL missing part {pp}")
            errors += 1
            continue
        actual_size = pp.stat().st_size
        if actual_size != p["size"]:
            print(f"  FAIL {p['name']}: size {actual_size} != {p['size']}")
            errors += 1
            continue
        if actual_size > FAT32_LIMIT:
            print(f"  FAIL {p['name']}: exceeds FAT32 limit")
            errors += 1
        if p["sha256"]:
            _, got = sha256_file(pp)
            if got != p["sha256"]:
                print(f"  FAIL {p['name']}: sha256 mismatch ({got} != {p['sha256']})")
                errors += 1
                continue
        total += actual_size
        print(f"  OK {p['name']}: {fmt_size(actual_size)} sha256={p['sha256'] or '-'}")
    if total != info["size"]:
        print(f"  FAIL sum of part sizes {total} != manifest size {info['size']}")
        errors += 1
    if original is not None:
        osize = original.stat().st_size
        if osize != info["size"]:
            print(f"  FAIL original size {osize} != manifest size {info['size']}")
            errors += 1
        else:
            print(f"  hashing original {original} ({fmt_size(osize)}) ...", flush=True)
            _, osha = sha256_file(original)
            if osha != info["sha256"]:
                print(f"  FAIL original sha256 {osha} != manifest sha256 {info['sha256']}")
                errors += 1
            else:
                print(f"  OK original sha256 matches manifest: {osha}")
    print("VERIFY:", "PASS" if errors == 0 else f"FAIL ({errors} errors)")
    return 0 if errors == 0 else 1


def collect_inputs(args: argparse.Namespace) -> tuple[list[tuple[Path, Path]], Path]:
    """Returns [(source_file, base_out_path)] and out_dir."""
    if bool(args.input) == bool(args.input_dir):
        raise SystemExit("specify exactly one of --input or --input-dir")
    if args.input:
        src = Path(args.input)
        if not src.is_file():
            raise SystemExit(f"input not found: {src}")
        out_dir = Path(args.out_dir) if args.out_dir else src.parent
        return [(src, out_dir / src.name)], out_dir
    in_dir = Path(args.input_dir)
    if not in_dir.is_dir():
        raise SystemExit(f"input dir not found: {in_dir}")
    if not args.out_dir:
        raise SystemExit("--out-dir is required with --input-dir")
    out_dir = Path(args.out_dir)
    out_resolved = out_dir.resolve()
    in_resolved = in_dir.resolve()
    if out_resolved == in_resolved or in_resolved in out_resolved.parents:
        raise SystemExit("--out-dir must not be inside --input-dir")
    items = []
    for dp, dn, fn in os.walk(in_dir):
        dn.sort()
        for f in sorted(fn):
            p = Path(dp) / f
            rel = p.relative_to(in_dir)
            items.append((p, out_dir / rel))
    return items, out_dir


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--input", help="single file to split")
    ap.add_argument("--input-dir", help="directory tree to scan; files above chunk size are split")
    ap.add_argument("--out-dir", help="output directory (mirrors relative paths with --input-dir)")
    ap.add_argument("--chunk-size", type=lambda s: int(s, 0), default=DEFAULT_CHUNK_SIZE,
                    help=f"max part size in bytes (default {DEFAULT_CHUNK_SIZE:#x} = 4 GiB - 64 KiB)")
    ap.add_argument("--force", action="store_true", help="overwrite existing parts/manifest")
    ap.add_argument("--dry-run", action="store_true", help="only list files that would be split")
    ap.add_argument("--verify-manifest", help="verify an existing .wd2split manifest and its parts")
    ap.add_argument("--original", help="with --verify-manifest: also verify SHA-256 against the original file")
    ap.add_argument("--list-manifest", help="print parsed manifest contents")
    args = ap.parse_args()

    if args.verify_manifest:
        return verify_manifest(Path(args.verify_manifest),
                               Path(args.original) if args.original else None)
    if args.list_manifest:
        info = parse_manifest(Path(args.list_manifest))
        print(f"size={info['size']} chunk_size={info['chunk_size']} sha256={info['sha256']}")
        for p in info["parts"]:
            print(f"  [{p['index']:03d}] {p['name']} {p['size']} {p['sha256']}")
        return 0

    items, out_dir = collect_inputs(args)
    todo = []
    for src, base_out in items:
        size = src.stat().st_size
        if size > args.chunk_size:
            todo.append((src, base_out, size))
        elif args.input:
            print(f"skip {src}: {fmt_size(size)} <= chunk size, no split needed")
    if not todo:
        print(f"no files above {fmt_size(args.chunk_size)} (nothing to split)")
        return 0
    total_bytes = sum(s for _, _, s in todo)
    print(f"{len(todo)} file(s) to split, total {fmt_size(total_bytes)}, out-dir {out_dir}")
    if args.dry_run:
        for src, base_out, size in todo:
            parts = (size + args.chunk_size - 1) // args.chunk_size
            print(f"  would split {src} ({fmt_size(size)}) -> {base_out} ({parts} parts)")
        return 0
    for src, base_out, _ in todo:
        split_file(src, base_out, args.chunk_size, args.force)
    return 0


if __name__ == "__main__":
    sys.exit(main())
