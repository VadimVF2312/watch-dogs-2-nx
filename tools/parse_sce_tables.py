#!/usr/bin/env python3
"""Parse SCE-specific tables from a decrypted PS4 Watch Dogs 2 eboot.elf.

Verified against Watch Dogs 2 CUSA04295 v01.18 (eboot.elf SHA256
0AF97B449D52F1DCBCC419E766A4C962BC86F06D27471AB52913573250966414).

What this script decodes (SCE layout, not standard SysV ELF):
  - DT_SCE_NEEDED_MODULE / DT_SCE_IMPORT_LIB entries + PT_SCE_DYNLIBDATA string table
  - SCE symbol table (813 entries; names are encoded "NID#library#module" tokens)
  - SCE JMPREL/PLT import slots (790 entries, relocation type 7)
  - SCE RELA table (525,379 entries; mostly R_X86_64_RELATIVE type 8)
  - exports compiled C/JSON/CSV/binary artifacts for loader and next stages

SCE tag values for strtab/symtab/jmprel/rela are offsets inside the
PT_SCE_DYNLIBDATA segment for this executable. Do not treat them as standard
DT_STRTAB/DT_SYMTAB virtual addresses.

Outputs (written to --out, default ../analysis):
  sce_tables.json
  import_modules.json? (not rewritten here; see analyze_eboot.py)
  symbols_nid.json / symbols_nid.csv
  jmprel_import_slots.json / jmprel_import_slots.csv / jmprel_slots.bin
  rela_summary.json / rela_relative.bin / rela_symbolic.json / rela_symbolic.bin
  dispatch_tables.h
  nid_db_template.json
  unknown_nids.txt
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import struct
from collections import Counter, defaultdict
from pathlib import Path

# ELF / SCE constants
PT_LOAD = 1
PT_DYNAMIC = 2
PT_SCE_DYNLIBDATA = 0x61000000

DT_SCE_NEEDED_MODULE = 0x6100000F
DT_SCE_IMPORT_LIB = 0x61000015
DT_SCE_EXPORT_LIB = 0x61000013
DT_SCE_STRTAB = 0x61000035
DT_SCE_STRSZ = 0x61000037
DT_SCE_SYMTAB = 0x61000039
DT_SCE_SYMENT = 0x6100003B
DT_SCE_SYMTABSZ = 0x6100003F
DT_SCE_JMPREL = 0x61000029
DT_SCE_PLTRELSZ = 0x6100002D
DT_SCE_RELA = 0x6100002F
DT_SCE_RELASZ = 0x61000031
DT_SCE_RELAENT = 0x61000033

R_X86_64_64 = 1
R_X86_64_GLOB_DAT = 6
R_X86_64_JUMP_SLOT = 7
R_X86_64_RELATIVE = 8

# Sony's base64 alphabet (standard alphabet with '+'/'-' swapped for '+/-').
SCE_B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-"


def categorize_module(name: str | None) -> str:
    n = (name or "").lower()
    if "gnm" in n or "videoout" in n or "gpu" in n:
        return "graphics"
    if "pad" in n:
        return "input"
    if "audio" in n or "ajm" in n:
        return "audio"
    if "save" in n:
        return "save"
    if "net" in n or "http" in n or "ssl" in n or "np" in n:
        return "network_np"
    if "fios" in n:
        return "filesystem"
    if "kernel" in n:
        return "kernel"
    if n == "libc" or "posix" in n:
        return "libc"
    if "user" in n or "systemservice" in n:
        return "system"
    if "dialog" in n or "ime" in n or "msg" in n or "common" in n or "signin" in n:
        return "ui_dialog"
    if "playgo" in n or "appcontent" in n:
        return "content"
    if "rtc" in n:
        return "time"
    return "misc"


def sce_b64_index(token: str) -> int | None:
    if len(token) != 1 or token not in SCE_B64:
        return None
    return SCE_B64.index(token)


def u16(d: bytes, o: int) -> int:
    return struct.unpack_from("<H", d, o)[0]


def u32(d: bytes, o: int) -> int:
    return struct.unpack_from("<I", d, o)[0]


def u64(d: bytes, o: int) -> int:
    return struct.unpack_from("<Q", d, o)[0]


def cstr_at(blob: bytes, off: int, limit: int | None = None) -> str:
    if off < 0 or off >= len(blob):
        return ""
    end = blob.find(b"\x00", off)
    if end == -1:
        end = len(blob)
    if limit is not None:
        end = min(end, off + limit)
    return blob[off:end].decode("utf-8", errors="ignore")


def parse(path: Path, outdir: Path) -> None:
    d = path.read_bytes()
    if d[:4] != b"\x7fELF" or d[4] != 2 or d[5] != 1:
        raise ValueError("expected ELF64 little-endian file")
    e_entry = u64(d, 0x18)
    e_phoff = u64(d, 0x20)
    e_phentsize = u16(d, 0x36)
    e_phnum = u16(d, 0x38)

    phdrs = []
    for i in range(e_phnum):
        o = e_phoff + i * e_phentsize
        p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack_from(
            "<IIQQQQQQ", d, o
        )
        phdrs.append((p_type, p_flags, p_offset, p_vaddr, p_filesz, p_memsz, p_align))

    def first_of(ptype: int):
        return next((p for p in phdrs if p[0] == ptype), None)

    dyn = first_of(PT_DYNAMIC)
    dynlib = first_of(PT_SCE_DYNLIBDATA)
    if dyn is None:
        raise ValueError("PT_DYNAMIC not found")
    if dynlib is None:
        raise ValueError("PT_SCE_DYNLIBDATA not found")

    dynlib_off, dynlib_sz = dynlib[2], dynlib[4]
    blob = d[dynlib_off : dynlib_off + dynlib_sz]

    # Dynamic tags
    dyn_entries = []
    off, size = dyn[2], dyn[4]
    for i in range(0, size, 16):
        tag, val = struct.unpack_from("<QQ", d, off + i)
        dyn_entries.append((tag, val))
    tags: dict[int, list[int]] = defaultdict(list)
    for t, v in dyn_entries:
        tags[t].append(v)

    strtab_off = tags[DT_SCE_STRTAB][0] if tags.get(DT_SCE_STRTAB) else 0
    strsz = tags[DT_SCE_STRSZ][0] if tags.get(DT_SCE_STRSZ) else 0

    def decode_name(name_off: int) -> str:
        return cstr_at(blob, strtab_off + name_off, strsz)

    def decode_mod_lib(tag: int) -> list[dict]:
        out = []
        for raw in tags.get(tag, []):
            name_off = raw & 0xFFFF
            mod_id = (raw >> 48) & 0xFFFF
            version = (raw >> 32) & 0xFFFF
            out.append(
                {
                    "module_id": mod_id,
                    "version": version,
                    "name": decode_name(name_off),
                    "name_offset": name_off,
                    "raw": hex(raw),
                }
            )
        return out

    needed = decode_mod_lib(DT_SCE_NEEDED_MODULE)
    imports = decode_mod_lib(DT_SCE_IMPORT_LIB)
    exports = decode_mod_lib(DT_SCE_EXPORT_LIB)

    # Prefer category labels from analyze_eboot.py's import_modules.json when
    # present, so all artifacts agree. Otherwise classify from the library name.
    categories: dict[int, str] = {}
    mods_path = outdir / "import_modules.json"
    if mods_path.exists():
        try:
            mods = json.loads(mods_path.read_text(encoding="utf-8"))
            categories = {x["module_id"]: x.get("category", "") for x in mods.get("import_libs", [])}
        except (ValueError, KeyError, TypeError):
            categories = {}
    for x in imports:
        x["category"] = categories.get(x["module_id"]) or categorize_module(x.get("name"))
    libs_by_index = {x["module_id"]: x for x in imports}

    # SCE symbol table: 24-byte ELF64_Sym entries with st_name relative to SCE strtab.
    symtab_off = tags[DT_SCE_SYMTAB][0]
    syment = tags[DT_SCE_SYMENT][0] if tags.get(DT_SCE_SYMENT) else 24
    symtabsz = tags[DT_SCE_SYMTABSZ][0] if tags.get(DT_SCE_SYMTABSZ) else 0
    sym_count = symtabsz // syment if syment else 0
    symbols: list[dict] = []
    for i in range(sym_count):
        o = dynlib_off + symtab_off + i * syment
        st_name, st_info, st_other, st_shndx, st_value, st_size = struct.unpack_from(
            "<IBBHQQ", d, o
        )
        full = decode_name(st_name) if st_name < strsz else ""
        parts = full.split("#") if full else []
        nid = parts[0] if parts else ""
        suffix = parts[1:] if len(parts) > 1 else []
        # SCE symbol names are "<NID>#<base64 import-lib index>#<link token>".
        # The first suffix token decodes to the DB_SCE_IMPORT_LIB entry index;
        # this resolves each import to its providing library even without a
        # NID -> human-name database.
        lib_idx = sce_b64_index(suffix[0]) if suffix else None
        lib = libs_by_index.get(lib_idx) if lib_idx is not None else None
        symbols.append(
            {
                "index": i,
                "name": full,
                "nid": nid,
                "suffix": suffix,
                "import_lib": lib_idx,
                "import_lib_name": lib["name"] if lib else None,
                "category": lib["category"] if lib else None,
                "name_off": st_name,
                "info": st_info,
                "bind": (st_info >> 4) & 0xF,
                "type": st_info & 0xF,
                "other": st_other,
                "shndx": st_shndx,
                "value": hex(st_value),
                "size": st_size,
            }
        )

    def sym_name(sym_idx: int) -> str:
        return symbols[sym_idx]["name"] if 0 <= sym_idx < len(symbols) else ""

    # JMPREL
    jmprel_off = tags[DT_SCE_JMPREL][0]
    pltrelsz = tags[DT_SCE_PLTRELSZ][0]
    jmp_count = pltrelsz // 24
    jmps: list[dict] = []
    for i in range(jmp_count):
        o = dynlib_off + jmprel_off + i * 24
        r_offset, r_info, r_addend = struct.unpack_from("<QQq", d, o)
        sym = r_info >> 32
        typ = r_info & 0xFFFFFFFF
        full = sym_name(sym)
        nid = symbols[sym]["nid"] if sym < len(symbols) else ""
        symref = symbols[sym] if sym < len(symbols) else {}
        jmps.append(
            {
                "index": i,
                "offset": hex(r_offset),
                "sym_index": sym,
                "type": typ,
                "addend": r_addend,
                "nid": nid,
                "name": full,
                "suffix": symref.get("suffix", []),
                "import_lib": symref.get("import_lib"),
                "import_lib_name": symref.get("import_lib_name"),
                "category": symref.get("category"),
            }
        )

    # RELA: type histogram and export
    rela_off = tags[DT_SCE_RELA][0]
    relasz = tags[DT_SCE_RELASZ][0]
    relaent = tags[DT_SCE_RELAENT][0] if tags.get(DT_SCE_RELAENT) else 24
    rela_count = relasz // relaent if relaent else 0

    rel_types: Counter[int] = Counter()
    rel_symbolic: list[dict] = []
    relative_entries: list[tuple[int, int]] = []
    for i in range(rela_count):
        o = dynlib_off + rela_off + i * relaent
        r_offset, r_info, r_addend = struct.unpack_from("<QQq", d, o)
        sym = r_info >> 32
        typ = r_info & 0xFFFFFFFF
        rel_types[typ] += 1
        if typ == R_X86_64_RELATIVE and sym == 0:
            relative_entries.append((r_offset, r_addend))
        else:
            sym_full = sym_name(sym)
            rel_symbolic.append(
                {
                    "offset": hex(r_offset),
                    "type": typ,
                    "sym": sym,
                    "addend": r_addend,
                    "nid": symbols[sym]["nid"] if sym < len(symbols) else "",
                    "name": sym_full,
                }
            )

    outdir.mkdir(parents=True, exist_ok=True)

    # 1) SCE tables summary
    suffix_groups: dict[str, int] = Counter()
    for j in jmps:
        suffix_groups["#".join(j["suffix"]) or "(none)"] += 1
    import_lib_counts = Counter(s["import_lib_name"] or "(unmapped)" for s in symbols)
    jmprel_lib_counts = Counter(j["import_lib_name"] or "(unmapped)" for j in jmps)
    mapped_symbols = sum(1 for s in symbols if s["import_lib"] is not None)
    sce_tables = {
        "meta": {
            "source": "eboot.elf",
            "sha256": hashlib.sha256(d).hexdigest().upper(),
            "entry": hex(e_entry),
            "note": (
                "SCE-specific dynamic layout: strtab/symtab/jmprel/rela values are offsets "
                "within PT_SCE_DYNLIBDATA. Symbol names are '<NID>#<base64 import-lib index>"
                "#<link token>'; the first suffix token maps each symbol to its import "
                "library without needing a NID-name database. Human names are resolved "
                "separately by tools/resolve_nids.py."
            ),
        },
        "needed_modules": needed,
        "import_libs": imports,
        "export_libs": exports,
        "counts": {
            "needed_modules": len(needed),
            "import_libs": len(imports),
            "export_libs": len(exports),
            "symbols": len(symbols),
            "symbols_with_import_lib": mapped_symbols,
            "jmprel": len(jmps),
            "rela": rela_count,
            "rela_relative": len(relative_entries),
            "rela_symbolic": len(rel_symbolic),
        },
        "rela_types": dict(rel_types),
        "jmprel_types": dict(Counter(j["type"] for j in jmps)),
        "symbols_by_import_lib": dict(import_lib_counts.most_common()),
        "jmprel_slots_by_import_lib": dict(jmprel_lib_counts.most_common()),
        "suffix_groups": dict(suffix_groups),
        "dynamic_tags": {hex(k): [hex(x) for x in v] for k, v in tags.items() if k >= 0x61000000},
    }
    (outdir / "sce_tables.json").write_text(
        json.dumps(sce_tables, indent=2, ensure_ascii=False), encoding="utf-8"
    )

    # 2) Symbols
    (outdir / "symbols_nid.json").write_text(
        json.dumps(symbols, indent=2, ensure_ascii=False), encoding="utf-8"
    )
    with (outdir / "symbols_nid.csv").open("w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["index", "nid", "full_name", "suffix", "import_lib", "import_lib_name",
                    "category", "name_off", "bind", "type", "shndx", "value", "size"])
        for s in symbols:
            w.writerow([s["index"], s["nid"], s["name"], "#".join(s["suffix"]),
                        "" if s["import_lib"] is None else s["import_lib"],
                        s["import_lib_name"] or "", s["category"] or "",
                        s["name_off"], s["bind"], s["type"], s["shndx"], s["value"], s["size"]])

    # 3) JMPREL slots
    (outdir / "jmprel_import_slots.json").write_text(
        json.dumps(jmps, indent=2, ensure_ascii=False), encoding="utf-8"
    )
    with (outdir / "jmprel_import_slots.csv").open("w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["index", "slot_offset", "sym_index", "reloc_type", "addend",
                    "nid", "full_name", "suffix", "import_lib", "import_lib_name", "category"])
        for j in jmps:
            w.writerow([j["index"], j["offset"], j["sym_index"], j["type"], j["addend"],
                        j["nid"], j["name"], "#".join(j["suffix"]),
                        "" if j["import_lib"] is None else j["import_lib"],
                        j["import_lib_name"] or "", j["category"] or ""])
    with (outdir / "jmprel_slots.bin").open("wb") as f:
        for j in jmps:
            r_offset, r_info, r_addend = struct.unpack_from(
                "<QQq", d, dynlib_off + jmprel_off + j["index"] * 24
            )
            f.write(struct.pack("<QQIq", r_offset, r_info, r_info >> 32, r_addend))

    # 4) RELA exports
    rela_summary = {
        "count": rela_count,
        "types": dict(rel_types),
        "relative_count": len(relative_entries),
        "symbolic_count": len(rel_symbolic),
        "notes": [
            "R_X86_64_RELATIVE (8): write load_bias + addend at offset.",
            "R_X86_64_64 (1): write resolved import symbol address + addend.",
            "R_X86_64_GLOB_DAT (6): write resolved import symbol address.",
            "R_X86_64_JUMP_SLOT (7): JMPREL/PLT slots (see jmprel_import_slots.json).",
        ],
    }
    (outdir / "rela_summary.json").write_text(
        json.dumps(rela_summary, indent=2, ensure_ascii=False), encoding="utf-8"
    )
    with (outdir / "rela_relative.bin").open("wb") as f:
        for r_offset, r_addend in relative_entries:
            f.write(struct.pack("<Qq", r_offset, r_addend))
    # Symbolic entries in encounter order: offset, raw r_info, sym index, addend.
    with (outdir / "rela_symbolic.bin").open("wb") as f:
        for i in range(rela_count):
            o = dynlib_off + rela_off + i * relaent
            r_offset, r_info, r_addend = struct.unpack_from("<QQq", d, o)
            sym = r_info >> 32
            typ = r_info & 0xFFFFFFFF
            if not (typ == R_X86_64_RELATIVE and sym == 0):
                f.write(struct.pack("<QQIq", r_offset, r_info, sym, r_addend))
    (outdir / "rela_symbolic.json").write_text(
        json.dumps(rel_symbolic, indent=2, ensure_ascii=False), encoding="utf-8"
    )

    # 5) NID DB template (unresolved). tools/resolve_nids.py fills names.
    nids: dict[str, dict] = {}
    for s in symbols:
        if s["name"]:
            nids.setdefault(
                s["nid"],
                {
                    "nid": s["nid"],
                    "full_name": s["name"],
                    "suffix": "#".join(s["suffix"]),
                    "import_lib": s["import_lib"],
                    "import_lib_name": s["import_lib_name"],
                    "category": s["category"],
                    "resolved_name": None,
                    "module_guess": None,
                },
            )
    nid_db = {
        "meta": {
            "title": "Watch Dogs 2 (CUSA04295 v01.18)",
            "eboot_sha256": hashlib.sha256(d).hexdigest().upper(),
            "total_unique_nids": len(nids),
            "resolved": 0,
            "note": (
                "Unresolved template. Run tools/resolve_nids.py (hashes pinned open "
                "wordlists) to produce analysis/nid_map.json and resolved artifacts. "
                "No proprietary SDK required."
            ),
        },
        "nids": sorted(nids.values(), key=lambda x: x["full_name"]),
    }
    (outdir / "nid_db_template.json").write_text(
        json.dumps(nid_db, indent=2, ensure_ascii=False), encoding="utf-8"
    )
    # dispatch_tables.h + unknown_nids.txt are emitted by tools/export_recomp_inputs.py
    # after optional NID resolution, so they include resolved names when available.

    print(f"source bytes: {len(d)}")
    print(f"entry: {hex(e_entry)}")
    print(f"needed modules: {len(needed)}  import libs: {len(imports)}  exports: {len(exports)}")
    print(f"symbols: {len(symbols)}  jmprel: {len(jmps)}  rela: {rela_count}")
    print(f"symbols mapped to import libs: {mapped_symbols}/{len(symbols)}")
    print(f"rela types: {dict(rel_types)}")
    print(f"rela relative: {len(relative_entries)}  symbolic: {len(rel_symbolic)}")
    print(f"unique jmprel NIDs: {len({j['nid'] for j in jmps})}")
    print(f"wrote artifacts to: {outdir}")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--elf", required=True, help="Path to decrypted PS4 eboot.elf")
    ap.add_argument("--out", default=str(Path(__file__).resolve().parents[1] / "analysis"))
    args = ap.parse_args()
    parse(Path(args.elf), Path(args.out))


if __name__ == "__main__":
    main()
