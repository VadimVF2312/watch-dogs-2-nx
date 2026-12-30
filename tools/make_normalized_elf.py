#!/usr/bin/env python3
"""Convert an SCE ELF64 eboot into a standard ET_EXEC ELF64 for analysis tools.

Ghidra's ELF loader and GNU objdump do not understand Sony's SCE program header
types (PT_SCE_DYNLIBDATA 0x61000000, PT_SCE_RELRO 0x61000010, ...) or the
ET_SCE_DYNEXEC (0xFE10) type. This tool emits a conventional x86-64 ET_EXEC
with only PT_LOAD program headers:

  - PT_LOAD segments keep their original guest VAs, flags, filesz and memsz
    (including BSS zero-fill via p_memsz > p_filesz).
  - PT_SCE_RELRO is emitted as a read-only PT_LOAD.
  - Section headers are intentionally absent (matching the stripped input).
  - The output is for static analysis/import labeling only; relocations are
    still applied by the project loader from the original SCE tables.

Usage:
  py -3 tools/make_normalized_elf.py --elf eboot.elf --out eboot.normalized.elf
"""
from __future__ import annotations

import argparse
import struct
from pathlib import Path

PT_LOAD = 1
PT_SCE_RELRO = 0x61000010
PAGE = 0x1000


def align_up(v: int, a: int) -> int:
    return (v + a - 1) & ~(a - 1)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--elf", required=True, help="Input decrypted SCE eboot.elf")
    ap.add_argument("--out", required=True, help="Output standard ELF64 path")
    args = ap.parse_args()

    src = Path(args.elf).read_bytes()
    if src[:4] != b"\x7fELF" or src[4] != 2 or src[5] != 1:
        raise SystemExit("input is not ELF64 little-endian")
    e_entry = struct.unpack_from("<Q", src, 0x18)[0]
    e_phoff = struct.unpack_from("<Q", src, 0x20)[0]
    e_phentsize = struct.unpack_from("<H", src, 0x36)[0]
    e_phnum = struct.unpack_from("<H", src, 0x38)[0]

    segs = []
    for i in range(e_phnum):
        o = e_phoff + i * e_phentsize
        p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack_from(
            "<IIQQQQQQ", src, o
        )
        if p_type == PT_LOAD or p_type == PT_SCE_RELRO:
            if p_offset + p_filesz > len(src):
                raise SystemExit(f"segment {i} exceeds file size")
            segs.append(
                {
                    "orig_type": p_type,
                    "flags": p_flags | (4 if p_type == PT_SCE_RELRO else 0),
                    "offset": p_offset,
                    "vaddr": p_vaddr,
                    "filesz": p_filesz,
                    "memsz": max(p_memsz, p_filesz),
                }
            )

    # Lay out segments in guest-VA order with page-aligned, congruent offsets.
    segs.sort(key=lambda s: s["vaddr"])
    cursor = PAGE
    phnum = len(segs)
    for s in segs:
        cursor = align_up(cursor, PAGE)
        if (cursor & (PAGE - 1)) != (s["vaddr"] & (PAGE - 1)):
            raise SystemExit(f"cannot satisfy alignment congruence for VA {s['vaddr']:#x}")
        s["new_offset"] = cursor
        cursor = align_up(cursor + s["filesz"], PAGE)

    # Locate PT_GNU_EH_FRAME inside the RX segment so objdump/Ghidra get a
    # distinct .eh_frame section instead of treating it as code.
    eh_addr = eh_size = 0
    for i in range(e_phnum):
        o = e_phoff + i * e_phentsize
        p_type, _flags, _off, p_vaddr, _pa, p_filesz, _mem = struct.unpack_from(
            "<IIQQQQQ", src, o
        )
        if p_type == 0x6474E550:  # PT_GNU_EH_FRAME
            eh_addr, eh_size = p_vaddr, p_filesz
            break

    rx = next((s for s in segs if s["flags"] & 1 and s["filesz"] > 0), None)
    if rx is None:
        raise SystemExit("no executable PT_LOAD segment found")
    text_end = rx["vaddr"] + rx["filesz"]
    if eh_addr and eh_size and rx["vaddr"] <= eh_addr < text_end:
        text_end = eh_addr
    text_size = text_end - rx["vaddr"]

    # Build section names and a section table (null, .text, .eh_frame, .relro,
    # .data, .bss, .shstrtab). File-resident sections come first, then NOBITS.
    shstr = b"\x00.text\x00.eh_frame\x00.relro\x00.data\x00.bss\x00.shstrtab\x00"
    name_off = {
        ".text": shstr.index(b".text"),
        ".eh_frame": shstr.index(b".eh_frame"),
        ".relro": shstr.index(b".relro"),
        ".data": shstr.index(b".data"),
        ".bss": shstr.index(b".bss"),
        ".shstrtab": shstr.index(b".shstrtab"),
    }

    shstr_off = align_up(cursor, 8)
    shoff = align_up(shstr_off + len(shstr), 8)
    total = align_up(shoff + 7 * 64, 16)
    out = bytearray(total)
    e_shoff = shoff
    e_shnum = 7
    e_shstrndx = 6

    # ELF64 header, ET_EXEC / x86-64 / SysV.
    e_ident = b"\x7fELF" + bytes([2, 1, 1, 0]) + b"\x00" * 8
    out[0:64] = struct.pack(
        "<16sHHIQQQIHHHHHH",
        e_ident,
        2,          # e_type ET_EXEC
        62,         # e_machine EM_X86_64
        1,          # e_version
        e_entry,
        64,         # e_phoff
        e_shoff,
        0,          # e_flags
        64,         # e_ehsize
        56,         # e_phentsize
        phnum,      # e_phnum
        64,         # e_shentsize
        e_shnum,
        e_shstrndx,
    )
    for i, s in enumerate(segs):
        o = 64 + i * 56
        out[o : o + 56] = struct.pack(
            "<IIQQQQQQ",
            PT_LOAD,
            s["flags"],
            s["new_offset"],
            s["vaddr"],
            s["vaddr"],  # p_paddr
            s["filesz"],
            s["memsz"],
            PAGE,
        )
        out[s["new_offset"] : s["new_offset"] + s["filesz"]] = src[
            s["offset"] : s["offset"] + s["filesz"]
        ]
    out[shstr_off : shstr_off + len(shstr)] = shstr

    sections = [
        # name, type, flags, addr, offset, size, link, info, align, entsize
        (0, 0, 0, 0, 0, 0, 0, 0, 0, 0),
        (name_off[".text"], 1, 6, rx["vaddr"], rx["new_offset"], text_size, 0, 0, 16, 0),
    ]
    if eh_addr and eh_size:
        eh_off = rx["new_offset"] + (eh_addr - rx["vaddr"])
        sections.append(
            (name_off[".eh_frame"], 1, 2, eh_addr, eh_off, eh_size, 0, 0, 8, 0)
        )
    for s in segs:
        if s["flags"] & 1:
            continue
        if s["orig_type"] == PT_SCE_RELRO:
            sections.append(
                (name_off[".relro"], 1, 3, s["vaddr"], s["new_offset"], s["filesz"], 0, 0, 16, 0)
            )
        elif s["filesz"] > 0:
            sections.append(
                (name_off[".data"], 1, 3, s["vaddr"], s["new_offset"], s["filesz"], 0, 0, 16, 0)
            )
            if s["memsz"] > s["filesz"]:
                sections.append(
                    (
                        name_off[".bss"], 8, 3, s["vaddr"] + s["filesz"],
                        s["new_offset"] + s["filesz"], s["memsz"] - s["filesz"],
                        0, 0, 16, 0,
                    )
                )
    sections.append((name_off[".shstrtab"], 3, 0, 0, shstr_off, len(shstr), 0, 0, 1, 0))
    # Pad section list to e_shnum (e.g. if no .eh_frame/.bss) with null entries.
    while len(sections) < e_shnum:
        sections.append((0, 0, 0, 0, 0, 0, 0, 0, 0, 0))
    sections = sections[:e_shnum]
    for i, sec in enumerate(sections):
        struct.pack_into("<IIQQQQIIQQ", out, shoff + i * 64, *sec)

    Path(args.out).write_bytes(out)
    print(f"entry: {e_entry:#x}")
    print(f"PT_LOAD segments: {phnum}")
    for i, s in enumerate(segs):
        print(
            f"  [{i}] flags=0x{s['flags']:x} va=0x{s['vaddr']:x} off=0x{s['new_offset']:x} "
            f"filesz=0x{s['filesz']:x} memsz=0x{s['memsz']:x} (orig_type=0x{s['orig_type']:x})"
        )
    names_by_off = {v: k for k, v in name_off.items()}
    print(
        "sections: "
        + ", ".join(
            f"{names_by_off.get(sec[0], '?')}(va=0x{sec[3]:x},size=0x{sec[5]:x})"
            for sec in sections[1:]
            if sec[1] != 0
        )
    )
    print(f"wrote {len(out)} bytes -> {args.out}")


if __name__ == "__main__":
    main()
