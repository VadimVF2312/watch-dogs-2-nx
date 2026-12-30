#!/usr/bin/env python3
"""Index data_orbis packs (relative path + size only; never copies game data)."""
from __future__ import annotations

import argparse
import json
from pathlib import Path


def main() -> None:
    root = Path(__file__).resolve().parents[1]
    ap = argparse.ArgumentParser()
    ap.add_argument("--data-orbis", required=True)
    ap.add_argument("--out", default=str(root / "analysis" / "data_orbis_index.json"))
    args = ap.parse_args()

    base = Path(args.data_orbis)
    if not base.is_dir():
        raise SystemExit(f"data_orbis directory not found: {base}")
    rows = []
    for p in sorted(base.rglob("*")):
        if p.is_file():
            rows.append({"path": p.relative_to(base).as_posix(), "size": p.stat().st_size})
    Path(args.out).write_text(json.dumps(rows, indent=2) + "\n", encoding="utf-8")
    total = sum(r["size"] for r in rows)
    print(f"indexed {len(rows)} files, total {total} bytes -> {args.out}")


if __name__ == "__main__":
    main()
