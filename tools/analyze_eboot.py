#!/usr/bin/env python3
"""
Analyze a decrypted PS4 SCE ELF (eboot) and emit JSON reports.

This is a first-pass analyzer for the WD2 static-recompilation project.
It does NOT require proprietary SDKs. It parses standard ELF structures and
the SCE PT_SCE_DYNLIBDATA segment for module/library name strings.

Usage:
  python tools/analyze_eboot.py --elf <path-to-eboot.elf> --out <analysis-dir>
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
from pathlib import Path

PT = {
    0: "PT_NULL", 1: "PT_LOAD", 2: "PT_DYNAMIC", 3: "PT_INTERP", 4: "PT_NOTE",
    5: "PT_SHLIB", 6: "PT_PHDR", 7: "PT_TLS",
    0x61000000: "PT_SCE_DYNLIBDATA",
    0x61000001: "PT_SCE_PROCPARAM",
    0x61000010: "PT_SCE_RELRO",
    0x6474E550: "PT_GNU_EH_FRAME",
    0x6FFFFF00: "PT_SCE_VERSION",
    0x6FFFFF01: "PT_SCE_COMMENT",
}

SCE_DYNLIBDATA = 0x61000000
SCE_RELRO = 0x61000010

# SCE dynamic tag names (best-effort; values are SCE-specific layout)
DT_SCE = {
    0x61000007: "DT_SCE_FINGERPRINT",
    0x61000009: "DT_SCE_FILENAME",
    0x6100000D: "DT_SCE_MODULE_INFO",
    0x6100000F: "DT_SCE_NEEDED_MODULE",
    0x61000011: "DT_SCE_MODULE_ATTR",
    0x61000013: "DT_SCE_EXPORT_LIB",
    0x61000015: "DT_SCE_IMPORT_LIB",
    0x61000017: "DT_SCE_EXPORT_LIB_ATTR",
    0x61000019: "DT_SCE_IMPORT_LIB_ATTR",
    0x6100001D: "DT_SCE_STUB_MODULE_NAME",
    0x6100001F: "DT_SCE_STUB_MODULE_VERSION",
    0x61000021: "DT_SCE_STUB_LIBRARY_NAME",
    0x61000023: "DT_SCE_STUB_LIBRARY_VERSION",
    0x61000025: "DT_SCE_HASH",
    0x61000027: "DT_SCE_PLTGOT",
    0x61000029: "DT_SCE_JMPREL",
    0x6100002B: "DT_SCE_PLTREL",
    0x6100002D: "DT_SCE_PLTRELSZ",
    0x6100002F: "DT_SCE_RELA",
    0x61000031: "DT_SCE_RELASZ",
    0x61000033: "DT_SCE_RELAENT",
    0x61000035: "DT_SCE_STRTAB",      # offset within PT_SCE_DYNLIBDATA
    0x61000037: "DT_SCE_STRSZ",
    0x61000039: "DT_SCE_SYMTAB",      # offset within PT_SCE_DYNLIBDATA
    0x6100003B: "DT_SCE_SYMENT",
    0x6100003D: "DT_SCE_HASHSZ",
    0x6100003F: "DT_SCE_SYMTABSZ",
}


def u64(d: bytes, off: int) -> int:
    return struct.unpack_from("<Q", d, off)[0]


def u32(d: bytes, off: int) -> int:
    return struct.unpack_from("<I", d, off)[0]


def u16(d: bytes, off: int) -> int:
    return struct.unpack_from("<H", d, off)[0]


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


def parse_elf(path: Path) -> dict:
    d = path.read_bytes()
    if d[:4] != b"\x7fELF":
        raise ValueError("not an ELF file")
    if d[4] != 2 or d[5] != 1:
        raise ValueError("expected ELF64 little-endian")

    e_type = u16(d, 0x10)
    e_machine = u16(d, 0x12)
    e_entry = u64(d, 0x18)
    e_phoff = u64(d, 0x20)
    e_shoff = u64(d, 0x28)
    e_flags = u32(d, 0x30)
    e_ehsize = u16(d, 0x34)
    e_phentsize = u16(d, 0x36)
    e_phnum = u16(d, 0x38)
    e_shentsize = u16(d, 0x3A)
    e_shnum = u16(d, 0x3C)

    phdrs = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack_from(
            "<IIQQQQQQ", d, off
        )
        phdrs.append(
            {
                "index": i,
                "type": hex(p_type),
                "type_name": PT.get(p_type, "UNKNOWN"),
                "flags": hex(p_flags),
                "offset": hex(p_offset),
                "vaddr": hex(p_vaddr),
                "paddr": hex(p_paddr),
                "filesz": p_filesz,
                "memsz": p_memsz,
                "align": hex(p_align),
            }
        )

    # Dynamic
    dyn_entries = []
    dyn_ph = None
    for p in phdrs:
        if int(p["type"], 16) == 2:
            dyn_ph = p
            break
    if dyn_ph:
        off = int(dyn_ph["offset"], 16)
        size = dyn_ph["filesz"]
        for i in range(0, size, 16):
            tag, val = struct.unpack_from("<QQ", d, off + i)
            dyn_entries.append(
                {
                    "tag": hex(tag),
                    "name": DT_SCE.get(tag, "UNKNOWN"),
                    "value": hex(val),
                    "value_dec": val,
                }
            )

    # SCE_DYNLIBDATA blob (contains module names / NID-related data; layout is SCE-specific)
    dynlib_blob = b""
    dynlib_off = 0
    for p in phdrs:
        if int(p["type"], 16) == SCE_DYNLIBDATA and p["filesz"] > 0:
            dynlib_off = int(p["offset"], 16)
            dynlib_blob = d[dynlib_off : dynlib_off + p["filesz"]]
            break

    def read_dynlib_cstr(name_off: int) -> str | None:
        # For this WD2 dump, DT_SCE_STRTAB is an offset within PT_SCE_DYNLIBDATA,
        # and name_off values in module/lib entries are relative to that strtab.
        if not dynlib_blob:
            return None
        if strtab_off is None:
            return None
        abs_off = strtab_off + name_off
        if abs_off < 0 or abs_off >= len(dynlib_blob):
            return None
        end = dynlib_blob.find(b"\x00", abs_off)
        if end == -1:
            end = len(dynlib_blob)
        try:
            return dynlib_blob[abs_off:end].decode("utf-8")
        except UnicodeDecodeError:
            return dynlib_blob[abs_off:end].decode("latin1", errors="ignore")

    # Decode module/library names from dynamic entries using the dynlibdata strtab.
    dyn_map: dict[int, list[int]] = {}
    for e in dyn_entries:
        tag = int(e["tag"], 16)
        dyn_map.setdefault(tag, []).append(int(e["value"], 16))

    strtab_off = dyn_map.get(0x61000035, [None])[0]
    strsz = dyn_map.get(0x61000037, [0])[0]
    needed_modules = []
    for raw in dyn_map.get(0x6100000F, []):
        name_off = raw & 0xFFFF
        mod_id = (raw >> 48) & 0xFFFF
        needed_modules.append(
            {
                "raw": hex(raw),
                "module_id": mod_id,
                "name_offset": name_off,
                "name": read_dynlib_cstr(name_off) if strtab_off is not None else None,
            }
        )

    import_libs = []
    for raw in dyn_map.get(0x61000015, []):
        name_off = raw & 0xFFFF
        mod_id = (raw >> 48) & 0xFFFF
        ver = (raw >> 32) & 0xFFFF
        import_libs.append(
            {
                "raw": hex(raw),
                "module_id": mod_id,
                "version": ver,
                "name_offset": name_off,
                "name": read_dynlib_cstr(name_off) if strtab_off is not None else None,
            }
        )

    export_libs = []
    for raw in dyn_map.get(0x61000013, []):
        name_off = raw & 0xFFFF
        mod_id = (raw >> 48) & 0xFFFF
        ver = (raw >> 32) & 0xFFFF
        export_libs.append(
            {
                "raw": hex(raw),
                "module_id": mod_id,
                "version": ver,
                "name_offset": name_off,
                "name": read_dynlib_cstr(name_off) if strtab_off is not None else None,
            }
        )

    # Strings from SCE_DYNLIBDATA (human-readable scan)
    module_names = []
    library_names = []
    dynlib_strings = []
    if dynlib_blob:
        for m in re.finditer(rb"[\x20-\x7e]{4,}", dynlib_blob):
            s = m.group().decode("latin1", errors="ignore")
            dynlib_strings.append({"offset": m.start(), "value": s})
            if s.startswith("lib") and (s.endswith(".prx") or s.endswith(".sprx")):
                module_names.append(s)
            elif s.startswith("lib") and "." not in s and len(s) < 80:
                library_names.append(s)

    # de-dup preserve order
    def dedup(xs):
        seen = set()
        out = []
        for x in xs:
            if x not in seen:
                seen.add(x)
                out.append(x)
        return out

    module_names = dedup(module_names)
    library_names = dedup(library_names)

    # Interesting string markers
    markers = {}
    for needle in [
        b"libSceGnmDriver", b"libSceFios2", b"sceFios", b"GNM", b"GNF",
        b"WatchDogs", b"Disrupt", b"Dunia", b"shadersobj.dat", b"PSSL",
        b"DirectMemory", b"RenderDoc", b"Fios2", b"libScePad", b"libSceNp",
        b"libSceSaveData", b"libSceVideoOut", b"libSceAudioOut", b"libSceAjm",
    ]:
        markers[needle.decode("latin1", errors="ignore")] = d.count(needle)

    sce_counts = {
        "needed_modules": len(needed_modules),
        "import_libs": len(import_libs),
        "export_libs": len(export_libs),
        "dynsym_count_estimate": None,
        "jmprel_count_estimate": None,
        "rela_count_estimate": None,
    }
    symtabsz = dyn_map.get(0x6100003F, [None])[0]
    syment = dyn_map.get(0x6100003B, [24])[0] or 24
    jmprelsz = dyn_map.get(0x6100002D, [None])[0]
    relasz = dyn_map.get(0x61000031, [None])[0]
    relaent = dyn_map.get(0x61000033, [24])[0] or 24
    if symtabsz is not None:
        sce_counts["dynsym_count_estimate"] = symtabsz // syment
    if jmprelsz is not None:
        sce_counts["jmprel_count_estimate"] = jmprelsz // 24  # common SCE JMPREL entry size
    if relasz is not None:
        sce_counts["rela_count_estimate"] = relasz // relaent

    sha256 = hashlib.sha256(d).hexdigest().upper()

    return {
        "file": str(path),
        "size": len(d),
        "sha256": sha256,
        "header": {
            "type": hex(e_type),
            "machine": hex(e_machine),
            "entry": hex(e_entry),
            "phoff": hex(e_phoff),
            "shoff": hex(e_shoff),
            "flags": hex(e_flags),
            "ehsize": e_ehsize,
            "phentsize": e_phentsize,
            "phnum": e_phnum,
            "shentsize": e_shentsize,
            "shnum": e_shnum,
            "os_abi": d[7],
            "note": "SCE ELF64 x86-64 (PS4). No section headers in this dump.",
        },
        "program_headers": phdrs,
        "dynamic": {
            "count": len(dyn_entries),
            "entries": dyn_entries,
        },
        "sce": {
            "dynlibdata_file_offset": hex(dynlib_off) if dynlib_off else None,
            "strtab_offset_in_dynlibdata": hex(strtab_off) if strtab_off is not None else None,
            "strsz": strsz,
            "counts": sce_counts,
            "needed_modules": needed_modules,
            "import_libs": import_libs,
            "export_libs": export_libs,
        },
        "sce_dynlibdata": {
            "module_file_names": module_names,
            "library_names": library_names,
            "strings_count": len(dynlib_strings),
            "strings_preview": dynlib_strings[:200],
        },
        "markers": markers,
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--elf", required=True, help="Path to decrypted PS4 eboot.elf")
    ap.add_argument("--out", required=True, help="Output directory for JSON reports")
    args = ap.parse_args()

    elf = Path(args.elf)
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    report = parse_elf(elf)
    (out / "eboot_report.json").write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")

    # compact imports summary with categories for shim-priority planning
    needed_cat = [dict(m, category=categorize_module(m.get("name"))) for m in report["sce"]["needed_modules"]]
    lib_cat = [dict(m, category=categorize_module(m.get("name"))) for m in report["sce"]["import_libs"]]
    sce_counts = report["sce"]["counts"]
    imports = {
        "source_elf_sha256": report["sha256"],
        "entry": report["header"]["entry"],
        "needed_modules": needed_cat,
        "import_libs": lib_cat,
        "export_libs": report["sce"]["export_libs"],
        "counts": {
            "needed_modules": len(needed_cat),
            "import_libs": len(lib_cat),
            "export_libs": len(report["sce"]["export_libs"]),
            "dynsym_est": sce_counts.get("dynsym_count_estimate"),
            "jmprel_est": sce_counts.get("jmprel_count_estimate"),
            "rela_est": sce_counts.get("rela_count_estimate"),
        },
        "module_file_names": report["sce_dynlibdata"]["module_file_names"],
        "library_names": report["sce_dynlibdata"]["library_names"],
        "dynamic_count": report["dynamic"]["count"],
        "phnum": len(report["program_headers"]),
        "size": report["size"],
        "sha256": report["sha256"],
    }
    (out / "import_modules.json").write_text(json.dumps(imports, indent=2, ensure_ascii=False), encoding="utf-8")

    # human-readable summary
    lines = []
    lines.append(f"File: {report['file']}")
    lines.append(f"Size: {report['size']}")
    lines.append(f"SHA256: {report['sha256']}")
    lines.append(f"Entry: {report['header']['entry']}")
    lines.append(f"PHDRs: {len(report['program_headers'])}")
    lines.append(f"Dynamic entries: {report['dynamic']['count']}")
    lines.append("")
    lines.append("Program headers:")
    for p in report["program_headers"]:
        lines.append(
            f"  [{p['index']}] {p['type_name']:20} type={p['type']:<10} flags={p['flags']:<6} "
            f"off={p['offset']:<10} va={p['vaddr']:<12} filesz={p['filesz']:<10} memsz={p['memsz']:<10}"
        )
    lines.append("")
    lines.append("SCE counts:")
    for k, v in report["sce"]["counts"].items():
        lines.append(f"  {k}: {v}")
    lines.append("")
    lines.append("Needed modules (decoded from SCE dynamic + dynlibdata strtab):")
    for m in report["sce"]["needed_modules"]:
        lines.append(f"  [{m['module_id']:>2}] {m['name']} (name_off={m['name_offset']}, raw={m['raw']})")
    lines.append("")
    lines.append("Import libraries (decoded):")
    for m in report["sce"]["import_libs"]:
        lines.append(f"  [{m['module_id']:>2}] {m['name']} ver={m['version']} (name_off={m['name_offset']}, raw={m['raw']})")
    (out / "eboot_summary.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")

    print(f"Wrote {out / 'eboot_report.json'}")
    print(f"Wrote {out / 'import_modules.json'}")
    print(f"Wrote {out / 'eboot_summary.txt'}")


if __name__ == "__main__":
    main()
