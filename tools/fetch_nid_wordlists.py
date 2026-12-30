#!/usr/bin/env python3
"""Fetch the pinned MIT/Apache-2.0 NID wordlists from pedrocluis/sce-elf.

The wordlists contain only *candidate symbol names* (standard C/POSIX names
plus Sony API identifiers verified by their public NID hash). NIDs are
one-way: the resolver hashes each name with the public Orbis NID salt and
matches the resulting 11-character token against eboot imports. A guessed
name that is not real simply never matches.

Source: https://github.com/pedrocluis/sce-elf (MIT OR Apache-2.0)
Pinned commit: 2b7c12d8d05ecd7d7ded8c7a6c613515eeef1b70

Usage:
  py -3 tools/fetch_nid_wordlists.py [--out third_party/sce-elf-names]
"""
from __future__ import annotations

import argparse
import hashlib
import urllib.request
from pathlib import Path

REPO = "pedrocluis/sce-elf"
COMMIT = "2b7c12d8d05ecd7d7ded8c7a6c613515eeef1b70"
BASE = f"https://raw.githubusercontent.com/{REPO}/{COMMIT}"
FILES = {
    "sce.txt": "sce-elf/names/sce.txt",
    "libc.txt": "sce-elf/names/libc.txt",
    "README.md": "sce-elf/names/README.md",
    "LICENSE-APACHE": "LICENSE-APACHE",
    "LICENSE-MIT": "LICENSE-MIT",
}

SOURCE_TXT = f"""Vendored NID candidate wordlists
================================
Repository : https://github.com/{REPO}
Commit     : {COMMIT}
License    : MIT OR Apache-2.0 (see LICENSE-MIT, LICENSE-APACHE)
Files      : sce.txt, libc.txt, README.md (from sce-elf/names/)
Runtime    : NOT linked into any binary. Used offline by tools/resolve_nids.py
             to reverse one-way Orbis NIDs by hashing candidate names.

No third-party NID database is reproduced here; see names/README.md in the
upstream repository for how the names were produced and verified.
extra_verified.txt is local to this project (see EXTRA_SOURCES.md) and is not
overwritten by the fetch script.
"""


def download(url: str) -> bytes:
    req = urllib.request.Request(url, headers={"User-Agent": "wd2-recomp-nid-fetch"})
    with urllib.request.urlopen(req, timeout=60) as r:
        return r.read()


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument(
        "--out",
        default=str(Path(__file__).resolve().parents[1] / "third_party" / "sce-elf-names"),
    )
    args = ap.parse_args()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    for name, rel in FILES.items():
        data = download(f"{BASE}/{rel}")
        (out / name).write_bytes(data)
        print(f"{name:16} {len(data):7} bytes  sha256={hashlib.sha256(data).hexdigest()}")
    (out / "SOURCE.txt").write_text(SOURCE_TXT, encoding="utf-8")
    print(f"wrote {out}")


if __name__ == "__main__":
    main()
