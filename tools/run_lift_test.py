#!/usr/bin/env python3
"""Lift a sample of the game's functions and test them on x86-64 and AArch64.

  run_lift_test.py --elf eboot.elf --work DIR [--unicorn PYLIBS] [--count N] [--seeds N]

Needs the devkitPro MSYS2 tools and capstone; the AArch64 half also needs unicorn.
DIR receives code and data derived from the game: keep it out of the repository.
"""
from __future__ import annotations

import argparse
import collections
import concurrent.futures as cf
import os
import pickle
import random
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import wd2_lift  # noqa: E402
from capstone import CS_ARCH_X86, CS_MODE_64, Cs  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
UNITS = 28
LIFT_FLAGS = ["-fno-strict-aliasing", "-ffp-contract=off", "-fwrapv", "-fno-math-errno", "-w", "-DWD2_LIFT_CHECKED"]
A57 = ["-march=armv8-a+crc+crypto", "-mtune=cortex-a57", "-ffunction-sections"]


def run(cmd, env):
    p = subprocess.run(cmd, env=env, capture_output=True, text=True, errors="replace")
    if p.returncode:
        raise SystemExit(f"failed ({p.returncode}): {' '.join(map(str, cmd))[:300]}\n{(p.stdout + p.stderr)[-4000:]}")
    return p.stdout


def choose(img, md, recs, count, rng):
    """Functions whose direct callees are all liftable and exact, spread over all mnemonics."""
    info = {r[0]: r for r in recs}
    ok = {}

    def closed(va):
        seen, todo, size = set(), [va], 0
        while todo:
            v = todo.pop()
            if v in seen:
                continue
            r = info[v]
            if r[2] or r[6] or wd2_lift.INEXACT & set(r[8]):
                return None
            seen.add(v)
            size += r[1]
            if len(seen) > 12 or size > 1500:
                return None
            todo += r[3]
        return seen

    order = [r[0] for r in recs if r[2] is None and 4 <= r[1] <= 600]
    rng.shuffle(order)
    picked, per = {}, collections.Counter()
    # Rare instructions first, then a random fill.
    by_mnemonic = collections.defaultdict(list)
    for va in order:
        for m in info[va][8]:
            if len(by_mnemonic[m]) < 400:
                by_mnemonic[m].append(va)
    for m in sorted(by_mnemonic, key=lambda k: len(by_mnemonic[k])):
        for va in sorted(by_mnemonic[m], key=lambda v: (info[v][4], info[v][5], info[v][1])):
            if per[m] >= 12 or len(picked) >= count * 3 // 4:
                break
            if va not in picked and closed(va):
                picked[va] = 1
                per.update(info[va][8])
    for va in order:
        if len(picked) >= count:
            break
        if va not in picked and not info[va][4] and closed(va):
            picked[va] = 1
    return sorted(picked)


INSN_BASE = 0x7000000
FLAG_SET = {wd2_lift.C: 0x92, wd2_lift.Z: 0x94, wd2_lift.S: 0x98, wd2_lift.O: 0x90, wd2_lift.P: 0x9A}


def defined_flags(mn, ops):
    """Flags the CPU manual defines after this instruction."""
    C, Z, S, O, P = wd2_lift.C, wd2_lift.Z, wd2_lift.S, wd2_lift.O, wd2_lift.P
    m = mn.replace("lock ", "")
    if m in ("imul", "mul"):
        return C | O
    if m in ("div", "idiv"):
        return 0
    if m in ("andn", "blsi"):
        return C | Z | S | O
    if m == "bextr":
        return C | Z | O
    if m in ("lzcnt", "tzcnt"):
        return C | Z
    if m == "bsf":
        return Z
    if m in ("shl", "sal", "shr", "sar"):
        one = len(ops) == 1 or isinstance(ops[1], wd2_lift.Imm) and ops[1].v == 1
        big = ops[0].w < 4 and not one                 # CF is undefined once the count exceeds the width
        return (0 if big else C) | Z | S | P | (O if one else 0)
    if m in ("rol", "ror"):
        return C
    use, kill = wd2_lift.flag_effect(mn, ops)
    return kill


