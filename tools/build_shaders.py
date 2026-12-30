#!/usr/bin/env python3
"""Compiles shader texts written by the Switch renderer with uam (devkitPro).

    python tools/build_shaders.py SOURCE... --out DIR

SOURCE is a folder with <hash>.vert/.frag/.geom/.comp files: `shaders/missing` of
the Switch build, or the folder named by WD2_SWITCH_SHADERS on the PC. DIR gets
<hash>.dksh and belongs to sdmc:/switch/wd2/shaders. Shaders that are already
there are skipped. The files are derived from the game: never publish them.
"""
import argparse
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

STAGES = {".vert": "vert", ".frag": "frag", ".geom": "geom", ".comp": "comp"}


def find_uam() -> str:
    for root in (os.environ.get("DEVKITPRO", ""), "C:/devkitPro", "/opt/devkitpro"):
        for name in ("uam.exe", "uam"):
            path = Path(root) / "tools" / "bin" / name
            if root and path.is_file():
                return str(path)
    sys.exit("uam not found; set DEVKITPRO")


def build(uam: str, source: Path, out: Path) -> str:
    target = out / (source.stem + ".dksh")
    if target.exists():
        return ""
    part = target.with_suffix(".tmp")
    try:
        run = subprocess.run([uam, "-s", STAGES[source.suffix], "-o", str(part), str(source)],
                             capture_output=True, text=True, timeout=120)
        text = (run.stdout + run.stderr).strip()
        if run.returncode == 0 and part.exists() and part.stat().st_size:
            part.replace(target)
            return ""
    except subprocess.TimeoutExpired:
        text = "takes too long"
    part.unlink(missing_ok=True)
    return text or "failed"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("source", nargs="+", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    files = sorted(p for d in args.source for p in d.iterdir() if p.suffix in STAGES)
    uam = find_uam()
    failed = 0
    with ThreadPoolExecutor(args.jobs) as pool:
        for path, error in zip(files, pool.map(lambda p: build(uam, p, args.out), files)):
            if error:
                failed += 1
                print(f"{path.name}: {error[:600]}")
    print(f"{len(files) - failed} of {len(files)} shaders ready in {args.out}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
