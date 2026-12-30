#!/usr/bin/env python3
"""Run the reproducible eboot analysis pipeline end-to-end.

Steps:
  1. tools/analyze_eboot.py        -> eboot_report.json, import_modules.json, ...
  2. tools/parse_sce_tables.py     -> symbols/jmprel/rela tables (SCE layout)
  3. tools/resolve_nids.py         -> NID hash resolution + generated C table
  4. tools/export_recomp_inputs.py -> dispatch_tables.h, unknown_nids.txt, modules header
  5. tools/index_data_orbis.py     -> data_orbis_index.json (optional, --data-orbis)

Usage:
  py -3 tools/run_pipeline.py --elf <eboot.elf> --data-orbis <data_orbis_dir>
"""
from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"


def run(args: list[str]) -> None:
    print("\n$", " ".join(f'"{a}"' if " " in a else a for a in args), flush=True)
    subprocess.run(args, check=True)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--elf", required=True)
    ap.add_argument("--data-orbis", default=None)
    ap.add_argument("--out", default=str(ROOT / "analysis"))
    ap.add_argument("--wordlists", default=str(ROOT / "third_party" / "sce-elf-names"))
    args = ap.parse_args()

    py = sys.executable
    out = Path(args.out)
    run([py, str(TOOLS / "analyze_eboot.py"), "--elf", args.elf, "--out", str(out)])
    run([py, str(TOOLS / "parse_sce_tables.py"), "--elf", args.elf, "--out", str(out)])
    run([py, str(TOOLS / "resolve_nids.py"), "--analysis", str(out), "--wordlists", args.wordlists])
    run([py, str(TOOLS / "export_recomp_inputs.py"), "--analysis", str(out)])
    if args.data_orbis:
        run([py, str(TOOLS / "index_data_orbis.py"), "--data-orbis", args.data_orbis,
             "--out", str(out / "data_orbis_index.json")])
    print("\nPipeline complete.")


if __name__ == "__main__":
    main()