def instructions(img, found):
    """Wrap single instructions into tiny functions: set flags, run, store flags, ret."""
    blob, entries, funcs, md = bytearray(), [], {}, Cs(CS_ARCH_X86, CS_MODE_64)
    skip = wd2_lift.INEXACT | {"call", "ret", "push", "pop", "ud2", "int", "vldmxcsr", "vstmxcsr", "cld", "mfence", "sfence"}
    pad = bytes(INSN_BASE - len(img.b))
    todo = []
    for (mn, _), got in sorted(found.items(), key=lambda kv: str(kv[0])):
        if mn in skip:
            continue
        for code, text in got.items():
            ops = wd2_lift.parse_ops(text)
            mem = next((o for o in ops if isinstance(o, wd2_lift.Mem)), None)
            loc = (-1, -1, 1, 0)
            if mem and mn != "lea":
                if mem.seg == "fs" or not mem.base or mem.base == mem.index:
                    continue
                idx = wd2_lift.GPR[mem.index][0] if mem.index else -1
                loc = (wd2_lift.GPR[mem.base][0], idx, mem.scale, mem.disp)
            use, _ = wd2_lift.flag_effect(mn, ops)
            # cmp r14d, r13d for condition codes; test rsp, rsp + bt r15, 0 otherwise.
            pre = b"\x45\x39\xee" if mn.startswith(("set", "cmov")) else b"\x48\x85\xe4\x49\x0f\xba\xe7\x00"
            body = pre + code
            for i, (bit, op) in enumerate(FLAG_SET.items()):
                if defined_flags(mn, ops) & bit:
                    body += bytes([0x0F, op, 0x44, 0x24, 0xF8 + i])
            todo.append((INSN_BASE + len(blob), len(body) + 1, loc, f"{mn} {text}"))
            blob += body + b"\xc3"
            blob += b"\xcc" * (-len(blob) % 16)
    img.b = img.b + pad + bytes(blob)
    for va, size, loc, text in todo:
        img.funcs[va] = size
        try:
            funcs[va] = wd2_lift.lift_one(img, md, va)
            entries.append((va, loc, text))
        except wd2_lift.Unsupported as e:
            print(f"cannot lift sample '{text}': {e}")
    return bytes(blob), entries, funcs


