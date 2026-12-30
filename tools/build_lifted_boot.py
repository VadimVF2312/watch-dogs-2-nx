#!/usr/bin/env python3
"""Build a PC host runner that boots the game from lifted code.

  build_lifted_boot.py --work DIR --functions trace.txt [missing.txt ...] [--switch]

--switch builds DIR/wd2_boot.nro for the console instead (switch/switch_boot.c).

The function lists come from `wd2_host_runner --func-trace FILE` and from
wd2_lifted_missing.txt of an earlier lifted run. DIR needs image.bin and meta.txt
from wd2_image_dump; run_lift_test.py leaves both there. Unchanged C files are not
compiled again. DIR receives code derived from the game: never commit or share it.
"""
from __future__ import annotations

import argparse
import concurrent.futures as cf
import hashlib
import multiprocessing
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import wd2_lift  # noqa: E402
from capstone import CS_ARCH_X86, CS_MODE_64, Cs  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__))).replace("\\", "/")
LIFT_FLAGS = ["-O1", "-DWD2_RELOCATED", "-mcmodel=small", "-msse4.1", "-fno-strict-aliasing", "-ffp-contract=off", "-fwrapv", "-fno-math-errno", "-w"]
A57 = ["-march=armv8-a+crc+crypto", "-mtune=cortex-a57", "-mtp=soft", "-fPIE", "-ffunction-sections", "-D__SWITCH__"]
SWITCH_LIFT_FLAGS = ["-O2", *A57, "-DWD2_RELOCATED", "-fno-strict-aliasing", "-ffp-contract=off", "-fwrapv", "-fno-math-errno", "-w"]
PER_UNIT = 150   # functions per C file, grouped by address so that additions touch few files