def arm_worker(a):
    path, image, first, count, seeds, pylibs = a
    if pylibs:
        sys.path.insert(0, pylibs)
    from unicorn import UC_ARCH_ARM64, UC_MODE_ARM, Uc, UcError
    from unicorn.arm64_const import (UC_ARM64_REG_CPACR_EL1, UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_W0,
                                     UC_ARM64_REG_W1, UC_ARM64_REG_W2, UC_ARM64_REG_X3, UC_ARM64_REG_X4,
                                     UC_CPU_ARM64_A57)
    uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    uc.ctl_set_cpu_model(UC_CPU_ARM64_A57)
    elf = open(path, "rb").read()
    phoff, = struct.unpack_from("<Q", elf, 32)
    shoff, = struct.unpack_from("<Q", elf, 40)
    phn, shn = struct.unpack_from("<H", elf, 56)[0], struct.unpack_from("<H", elf, 60)[0]
    segs = [struct.unpack_from("<IIQQQQQQ", elf, phoff + 56 * i) for i in range(phn)]
    segs = [s for s in segs if s[0] == 1 and s[6]]
    lo = min(s[3] for s in segs) & ~0xFFFF
    hi = (max(s[3] + s[6] for s in segs) + 0xFFFF) & ~0xFFFF
    uc.mem_map(lo, hi - lo)
    for s in segs:
        uc.mem_write(s[3], elf[s[2] : s[2] + s[5]])
    entry = None
    for i in range(shn):
        _, typ, _, _, off, size, link, _, _, ent = struct.unpack_from("<IIQQQQIIQQ", elf, shoff + 64 * i)
        if typ == 2:
            stroff = struct.unpack_from("<Q", elf, shoff + 64 * link + 24)[0]
            for k in range(0, size, ent):
                nm, _, _, _, val, _ = struct.unpack_from("<IBBHQQ", elf, off + k)
                if elf[stroff + nm : stroff + nm + 12] == b"wd2_arm_run\0":
                    entry = val
    data = open(image, "rb").read()
    # Deliberately not at the guest addresses, as on the Switch.
    img_at, arena_at, stubs_at = 0x240000000, 0x340000000, 0x60000000
    uc.mem_map(img_at, (len(data) + 0xFFFF) & ~0xFFFF)
    uc.mem_write(img_at, data)
    uc.mem_map(arena_at, 0x50000)
    uc.mem_map(stubs_at, 0x10000)
    uc.mem_map(0x50000000, 0x1000000)
    out, stack, stop = 0x50000000, 0x50F00000, 0x50FF0000
    memory = out + 0xE00000
    uc.mem_write(memory, struct.pack("<4Q", img_at, len(data), arena_at, stubs_at))
    uc.reg_write(UC_ARM64_REG_CPACR_EL1, 3 << 20)
    for r, v in ((UC_ARM64_REG_SP, stack), (UC_ARM64_REG_LR, stop), (UC_ARM64_REG_W0, first), (UC_ARM64_REG_W1, count),
                 (UC_ARM64_REG_W2, seeds), (UC_ARM64_REG_X3, out), (UC_ARM64_REG_X4, memory)):
        uc.reg_write(r, v)
    try:
        uc.emu_start(entry, stop)
    except UcError as e:  # not picklable for a parent without unicorn on its path
        raise RuntimeError(f"AArch64 emulation failed at pc={uc.reg_read(UC_ARM64_REG_PC):#x}: {e}") from None
    return first, bytes(uc.mem_read(out, count * seeds * 32))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--elf", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--unicorn", help="directory holding the unicorn package, if it is not installed")
    ap.add_argument("--count", type=int, default=2500)
    ap.add_argument("--seeds", type=int, default=16)
    ap.add_argument("--seed", type=int, default=1, help="sample selection")
    ap.add_argument("--devkitpro", default="C:/devkitPro")
    a = ap.parse_args()
    if os.path.normcase(os.path.abspath(a.work)).startswith(os.path.normcase(ROOT + os.sep)) and \
            os.path.relpath(a.work, ROOT).replace("\\", "/").split("/")[0] not in ("out", "build", "build_host"):
        raise SystemExit("--work must be outside the repository or in an ignored directory")
    w = os.path.abspath(a.work)
    os.makedirs(w, exist_ok=True)
    t0 = time.time()
    say = lambda s: print(f"[{time.time() - t0:5.1f}s] {s}", flush=True)
    usr = a.devkitpro + "/msys2/usr/bin"
    env = dict(os.environ, PATH=os.pathsep.join([usr.replace("/", "\\"), os.environ["PATH"]]))
    gcc, agcc = usr + "/gcc.exe", a.devkitpro + "/devkitA64/bin/aarch64-none-elf-gcc.exe"
    fwd = lambda p: os.path.abspath(p).replace("\\", "/")
    inc = ["-I" + fwd(ROOT + "/recomp"), "-I" + fwd(ROOT + "/loader"), "-I" + fwd(ROOT + "/runtime/include"), "-I" + fwd(w)]
    src = lambda p: fwd(os.path.join(ROOT, p))

    loader = [src("loader/loader.c"), src("runtime/src/wd2_libc_data.c"),
              src("runtime/src/wd2_nid_names_generated.c")]
    dump = fwd(w + "/image_dump.exe")
    image, meta = fwd(w + "/image.bin"), fwd(w + "/meta.txt")
    if not os.path.exists(meta):
        run([gcc, "-O2", *inc, src("loader/dump_image_main.c"), *loader, "-o", dump], env)
        run([dump, fwd(a.elf), image, meta], env)
    # The survey only depends on the image and on the lifter's text.
    key = open(wd2_lift.__file__, "rb").read()
    cache = w + "/survey.pkl"
    recs = None
    if os.path.exists(cache):
        with open(cache, "rb") as f:
            k, recs = pickle.load(f)
        recs = recs if k == key else None
    if recs is None:
        recs = wd2_lift.survey(image, meta)
        with open(cache, "wb") as f:
            pickle.dump((key, recs), f)
    recs, found = recs
    lifted = sum(r[2] is None for r in recs)
    say(f"survey: {lifted}/{len(recs)} functions lift")

    img, md = wd2_lift.Image(image, meta), Cs(CS_ARCH_X86, CS_MODE_64)
    roots = choose(img, md, recs, a.count, random.Random(a.seed))
    funcs = wd2_lift.closure(img, md, roots, {})
    blob, singles, single_funcs = instructions(img, found)
    with open(w + "/instructions.bin", "wb") as f:
        f.write(blob)
    names = {va: text for va, _, text in singles}
    funcs.update(single_funcs)
    half = {va: any("vcvtps2ph" in f.mnems for f in wd2_lift.closure(img, md, [va], funcs).values())
            for va in [*roots, *single_funcs]}
    cov = wd2_lift.write_units(funcs, w, UNITS)
    with open(w + "/lifted_table.c", "w", newline="\n") as f:
        f.write('#include "lift_test.h"\n#include "lifted_decl.h"\nconst LiftEntry lift_entries[] = {\n')
        f.writelines(f"  {{{va:#x}ull, f_{va:x}, -2, -1, 1, 0, {int(half[va])}}},\n" for va in roots)
        f.writelines(f"  {{{va:#x}ull, f_{va:x}, {l[0]}, {l[1]}, {l[2]}, {l[3]}, {int(half[va])}}},\n" for va, l, _ in singles)
        f.write(f"}};\nconst u32 lift_entry_count = {len(roots) + len(singles)}, lift_cov_count = {cov};\n")
    say(f"sample: {len(singles)} instruction encodings ({len(found)} forms), {len(roots)} root functions, {len(funcs)} lifted, {sum(len(f.ins) for f in funcs.values())} instructions")

    units = [f"{fwd(w)}/lifted_{i:03d}.c" for i in range(UNITS)] + [fwd(w + "/lifted_table.c"), src("recomp/lift_test_common.c")]
    jobs = []
    host_o, arm_o = [], []
    for u in units + [src("recomp/lift_test_host.c"), src("recomp/lift_native.S")] + loader:
        o = f"{fwd(w)}/{os.path.basename(u)}.host.o"
        host_o.append(o)
        jobs.append([gcc, "-O1", "-msse4.1", *LIFT_FLAGS, *inc, "-c", u, "-o", o])
    for u in units + [src("recomp/lift_test_arm.c")]:
        o = f"{fwd(w)}/{os.path.basename(u)}.arm.o"
        arm_o.append(o)
        jobs.append([agcc, "-O2", *A57, *LIFT_FLAGS, *inc, "-c", u, "-o", o])
    workers = max(1, (os.cpu_count() or 4) - 2)
    with cf.ThreadPoolExecutor(workers) as ex:
        list(ex.map(lambda c: run(c, env), jobs))
    host, arm = fwd(w + "/lift_test_host.exe"), fwd(w + "/lift_test_arm.elf")
    run([gcc, *host_o, "-lm", "-o", host], env)
    run([agcc, *arm_o, "-nostartfiles", "-static", "-Wl,-Ttext=0x10000000,-e,wd2_arm_run,--gc-sections", "-lm", "-o", arm], env)
    with open(w + "/lift_seeds.h", "w", newline="\n") as f:
        f.write(f"#define LIFT_SEEDS {a.seeds}\n")
    say("built for x86-64 and AArch64")

    res, covf, biased = (fwd(f"{w}/{n}") for n in ("results.bin", "coverage.bin", "image_biased.bin"))
    p = subprocess.run([host, fwd(a.elf), str(a.seeds), res, covf, biased, fwd(w + "/instructions.bin")], env=env, capture_output=True, text=True, errors="replace")
    sys.stderr.write(p.stderr[-12000:])
    print(p.stdout, end="")
    say(f"x86-64 run: exit {p.returncode}")
    if p.returncode not in (0, 1):
        return 1
    hit = open(covf, "rb").read()
    seen, all_m, blocks = set(), set(), 0
    for line in open(w + "/coverage.txt"):
        i, _, ms = line.split()
        all_m.update(ms.split(","))
        if hit[int(i)]:
            blocks += 1
            seen.update(ms.split(","))
    print(f"coverage: {blocks}/{cov} basic blocks, {len(seen)}/{len(all_m)} mnemonics verified")
    every = {m.replace(" ", "_") for r in recs for m in r[8]}
    print("not verified:", " ".join(sorted(every - seen)))

    roots = roots + [va for va, _, _ in singles]
    for line in p.stderr.splitlines():
        if line.startswith("MISMATCH 0x7"):
            va = int(line.split()[1], 16)
            print("  instruction", hex(va), names.get(va))
    n = len(roots)
    step = max(1, n // (workers * 2) + 1)
    todo = [(arm, biased, i, min(step, n - i), a.seeds, a.unicorn) for i in range(0, n, step)]
    want = open(res, "rb").read()
    same = nan = bad = 0
    with cf.ProcessPoolExecutor(min(8, workers)) as ex:
        for first, got in ex.map(arm_worker, todo):
            for k in range(0, len(got), 32):
                case = first * a.seeds + k // 32
                hs, _, h1, h2, h3 = struct.unpack_from("<IIQQQ", want, case * 32)
                s, _, g1, g2, g3 = struct.unpack_from("<IIQQQ", got, k)
                if s != hs or g2 != h2 and not (half[roots[case // a.seeds]] and g3 == h3):
                    bad += 1
                    if bad <= 40:
                        print(f"AArch64 MISMATCH {roots[case // a.seeds]:#x} seed {case % a.seeds} status {s} vs {hs} {names.get(roots[case // a.seeds], '')}")
                elif s == 0:
                    same += 1
                    nan += g1 != h1
    say(f"AArch64 (Cortex-A57 emulation): {same} cases agree ({nan} differ only in NaN bits), {bad} mismatches")
    return 1 if bad or p.returncode else 0


if __name__ == "__main__":
    sys.exit(main())