def lift_unit(chunk):
    img, md = wd2_lift._G["img"], wd2_lift._G["md"]
    text, done, callees, failed = [], [], set(), []
    for va in chunk:
        if va not in img.funcs and not img.gap_function(md, va):
            failed.append((va, "not a function"))
            continue
        try:
            f = wd2_lift.lift_one(img, md, va)
        except wd2_lift.Unsupported as e:
            failed.append((va, str(e)))
            continue
        text.append(f.text.replace("@C", "0"))
        done.append(va)
        callees |= f.callees
    decl = "".join(f"void f_{v:x}(Wd2Cpu* c);\n" for v in sorted(callees | set(done)))
    return '#include "wd2_lift_rt.h"\n' + decl + "\n".join(text), done, callees, failed


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--work", required=True)
    ap.add_argument("--functions", nargs="+", default=[])
    ap.add_argument("--all", action="store_true", help="lift every function of the game (methods are called through tables that no list covers)")
    ap.add_argument("--devkitpro", default="C:/devkitPro")
    ap.add_argument("--switch", action="store_true")
    ap.add_argument("--callees", type=int, default=0, metavar="N",
                    help="also lift functions within N direct calls of the listed ones")
    a = ap.parse_args()
    w = os.path.abspath(a.work).replace("\\", "/")
    if w.lower().startswith(ROOT.lower() + "/") and w[len(ROOT) + 1 :].split("/")[0] not in ("out", "build", "build_host"):
        raise SystemExit("--work must be outside the repository or in an ignored directory")
    out = w + ("/boot_nx" if a.switch else "/boot")
    os.makedirs(out, exist_ok=True)
    t0 = time.time()
    say = lambda s: print(f"[{time.time() - t0:5.1f}s] {s}", flush=True)
    if not a.functions and not a.all:
        raise SystemExit("--functions or --all is needed")
    want = {int(x, 16) for p in a.functions for x in open(p).read().split()}
    if a.all:
        want |= set(wd2_lift.Image(w + "/image.bin", w + "/meta.txt").funcs)
    # Fixed address buckets keep file contents stable when functions are added.
    def split(want):
        order = sorted(want)
        groups = {}
        size = max(1, (order[-1] + 1) * PER_UNIT // len(order))
        size = 1 << size.bit_length()
        for va in order:
            groups.setdefault(va // size, []).append(va)
        keys, chunks = [], []
        for k, g in groups.items():
            for i in range(0, len(g), 2 * PER_UNIT):
                keys.append(f"{k:04x}_{i // (2 * PER_UNIT)}")
                chunks.append(g[i : i + 2 * PER_UNIT])
        return keys, chunks
    workers = max(1, (os.cpu_count() or 4) - 2)
    with multiprocessing.Pool(workers, wd2_lift._init, (w + "/image.bin", w + "/meta.txt")) as pool:
        for level in range(a.callees + 1):
            keys, chunks = split(want)
            units = pool.map(lift_unit, chunks, chunksize=1)
            done = {v for u in units for v in u[1]}
            missing = {v for u in units for v in u[2]} - done
            if level == a.callees or missing <= want:
                break
            say(f"{len(done)} functions, {len(missing - want)} more called directly")
            want |= missing
    for u in units:
        for va, why in u[3]:
            print(f"  not lifted: {va:#x} {why}")
    say(f"lifted {len(done)} of {len(want)} functions, {sum(len(u[0]) for u in units) / 1e6:.0f} MB of C in {len(units)} files; "
        f"{len(missing)} direct callees left to the original code")

    usr = a.devkitpro + "/msys2/usr/bin"
    env = dict(os.environ, PATH=os.pathsep.join([usr.replace("/", "\\"), os.environ["PATH"]]))
    a64 = a.devkitpro + "/devkitA64/bin/aarch64-none-elf-"
    gcc = a64 + "gcc.exe" if a.switch else usr + "/gcc.exe"
    inc = [f"-I{ROOT}/{d}" for d in ("recomp", "loader", "runtime/include")]
    lift_flags = SWITCH_LIFT_FLAGS if a.switch else LIFT_FLAGS
    base = A57 if a.switch else []
    if a.switch:
        inc.append(f"-I{a.devkitpro}/libnx/include")
    header = b"".join(open(f"{ROOT}/recomp/{h}", "rb").read() for h in ("wd2_lift_rt.h", "lifted_host.h"))
    jobs, objects = [], []

    def add(src, flags, extra=b""):
        obj = f"{out}/{os.path.basename(src)}.o"
        objects.append(obj)
        tag = hashlib.sha256(open(src, "rb").read() + header + extra + repr(flags).encode()).hexdigest()
        stamp = obj + ".sha"
        if not (os.path.exists(obj) and os.path.exists(stamp) and open(stamp).read() == tag):
            jobs.append((-os.path.getsize(src), [gcc, *flags, *inc, "-c", src, "-o", obj], stamp, tag))

    for k, u in zip(keys, units):
        p = f"{out}/boot_{k}.c"
        with open(p, "w", newline="\n") as f:
            f.write(u[0])
        add(p, lift_flags)
    with open(out + "/table.c", "w", newline="\n") as f:
        f.write('#include "lifted_host.h"\n')
        f.writelines(f"void f_{v:x}(Wd2Cpu* c) {{ wd2_call_missing(c, IMG({v:#x}ull)); }}\n" for v in sorted(missing))
        f.writelines(f"void f_{v:x}(Wd2Cpu* c);\n" for v in sorted(done))
        f.write("const Wd2LiftedFunction wd2_lifted_functions[] = {\n")
        f.writelines(f"  {{{v:#x}, f_{v:x}}},\n" for v in sorted(done))
        f.write(f"}};\nconst u32 wd2_lifted_count = {len(done)};\n")
    add(out + "/table.c", ["-O1", *base, "-w", "-DWD2_RELOCATED"])
    # Headers of the runner are not tracked individually: hash them all.
    heads = b"".join(open(os.path.join(ROOT, d, n), "rb").read() for d in ("loader", "runtime/include")
                     for n in sorted(os.listdir(os.path.join(ROOT, d))) if n.endswith(".h"))
    sources = [f"loader/{n}" for n in ("loader.c", "import_dispatch.c", "shim_registry.c", "gnm_shims.c",
                                       "host_threads.c", "host_fibers.c", "native_bridge.c")]
    sources += ["runtime/src/" + n for n in sorted(os.listdir(ROOT + "/runtime/src")) if n.endswith(".c")]
    sources += ["recomp/lifted_host.c"]
    heads_extra = b""
    if a.switch:
        sources += ["loader/wd2_os_switch.c", "loader/native_switch.S", "switch/switch_boot.c",
                    "switch/gpu_dk.c", "switch/present_shaders.S", "loader/gnm_state.c"]
        inc.append(f"-I{out}")
        for stage in ("vert", "frag"):
            text = f"{ROOT}/switch/shaders/present.{stage}"
            heads_extra += open(text, "rb").read()
            subprocess.run([a.devkitpro + "/tools/bin/uam.exe", "-s", stage, "-o", f"{out}/present_{stage}.dksh", text], check=True)
        heads_extra += open(f"{ROOT}/switch/gpu_dk.h", "rb").read()
    else:
        sources += ["loader/host_runner_main.c", "loader/wd2_os_windows.c", "loader/native_trampoline.S", "recomp/lifted_native_call.S"]
    heads += open(f"{ROOT}/runtime/src/wd2_vmem_switch.h", "rb").read() + heads_extra
    for s in sources:
        add(f"{ROOT}/{s}", ["-O2", *base, "-g", "-w", "-DWD2_LIFTED_BOOT", "-DWD2_RELOCATED"], heads)

    def compile_(job):
        _, cmd, stamp, tag = job
        p = subprocess.run(cmd, env=env, capture_output=True, text=True, errors="replace")
        if p.returncode:
            raise SystemExit(f"failed: {cmd[-3]}\n{p.stderr[-3000:]}")
        with open(stamp, "w") as f:
            f.write(tag)

    with cf.ThreadPoolExecutor(workers) as ex:
        list(ex.map(compile_, sorted(jobs, key=lambda j: j[0])))
    say(f"compiled {len(jobs)} of {len(objects)} files")
    exe = out + "/wd2_boot.elf" if a.switch else w + "/wd2_lifted_runner.exe"
    with open(out + "/link.rsp", "w") as f:
        f.write("\n".join(objects))
    tail = ([f"-specs={a.devkitpro}/libnx/switch.specs", "-march=armv8-a+crc+crypto", "-mtp=soft", "-fPIE", "-Wl,--gc-sections",
             f"-L{a.devkitpro}/libnx/lib", "-ldeko3d", "-lnx"] if a.switch else ["-Wl,--stack,67108864"])
    p = subprocess.run([gcc, "@" + out + "/link.rsp", *tail, "-lm", "-o", exe], env=env, capture_output=True, text=True)
    if p.returncode:
        raise SystemExit("link failed\n" + p.stderr[-3000:])
    if a.switch:
        nro = w + "/wd2_boot.nro"
        nacp = out + "/wd2_boot.nacp"
        subprocess.run([a.devkitpro + "/tools/bin/nacptool.exe", "--create", "WD2 lifted boot", "WD2 Recomp", "0.1.0", nacp], check=True)
        subprocess.run([a.devkitpro + "/tools/bin/elf2nro.exe", exe, nro, f"--nacp={nacp}"], check=True, capture_output=True)
        exe = nro
    say(f"linked {exe}, {os.path.getsize(exe) / 1e6:.0f} MB")
    return 0


if __name__ == "__main__":
    sys.exit(main())
