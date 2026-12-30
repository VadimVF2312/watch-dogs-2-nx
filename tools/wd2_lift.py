#!/usr/bin/env python3
"""x86-64 -> C lifter for the relocated guest image (see recomp/wd2_lift_rt.h).

Input is image.bin + meta.txt from wd2_image_dump. Function bounds come from
.eh_frame_hdr, which covers the whole executable. One guest function becomes one
C function working on Wd2Cpu; guest registers are C locals, written back to
Wd2Cpu around calls. The emitted C is derived from the game: never commit it.

  wd2_lift.py survey IMAGE META            coverage over the whole executable
  wd2_lift.py emit IMAGE META OUT VA...    lift functions and all their callees
"""
from __future__ import annotations

import argparse
import bisect
import collections
import functools
import multiprocessing
import os
import re
import struct
import sys

from capstone import CS_ARCH_X86, CS_MODE_64, Cs

EH_HDR_TYPE = 0x6474E550
C, Z, S, O, P = 1, 2, 4, 8, 16
ALL = 31
FLAG_NAMES = {C: "cf", Z: "zf", S: "sf", O: "of", P: "pf"}


class Unsupported(Exception):
    pass


# --------------------------------------------------------------------------- image
class Image:
    def __init__(self, image: str, meta: str):
        with open(image, "rb") as f:
            self.b = f.read()
        self.slots: dict[int, int] = {}
        self.names: dict[int, str] = {}
        eh = None
        with open(meta, encoding="utf-8") as f:
            for line in f:
                t = line.split()
                if t[0] == "slot":
                    self.slots[int(t[1], 16)] = int(t[2])
                elif t[0] == "symbol":
                    self.names[int(t[1])] = t[4]
                elif t[0] == "segment" and int(t[5], 16) == EH_HDR_TYPE:
                    eh = int(t[1], 16)
        if eh is None:
            raise SystemExit("no PT_GNU_EH_FRAME in meta")
        self.funcs = dict(self._eh_functions(eh))
        self.starts = sorted(self.funcs)

    def _eh_functions(self, h: int):
        b = self.b
        if b[h : h + 4] != b"\x01\x1b\x03\x3b":
            raise SystemExit("unexpected .eh_frame_hdr encoding")
        for i in range(struct.unpack_from("<I", b, h + 8)[0]):
            va, fde = struct.unpack_from("<ii", b, h + 12 + 8 * i)
            yield h + va, struct.unpack_from("<I", b, h + fde + 12)[0]

    def gap_function(self, md: Cs, va: int) -> bool:
        """Register code without an .eh_frame entry (.init and hand-written leaves): straight up to ret."""
        i = bisect.bisect_right(self.starts, va)
        if va in self.funcs or i and va < self.starts[i - 1] + self.funcs[self.starts[i - 1]]:
            return va in self.funcs
        limit = self.starts[i] if i < len(self.starts) else va + 1024
        end, furthest = va, va
        for a, n, m, o in md.disasm_lite(self.b[va : limit], va):
            end = a + n
            if m[0] == "j":
                if not o.startswith("0x"):
                    return False
                if va <= int(o, 16) < limit:
                    furthest = max(furthest, int(o, 16))
            if m in ("ret", "jmp") and end > furthest:
                self.funcs[va] = end - va
                return True
        return False

    def import_at(self, va: int):
        """Symbol index if va is a PLT entry (jmp [rip + slot])."""
        if self.b[va : va + 2] == b"\xff\x25":
            return self.slots.get(va + 6 + struct.unpack_from("<i", self.b, va + 2)[0])
        return None


# ------------------------------------------------------------------------ operands
GPR = {}
for _i, _n in enumerate("ax cx dx bx sp bp si di".split()):
    GPR["r" + _n] = (_i, 8, 0)
    GPR["e" + _n] = (_i, 4, 0)
    GPR[_n] = (_i, 2, 0)
    GPR[_n[0] + "l" if _i < 4 else _n + "l"] = (_i, 1, 0)
    if _i < 4:
        GPR[_n[0] + "h"] = (_i, 1, 8)
for _i in range(8, 16):
    for _s, _w in (("", 8), ("d", 4), ("w", 2), ("b", 1)):
        GPR[f"r{_i}{_s}"] = (_i, _w, 0)
LOC = ["rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi"] + [f"r{i}" for i in range(8, 16)]
SIZES = {"byte": 1, "word": 2, "dword": 4, "qword": 8, "xmmword": 16, "ymmword": 32}
UT = {1: "u8", 2: "u16", 4: "u32", 8: "u64"}
IT = {1: "i8", 2: "i16", 4: "i32", 8: "i64"}

Reg = collections.namedtuple("Reg", "i w sh")
Vec = collections.namedtuple("Vec", "i w")
Imm = collections.namedtuple("Imm", "v")
Mem = collections.namedtuple("Mem", "w seg base index scale disp")
MEM_RE = re.compile(r"^(?:(\w+) ptr )?(?:(\w\w):)?\[(.*)\]$")


@functools.lru_cache(maxsize=1 << 18)
def parse_ops(s: str):
    return tuple(parse_op(x) for x in s.split(", ")) if s else ()


def parse_op(s: str):
    if s in GPR:
        return Reg(*GPR[s])
    if s[:3] in ("xmm", "ymm") and s[3:].isdigit():
        return Vec(int(s[3:]), 16 if s[0] == "x" else 32)
    m = MEM_RE.match(s)
    if m:
        size, seg, body = m.groups()
        if size is not None and size not in SIZES:
            raise Unsupported("operand " + size)
        base = index = None
        scale, disp, sign = 1, 0, 1
        for t in body.split():
            if t in "+-":
                sign = 1 if t == "+" else -1
            elif "*" in t:
                index, k = t.split("*")
                scale = int(k)
            elif t[0].isdigit():
                disp += sign * int(t, 0)
            elif base is None:
                base = t
            else:
                index = t
        for r in (base, index):
            if r is not None and r != "rip" and (r not in GPR or GPR[r][1] != 8):
                raise Unsupported("address register " + r)
        if seg not in (None, "fs", "ds", "ss", "es", "cs"):
            raise Unsupported("segment " + seg)
        return Mem(SIZES.get(size), seg, base, index, scale, disp)
    try:
        return Imm(int(s, 0))
    except ValueError:
        raise Unsupported("operand " + s) from None


# -------------------------------------------------------------- instruction classes
CC = {
    "o": ("of", O), "no": ("!of", O), "b": ("cf", C), "ae": ("!cf", C),
    "e": ("zf", Z), "ne": ("!zf", Z), "be": ("(cf | zf)", C | Z), "a": ("!(cf | zf)", C | Z),
    "s": ("sf", S), "ns": ("!sf", S), "p": ("pf", P), "np": ("!pf", P),
    "l": ("(sf != of)", S | O), "ge": ("(sf == of)", S | O),
    "le": ("(zf | (sf != of))", Z | S | O), "g": ("!(zf | (sf != of))", Z | S | O),
}
VBIN = set(
    """addps subps mulps divps addpd subpd mulpd divpd minps maxps minpd maxpd addsubps haddps haddpd
    unpcklps unpckhps unpcklpd unpckhpd punpcklbw punpckhbw punpcklwd punpckhwd paddb paddw paddd paddq
    psubb psubw psubd psubq pmulld pmullw pmulhw pmuludq pcmpeqb pcmpeqw pcmpeqd pcmpeqq pcmpgtb pcmpgtw
    pcmpgtd pcmpgtq pmaxsw pminsw pmaxuw pminuw pmaxsd pminsd pmaxud pminud pmaxub pminub pavgb pavgw
    paddusw packuswb packsswb packssdw pmaddubsw phaddd phaddw pshufb movhlps movlhps""".split()
)
VALIAS = {"andps": "and", "andpd": "and", "pand": "and", "orps": "or", "orpd": "or", "por": "or",
          "xorps": "xor", "xorpd": "xor", "pxor": "xor", "andnps": "andn", "andnpd": "andn", "pandn": "andn",
          "punpckldq": "unpcklps", "punpckhdq": "unpckhps", "punpcklqdq": "unpcklpd", "punpckhqdq": "unpckhpd"}
VSCALAR = {"ss": 4, "sd": 8}
VBINS = {f"{o}{t}" for o in "add sub mul div min max sqrt".split() for t in VSCALAR} | {
    "rsqrtss", "rcpss", "cvtss2sd", "cvtsd2ss"}
VUN = {"sqrtps", "rsqrtps", "rcpps", "cvtdq2ps", "cvttps2dq", "cvtps2dq", "movshdup", "movsldup",
       "movddup", "pabsd", "broadcastss"}
VUN128 = {"cvtps2pd", "cvtpd2ps", "cvttpd2dq", "cvtdq2pd", "cvtph2ps"} | {
    f"pmov{e}x{t}" for e in "zs" for t in ("bw", "bd", "wd", "dq")} | {"pmovzxbq", "pmovzxwq"}
VUNI = {"pshufd": 0, "pshuflw": 0, "pshufhw": 0, "roundps": 0, "roundpd": 0, "permilps": 0, "permilpd": 2}
VBINI = {"shufps": 0, "shufpd": 2, "blendps": 4, "blendpd": 2, "pblendw": 0, "insertps": 0,
         "palignr": 0, "roundss": 0, "roundsd": 0, "dpps": 0}  # value: imm shift for the high lane
VSHIFT = {"psllw", "pslld", "psllq", "psrlw", "psrld", "psrlq", "psraw", "psrad"}
VMOVE = {"movaps", "movups", "movapd", "movupd", "movdqa", "movdqu", "lddqu"}
VCMP = {f"cmp{p}{t}": (t, i) for i, p in enumerate("eq lt le unord neq nlt nle ord".split())
        for t in ("ps", "pd", "ss", "sd")}
LEGACY_SSE = {"addsd", "addss", "mulsd", "mulss", "subsd", "subss", "divsd", "divss"}
# The only instructions in the program that hold absolute heap addresses: five heaps mapped at
# fixed addresses, two map hints, and the test "is this pointer in 0x50.. - 0x51..". Everything
# else derives its addresses from these, so changing them relocates all guest memory.
HEAP_ADDRESSES = {
    0x97FA9: 0xB000000000, 0x98062: 0xE000000000, 0x9811B: 0xD000000000, 0x981D8: 0xC000000000,
    0x9828B: 0xC100000000, 0x9B48B: 0x4000000000, 0x9B758: 0x5000000000, 0x9B85B: 0x5100000001,
}
HEAP_TEST = 0x9B850   # mov rax, rdi; shr rax, 36; cmp rax, 4; ...

NOPS = {"nop", "prefetcht0", "prefetcht1", "prefetcht2", "prefetchnta", "pause"}
# Results that legitimately differ from a PC CPU: never compared bit for bit.
INEXACT = {"vstmxcsr", "vldmxcsr", "vrsqrtss", "vrsqrtps", "vrcpss", "vrcpps", "rdtsc", "rdtscp", "cpuid", "pushfq", "popfq"}


def flag_effect(mn: str, ops) -> tuple[int, int]:
    """(flags read, flags certainly overwritten)."""
    m = mn[5:] if mn.startswith("lock ") else mn
    if m[0] == "j" and m[1:] in CC:
        return CC[m[1:]][1], 0
    if m.startswith("set") and m[3:] in CC:
        return CC[m[3:]][1], 0
    if m.startswith("cmov"):
        return CC[m[4:]][1], 0
    if m in ("adc", "sbb"):
        return C, ALL
    if m in ("add", "sub", "cmp", "and", "or", "xor", "test", "neg", "imul", "mul", "xadd", "cmpxchg", "andn",
             "blsi", "bextr", "popcnt", "lzcnt", "tzcnt", "vucomiss", "vucomisd", "vcomiss", "vcomisd", "vptest",
             "popfq", "div", "idiv"):
        return 0, ALL
    if m in ("inc", "dec"):
        return 0, ALL & ~C
    if m in ("shl", "sal", "shr", "sar"):
        return 0, ALL if len(ops) == 1 or isinstance(ops[1], Imm) and ops[1].v & 63 else 0
    if m == "bt":
        return 0, C
    if m == "cmpxchg16b":
        return 0, Z
    if m == "pushfq":
        return ALL, 0
    if m in ("call", "ret"):
        return 0, ALL
    return 0, 0


# --------------------------------------------------------------------------- lifter
class Function:
    def __init__(self, img: Image, md: Cs, va: int):
        self.img, self.va, self.size = img, va, img.funcs[va]
        self.end = va + self.size
        self.md = md
        self.ins = []
        code_end = self.end
        for i in md.disasm_lite(img.b[va : self.end], va):
            if i[0] >= code_end:
                break
            self.ins.append(i)
            if i[2] == "lea" and "[rip " in i[3]:
                # A jump table stored behind the function's own code.
                t = i[0] + i[1] + parse_ops(i[3])[1].disp
                if i[0] < t < code_end - 3 and va <= t + struct.unpack_from("<i", img.b, t)[0] < t:
                    code_end = t
        self.end = code_end
        if not self.ins or self.ins[-1][0] + self.ins[-1][1] != self.end:
            raise Unsupported("undecodable bytes")
        self.callees: set[int] = set()
        self.mnems = {i[2] for i in self.ins}
        self.imports = self.indirect = self.fs = False
        self.ug, self.wg, self.uv, self.wv = {4}, {4}, set(), set()
        self.live = 0
        self.jmpbufs = 0
        self.cov: list[tuple[str, ...]] = []

    # -- operands
    def g(self, i):
        self.ug.add(i)
        return LOC[i]

    def addr(self, m: Mem) -> str:
        if m.base == "rip":
            if m.index:
                raise Unsupported("rip index")
            a = f"IMG({self.next + m.disp:#x}ull)"
        else:
            t = []
            if m.base:
                t.append(self.g(GPR[m.base][0]))
            if m.index:
                t.append(self.g(GPR[m.index][0]) + (f" * {m.scale}" if m.scale > 1 else ""))
            if m.disp or not t:
                t.append(f"{m.disp & (2**64 - 1):#x}ull")
            a = " + ".join(t)
        if m.seg == "fs":
            self.fs = True
            a = "c->fs_base + " + a
        return a

    @staticmethod
    def st(m: Mem) -> str:
        return "S" if m.base == "rsp" else ""

    def rd(self, o, w=None) -> str:
        if isinstance(o, Reg):
            r = self.g(o.i)
            if o.sh:
                return f"(u8)({r} >> 8)"
            return r if o.w == 8 else f"({UT[o.w]}){r}"
        if isinstance(o, Imm):
            return f"{o.v & ((1 << 8 * w) - 1):#x}ull" if w == 8 else f"({UT[w]}){o.v & ((1 << 8 * w) - 1):#x}u"
        if isinstance(o, Mem):
            return f"LD{self.st(o)}{o.w or w}({self.addr(o)})"
        raise Unsupported("operand kind")

    def wr(self, o, e: str, w=None) -> str:
        if isinstance(o, Reg):
            r = self.g(o.i)
            self.wg.add(o.i)
            if o.w == 8:
                return f"{r} = {e};"
            if o.w == 4:
                return f"{r} = (u32)({e});"
            if o.sh:
                return f"{r} = ({r} & ~0xff00ull) | (u64)(u8)({e}) << 8;"
            mask = "0xffull" if o.w == 1 else "0xffffull"
            return f"{r} = ({r} & ~{mask}) | ({UT[o.w]})({e});"
        if isinstance(o, Mem):
            return f"ST{self.st(o)}{o.w or w}({self.addr(o)}, {e});"
        raise Unsupported("destination kind")

    def x(self, i, hi=False):
        self.uv.add(i)
        return ("y" if hi else "x") + str(i)

    def rv(self, o, w=16, hi=False) -> str:
        """Vector source; w = bytes read when the operand is memory."""
        if isinstance(o, Vec):
            return self.x(o.i, hi)
        if isinstance(o, Mem):
            a = self.addr(o) + (" + 16" if hi else "")
            if w == 16:
                return f"LD{self.st(o)}16({a})"
            return f"vq(LD{self.st(o)}{w}({a}))"
        raise Unsupported("vector source")

    def wv_(self, o: Vec, lo: str, hi: str | None = None, legacy=False) -> str:
        if not isinstance(o, Vec):
            raise Unsupported("vector destination")
        self.wv.add(o.i)
        s = f"{self.x(o.i)} = {lo};"
        return s if legacy else f"{s} {self.x(o.i, True)} = {hi or 'VZ'};"

    # -- flags
    def flags(self, **kw) -> str:
        return "".join(f" {n} = {kw[n]};" for b, n in FLAG_NAMES.items() if self.live & b and n in kw)

    def flags_res(self, w, r="r", **kw) -> str:
        return self.flags(zf=f"{r} == 0", sf=f"{r} >> {8*w-1}", pf=f"parity8({r})", **kw)

    def width(self, ops):
        for o in ops:
            if not isinstance(o, Imm) and o.w:
                return o.w
        raise Unsupported("operand width")

    # -- control flow helpers
    def call(self, t: int) -> str:
        sym = self.img.import_at(t) if t not in self.img.funcs else None
        if sym is None:
            self.img.gap_function(self.md, t)
        if sym is None and t in self.img.funcs:
            self.callees.add(t)
            return f"f_{t:x}(c);"
        if sym is not None:
            self.imports = True
            return f"wd2_call_import(c, {sym});"
        raise Unsupported("call into unknown code")

    def tail(self, t: int) -> str:
        return "@F " + self.call(t) + " return;"

    def goto(self, t: int, cur: int) -> str:
        if self.va <= t < self.end:
            if t not in self.addrs:
                raise Unsupported("jump into an instruction")
            return ("LOOP(); " if t <= cur else "") + f"goto L{t:x};"
        return self.tail(t)

    def tables(self) -> set[int]:
        """Targets of PIC jump tables: int32 offsets relative to the table."""
        bases = set()
        for a, n, mn, o in self.ins:
            if mn == "lea" and "[rip " in o:
                bases.add(a + n + parse_ops(o)[1].disp)
        out = set()
        rodata_end = len(self.img.b) - 4
        for t in bases:
            p = t
            while 0 <= p <= rodata_end and p - t < 0x4000:
                v = t + struct.unpack_from("<i", self.img.b, p)[0]
                if v not in self.addrs:
                    break
                out.add(v)
                p += 4
        return out

    # -- main
    def lift(self) -> str:
        self.addrs = {i[0] for i in self.ins}
        parsed, targets = [], set()
        jump_reg = False
        for a, n, mn, o in self.ins:
            m = mn[4:] if mn.startswith("bnd ") else mn
            ops = () if m in NOPS else parse_ops(o)
            parsed.append((a, n, m, ops))
            if m[0] == "j":
                if isinstance(ops[0], Imm):
                    if self.va <= ops[0].v < self.end:
                        targets.add(ops[0].v)
                else:
                    jump_reg = True
        self.table = self.tables() if jump_reg and any(i[2] == "movsxd" for i in self.ins) else set()
        targets |= self.table

        # basic blocks and flag liveness
        blocks, cur = [], []
        for t in parsed:
            if t[0] in targets and cur:
                blocks.append(cur)
                cur = []
            cur.append(t)
            if t[2][0] == "j" or t[2] in ("ret", "ud2", "int"):
                blocks.append(cur)
                cur = []
        if cur:
            blocks.append(cur)
        index = {b[0][0]: i for i, b in enumerate(blocks)}
        succ = []
        for i, b in enumerate(blocks):
            _, _, m, ops = b[-1]
            s = []
            if m[0] == "j":
                s = [index[ops[0].v]] if isinstance(ops[0], Imm) and ops[0].v in index else []
                if not isinstance(ops[0], Imm):
                    s = [index[t] for t in self.table]
            if m not in ("jmp", "ret", "ud2", "int") and i + 1 < len(blocks):
                s.append(i + 1)
            succ.append(s)
        eff = [[flag_effect(t[2], t[3]) for t in b] for b in blocks]
        live_in = [0] * len(blocks)
        changed = True
        while changed:
            changed = False
            for i in range(len(blocks) - 1, -1, -1):
                l = 0
                for s in succ[i]:
                    l |= live_in[s]
                for use, kill in reversed(eff[i]):
                    l = (l & ~kill) | use
                if l != live_in[i]:
                    live_in[i], changed = l, True

        body = []
        for i, b in enumerate(blocks):
            l = 0
            for s in succ[i]:
                l |= live_in[s]
            after = [0] * len(b)
            for k in range(len(b) - 1, -1, -1):
                after[k] = l
                use, kill = eff[i][k]
                l = (l & ~kill) | use
            if b[0][0] in targets:
                body.append(f"L{b[0][0]:x}:;")
            body.append(f"COV(@C+{len(self.cov)});")
            self.cov.append(tuple(sorted({t[2] for t in b})))
            for k, (a, n, m, ops) in enumerate(b):
                self.live, self.next = after[k], a + n
                try:
                    s = self.one(a, m, ops)
                except (Unsupported, IndexError, KeyError, AttributeError, TypeError, ValueError) as e:
                    raise Unsupported(f"{m}: {e}") from None
                if s:
                    body.append(s)
        last = parsed[-1][2]
        if last not in ("ret", "jmp", "ud2", "int"):
            body.append(self.tail(self.end) if self.end in self.img.funcs else f"wd2_trap(c, {self.end:#x}ull);")
        return self.finish(body)

    def finish(self, body) -> str:
        flush = " ".join([f"c->r[{i}] = {LOC[i]};" for i in sorted(self.wg)] +
                         [f"c->v[{i}].lo = x{i}; c->v[{i}].hi = y{i};" for i in sorted(self.wv)])
        load = " ".join([f"{LOC[i]} = c->r[{i}];" for i in sorted(self.ug)] +
                        [f"x{i} = c->v[{i}].lo; y{i} = c->v[{i}].hi;" for i in sorted(self.uv)])
        decl = "u64 " + ", ".join(LOC[i] for i in sorted(self.ug)) + "; u8 cf = 0, zf = 0, sf = 0, of = 0, pf = 0;"
        if self.uv:
            decl += " V " + ", ".join(f"x{i}, y{i}" for i in sorted(self.uv)) + ";"
        if self.jmpbufs:
            decl += " jmp_buf " + ", ".join(f"jb{i + 1}" for i in range(self.jmpbufs)) + ";"
        text = "\n  ".join([decl, "ENTER();", "@R"] + body).replace("@F", flush).replace("@R", load)
        return f"void f_{self.va:x}(Wd2Cpu* c) {{\n  {text}\n}}\n"

    # -- one instruction
    def one(self, a: int, mn: str, ops) -> str:
        if mn in NOPS:
            return ""
        lock = mn.startswith("lock ")
        m = mn[5:] if lock else mn
        n = len(ops)
        d = ops[0] if ops else None
        if m[0] == "v" or m in LEGACY_SSE:
            return self.vector(m, ops)
        if m[0] == "j":
            if m == "jmp":
                if isinstance(d, Imm):
                    return self.goto(d.v, a)
                t = self.rd(d, 8)
                cases = " ".join(f"case {x:#x}ull: goto L{x:x};" for x in sorted(self.table))
                self.indirect = self.indirect or not self.table
                sw = f"LOOP(); switch (t - WD2_IMAGE_BASE) {{ {cases} default: break; }} " if cases else ""
                return f"{{ const u64 t = {t}; {sw}@F wd2_call_indirect(c, t); return; }}"
            return f"if ({CC[m[1:]][0]}) {{ {self.goto(d.v, a)} }}"
        if m == "call":
            if isinstance(d, Imm) and self.img.names.get(self.img.import_at(d.v)) == "setjmp":
                self.jmpbufs += 1
                b = f"jb{self.jmpbufs}"
                return f"rsp -= 8; STS8(rsp, IMG({self.next:#x}ull)); @F WD2_SETJMP(c, {b}); @R"
            t = "" if isinstance(d, Imm) else f"const u64 t = {self.rd(d, 8)}; "
            self.indirect = self.indirect or bool(t)
            go = "wd2_call_indirect(c, t);" if t else self.call(d.v)
            return f"{{ {t}rsp -= 8; STS8(rsp, IMG({self.next:#x}ull)); @F {go} @R }}"
        if m == "ret":
            return f"RET_CHECK(); rsp += {8 + (d.v if d else 0)}; @F return;"
        if m in ("ud2", "int"):
            return f"@F wd2_trap(c, {a:#x}ull);"
        if m in ("mov", "movabs"):
            w = self.width(ops)
            if a in HEAP_ADDRESSES:
                if not isinstance(ops[1], Imm) or ops[1].v != HEAP_ADDRESSES[a]:
                    raise SystemExit(f"{a:#x}: expected heap address {HEAP_ADDRESSES[a]:#x}; not the supported game version?")
                return self.wr(d, f"WD2_HEAP({ops[1].v:#x}ull)", 8)
            if a == HEAP_TEST:
                return self.wr(d, f"WD2_HEAP_TEST({self.rd(ops[1], 8)})", 8)
            return self.wr(d, self.rd(ops[1], w), w)
        if m == "lea":
            return self.wr(d, self.addr(ops[1]))
        if m == "movzx":
            return self.wr(d, self.rd(ops[1]))
        if m in ("movsx", "movsxd"):
            return self.wr(d, f"({UT[d.w]})({IT[d.w]})({IT[ops[1].w]}){self.rd(ops[1])}")
        if m == "push":
            return f"{{ const u64 t = {self.rd(d, 8)}; rsp -= 8; STS8(rsp, t); }}"
        if m == "pop":
            return f"{{ const u64 t = LDS8(rsp); rsp += 8; {self.wr(d, 't', 8)} }}"
        if m.startswith("set"):
            return self.wr(d, CC[m[3:]][0])
        if m.startswith("cmov"):
            # A 32-bit cmov clears the upper half even when the move is not taken.
            return self.wr(d, f"{CC[m[4:]][0]} ? {self.rd(ops[1])} : {self.rd(d)}")
        if m == "cdqe":
            return self.wr(Reg(0, 8, 0), f"(u64)(i64)(i32){self.g(0)}")
        if m == "cwde":
            return self.wr(Reg(0, 4, 0), f"(u32)(i32)(i16){self.g(0)}")
        if m == "cdq":
            return self.wr(Reg(2, 4, 0), f"(i32){self.g(0)} < 0 ? ~0u : 0u")
        if m == "cqo":
            return self.wr(Reg(2, 8, 0), f"(i64){self.g(0)} < 0 ? ~0ull : 0ull")
        if m in ("mfence", "sfence", "lfence"):
            return "__atomic_thread_fence(__ATOMIC_SEQ_CST);"
        if m == "cld":
            return ""
        if m == "rdtsc":
            return f"{{ const u64 t = wd2_rdtsc(); {self.wr(Reg(0,4,0), 't')} {self.wr(Reg(2,4,0), 't >> 32')} }}"
        if m in ("cpuid", "rdtscp"):
            self.ug |= {0, 1, 2, 3}
            self.wg |= {0, 1, 2, 3} if m == "cpuid" else {0, 1, 2}
            if m == "cpuid":
                return ("{ u32 q[4]; wd2_cpuid((u32)rax, (u32)rcx, q);"
                        " rax = q[0]; rbx = q[1]; rcx = q[2]; rdx = q[3]; }")
            return "{ const u64 t = wd2_rdtsc(); rax = (u32)t; rdx = t >> 32; rcx = 0; }"
        if m == "pushfq":
            return "rsp -= 8; STS8(rsp, 0x202ull | cf | pf << 2 | zf << 6 | sf << 7 | (u64)of << 11);"
        if m == "popfq":
            return ("{ const u64 t = LDS8(rsp); rsp += 8;" +
                    self.flags(cf="t & 1", pf="t >> 2 & 1", zf="t >> 6 & 1", sf="t >> 7 & 1", of="t >> 11 & 1") + " }")
        return self.alu(m, ops, lock)

    def alu(self, m, ops, lock) -> str:
        d, n = ops[0], len(ops)
        if m == "cmpxchg16b":
            self.wg |= {0, 2}
            q = [self.g(i) for i in (0, 2, 3, 1)]
            return f"{{ const u8 ok = CAS16B({self.addr(d)}, &{q[0]}, &{q[1]}, {q[2]}, {q[3]});{self.flags(zf='ok')} }}"
        w = self.width(ops)
        T, top = UT[w], 8 * w - 1
        src = lambda i: self.rd(ops[i], w)
        head = lambda: f"const {T} a = {src(0)}, b = {src(1)};"
        logic = dict(cf="0", of="0")
        mem = isinstance(d, Mem)

        if lock or (m == "xchg" and any(isinstance(o, Mem) for o in ops)):
            if m == "xchg" and not mem:
                ops, d = (ops[1], ops[0]), ops[1]
            if not isinstance(d, Mem):
                raise Unsupported("lock on register")
            p = self.addr(d)
            if m == "xchg":
                return f"{{ const {T} t = XCHG{w}({p}, {self.rd(ops[1])}); {self.wr(ops[1], 't')} }}"
            if m == "cmpxchg":
                acc = Reg(0, w, 0)
                return (f"{{ const {T} a = {self.rd(acc)}, b = CAS{w}({p}, a, {src(1)}), r = a - b;"
                        + self.flags_res(w, cf="a < b", of=f"((a ^ b) & (a ^ r)) >> {top} & 1")
                        + f" if (a != b) {{ {self.wr(acc, 'b')} }} }}")
            if m in ("add", "xadd", "inc", "sub", "dec"):
                neg = m in ("sub", "dec")
                b = "1" if m in ("inc", "dec") else src(1)
                s = f"{{ const {T} b = {b}, a = XADD{w}({p}, {'-b' if neg else 'b'}), r = a {'-' if neg else '+'} b;"
                s += self.flags_res(w, of=(f"((a ^ b) & (a ^ r)) >> {top} & 1" if neg else
                                           f"(~(a ^ b) & (a ^ r)) >> {top} & 1"),
                                    **({} if m in ("inc", "dec") else {"cf": "a < b" if neg else "r < a"}))
                return s + (f" {self.wr(ops[1], 'a')} }}" if m == "xadd" else " }")
            if m in ("or", "and", "xor"):
                f = {"or": "XORR", "and": "XAND", "xor": "XOR_"}[m]
                op = {"or": "|", "and": "&", "xor": "^"}[m]
                return (f"{{ const {T} b = {src(1)}, r = {f}{w}({p}, b) {op} b;" + self.flags_res(w, **logic) + " (void)r; }")
            raise Unsupported("lock " + m)

        if m in ("add", "sub", "cmp", "adc", "sbb"):
            if m in ("adc", "sbb"):
                op = "+" if m == "adc" else "-"
                cf = f"(u128)a + b + k >> {8*w} & 1" if m == "adc" else "a < b || (k && a == b)"
                k, extra = "const u8 k = cf; ", " " + op + " k"
            else:
                op, k, extra = ("+", "", "") if m == "add" else ("-", "", "")
                cf = "r < a" if m == "add" else "a < b"
            of = f"(~(a ^ b) & (a ^ r)) >> {top} & 1" if op == "+" else f"((a ^ b) & (a ^ r)) >> {top} & 1"
            s = f"{{ {k}{head()} const {T} r = a {op} b{extra};" + self.flags_res(w, cf=cf, of=of)
            return s + (" }" if m == "cmp" else f" {self.wr(d, 'r', w)} }}")
        if m in ("and", "or", "xor", "test"):
            if m == "xor" and ops[0] == ops[1]:
                return self.wr(d, "0") + self.flags(zf="1", sf="0", pf="1", **logic)
            op = {"and": "&", "test": "&", "or": "|", "xor": "^"}[m]
            s = f"{{ {head()} const {T} r = a {op} b;" + self.flags_res(w, **logic)
            return s + (" }" if m == "test" else f" {self.wr(d, 'r', w)} }}")
        if m in ("inc", "dec"):
            op = "+" if m == "inc" else "-"
            lim = f"({T})1 << {top}" if m == "inc" else f"({T})~(({T})1 << {top})"
            return (f"{{ const {T} r = {src(0)} {op} 1;" + self.flags_res(w, of=f"r == ({T})({lim})")
                    + f" {self.wr(d, 'r', w)} }}")
        if m == "not":
            return self.wr(d, f"({T})~{src(0)}", w)
        if m == "neg":
            return (f"{{ const {T} a = {src(0)}, r = -a;" + self.flags_res(w, cf="a != 0", of=f"r == a && a")
                    + f" {self.wr(d, 'r', w)} }}")
        if m == "xchg":
            return f"{{ const {T} t = {src(0)}; {self.wr(d, src(1))} {self.wr(ops[1], 't')} }}"
        if m in ("shl", "sal", "shr", "sar", "rol", "ror"):
            return self.shift(m, ops, w)
        if m == "imul" and n > 1:
            a, b = (src(0), src(1)) if n == 2 else (src(1), src(2))
            wide = {2: "i32", 4: "i64", 8: "i128"}[w]
            I = IT[w]
            s = f"{{ const {wide} p = ({wide})({I})({a}) * ({I})({b});"
            return s + self.flags(cf=f"p != ({I})p", of=f"p != ({I})p", zf="0", sf="0", pf="0") + f" {self.wr(d, f'({T})p')} }}"
        if m in ("mul", "imul", "div", "idiv"):
            if w == 1 and m == "mul":
                return (f"{{ const u16 p = (u16)((u8){self.g(0)} * {src(0)});"
                        + self.flags(cf="p > 255", of="p > 255", zf="0", sf="0", pf="0") + f" {self.wr(Reg(0, 2, 0), 'p')} }}")
            if w == 1 and m == "div":
                return (f"{{ const u16 n = (u16){self.g(0)}; const u8 b = {src(0)}; if (b == 0 || n / b > 255)"
                        f" {{ @F wd2_trap(c, {self.next:#x}ull); }} {self.wr(Reg(0, 2, 0), '(u16)(n % b << 8 | n / b)')} }}")
            if w == 2 and m in ("div", "idiv"):
                t, n = ("u16", "u32") if m == "div" else ("i16", "i32")
                bad = "b == 0" if m == "div" else "b == 0 || (b == -1 && n == INT32_MIN)"
                return (f"{{ const {t} b = ({t})({src(0)}); const {n} n = ({n})((u32)(u16)({self.rd(Reg(2, 2, 0))}) << 16 | (u16)({self.rd(Reg(0, 2, 0))}));"
                        f" if ({bad}) {{ @F wd2_trap(c, {self.next:#x}ull); }}"
                        f" const {n} q = n / b; if (q != ({t})q) {{ @F wd2_trap(c, {self.next:#x}ull); }}"
                        f" const u16 rem = (u16)(n % b); {self.wr(Reg(0, 2, 0), '(u16)q')} {self.wr(Reg(2, 2, 0), 'rem')} }}")
            if w < 4:
                raise Unsupported("8/16-bit " + m)
            sg = m[0] == "i"
            X = {4: "i64", 8: "i128"}[w] if sg else {4: "u64", 8: "u128"}[w]
            U = {4: "u64", 8: "u128"}[w]
            E = IT[w] if sg else T
            ax, dx = Reg(0, w, 0), Reg(2, w, 0)
            if m in ("mul", "imul"):
                ov = f"p != ({X})({E})p"
                return (f"{{ const {X} p = ({X})({E}){self.rd(ax)} * ({E})({src(0)});"
                        + self.flags(cf=ov, of=ov, zf="0", sf="0", pf="0")
                        + f" {self.wr(ax, f'({T})p')} {self.wr(dx, f'({T})(({U})p >> {8*w})')} }}")
            # Dividing the most negative value by -1 overflows in C too: test it first.
            guard = f"b == 0 || (b == -1 && n == ({X})(({U})1 << {16*w-1}))" if sg else "b == 0"
            return (f"{{ const {E} b = ({E})({src(0)}); const {X} n = ({X})(({U})({self.rd(dx)}) << {8*w} | {self.rd(ax)});"
                    f" if ({guard}) {{ @F wd2_trap(c, {self.next:#x}ull); }}"
                    f" const {X} q = n / b; if (q != ({E})q) {{ @F wd2_trap(c, {self.next:#x}ull); }}"
                    f" const {T} rem = ({T})(n % b); {self.wr(ax, f'({T})q')} {self.wr(dx, 'rem')} }}")
        if m == "bt":
            if mem and isinstance(ops[1], Reg):
                raise Unsupported("bit string")
            return "{" + self.flags(cf=f"{src(0)} >> ({src(1)} & {8*w-1}) & 1") + " }"
        if m == "bextr":
            return (f"{{ const {T} r = ({T})bextr64({src(1)}, {src(2)});" + self.flags(zf="r == 0", sf="0", pf="0", **logic)
                    + f" {self.wr(d, 'r')} }}")
        if m == "andn":
            return f"{{ const {T} r = ~{src(1)} & {src(2)};" + self.flags_res(w, **logic) + f" {self.wr(d, 'r')} }}"
        if m == "blsi":
            return (f"{{ const {T} a = {src(1)}, r = a & -a;" + self.flags_res(w, cf="a != 0", of="0") + f" {self.wr(d, 'r')} }}")
        if m in ("lzcnt", "tzcnt", "popcnt", "bsf"):
            if w == 2:
                raise Unsupported("16-bit " + m)
            q = "ll" if w == 8 else ""
            f = {"lzcnt": f"a ? __builtin_clz{q}(a) : {8*w}", "tzcnt": f"a ? __builtin_ctz{q}(a) : {8*w}",
                 "popcnt": f"__builtin_popcount{q}(a)", "bsf": f"a ? __builtin_ctz{q}(a) : {self.rd(d)}"}[m]
            fl = (dict(zf="a == 0", cf="0") if m in ("popcnt", "bsf") else dict(cf="a == 0", zf="r == 0"))
            return f"{{ const {T} a = {src(1)}; const {T} r = {f};" + self.flags(sf="0", of="0", pf="0", **fl) + f" {self.wr(d, 'r')} }}"
        if m == "bswap":
            return self.wr(d, f"__builtin_bswap{8*w}({src(0)})")
        if m == "movbe":
            return self.wr(d, f"__builtin_bswap{8*w}({src(1)})", w)
        raise Unsupported("mnemonic")

    def shift(self, m, ops, w) -> str:
        d = ops[0]
        T, bits = UT[w], 8 * w
        mask = 63 if w == 8 else 31
        a = self.rd(d, w)
        const = len(ops) == 1 or isinstance(ops[1], Imm)
        cnt = str((ops[1].v if len(ops) > 1 else 1) & mask) if const else f"({self.rd(ops[1])}) & {mask}"
        if const and cnt == "0":
            return self.wr(d, a, w) if isinstance(d, Reg) else ""
        head = f"const {T} a = {a}; const u32 n = {cnt};"
        if m in ("rol", "ror"):
            k = f"(n & {bits-1})"
            l, r = ("<<", ">>") if m == "rol" else (">>", "<<")
            res = f"({T})(a {l} {k} | a {r} (({bits} - {k}) & {bits-1}))"
            fl = self.flags(cf="r & 1", of=f"(r >> {bits-1} ^ r) & 1") if m == "rol" else \
                self.flags(cf=f"r >> {bits-1} & 1", of=f"(r >> {bits-1} ^ r >> {bits-2}) & 1")
        elif m in ("shl", "sal"):
            res = f"({T})((u64)a << n)"
            cf = f"(u64)a >> ({bits} - n) & 1" if w == 8 else f"(u64)a << n >> {bits} & 1"
            fl = self.flags_res(w, cf=cf, of=f"(r >> {bits-1} ^ ({cf})) & 1")
        elif m == "shr":
            res = f"({T})((u64)a >> n)"
            fl = self.flags_res(w, cf="(u64)a >> (n - 1) & 1", of=f"a >> {bits-1} & 1")
        else:
            res = f"({T})((i64)({IT[w]})a >> n)"
            fl = self.flags_res(w, cf=f"(i64)({IT[w]})a >> (n - 1) & 1", of="0")
        if fl and not const:
            fl = f" if (n) {{{fl} }}"
        return f"{{ {head} const {T} r = {res};{fl} {self.wr(d, 'r', w)} }}"

    # -- vector instructions
    def vector(self, mn, ops) -> str:
        legacy = mn in LEGACY_SSE
        m = mn if legacy else mn[1:]
        d = ops[0]
        if legacy:
            ops = (d, d) + tuple(ops[1:])
        n = len(ops)
        wide = any(isinstance(o, (Vec, Mem)) and o.w == 32 for o in ops)

        def both(f):
            return self.wv_(d, f(False), f(True) if wide else None)

        if m in VMOVE:
            al = m in ("movaps", "movapd", "movdqa")
            if isinstance(d, Mem):
                p = f"A16({self.addr(d)})" if al else self.addr(d)
                s = f"ST{self.st(d)}16({p}, {self.x(ops[1].i)});"
                return s + (f" ST{self.st(d)}16({self.addr(d)} + 16, {self.x(ops[1].i, True)});" if wide else "")
            if al and isinstance(ops[1], Mem) and not wide:
                return self.wv_(d, f"LD{self.st(ops[1])}16(A16({self.addr(ops[1])}))")
            return both(lambda h: self.rv(ops[1], 16, h))
        if m in VBIN or m in VALIAS:
            f = VALIAS.get(m, m)
            if f == "xor" and ops[1] == ops[2]:
                return self.wv_(d, "VZ")
            return both(lambda h: f"o_{f}({self.rv(ops[1], 16, h)}, {self.rv(ops[2], 16, h)})")
        if m in VBINS:
            w = 8 if m in ("cvtsd2ss",) or (m.endswith("sd") and m != "cvtss2sd") else 4
            return self.wv_(d, f"o_{m}({self.rv(ops[1])}, {self.rv(ops[2], w)})", legacy=legacy)
        if m in VCMP:
            t, p = VCMP[m]
            w = {"ss": 4, "sd": 8}.get(t, 16)
            return both(lambda h: f"o_cmp{t}({self.rv(ops[1], 16, h)}, {self.rv(ops[2], w, h)}, {p})")
        if m in VUN:
            if m == "broadcastss":
                e = f"o_broadcastss({self.rv(ops[1], 4)})"
                return self.wv_(d, e, self.x(d.i) if wide else None)
            w = 8 if m == "movddup" and not wide else 16
            return both(lambda h: f"o_{m}({self.rv(ops[1], w, h)})")
        if m == "cvtps2pd" and wide:
            return f"{{ const V t = {self.rv(ops[1])}; {self.wv_(d, 'o_cvtps2pd(t)', 'o_cvtps2pd(vq(t.q[1]))')} }}"
        if m == "cvtpd2ps" and wide:
            lo, hi = (f"o_cvtpd2ps({self.rv(ops[1], 16, h)}).q[0]" for h in (False, True))
            return self.wv_(d, f"vqq({lo}, {hi})")
        if m in VUN128:
            if m == "cvttpd2dq" and isinstance(ops[1], (Vec, Mem)) and ops[1].w == 32:
                return self.wv_(d, f"vqq(o_cvttpd2dq({self.rv(ops[1], 16, 0)}).q[0], o_cvttpd2dq({self.rv(ops[1], 16, 1)}).q[0])")
            if wide:
                raise Unsupported("256-bit form")
            w = {"cvtpd2ps": 16, "cvttpd2dq": 16, "pmovzxbd": 4, "pmovsxbd": 4, "pmovzxbq": 2, "pmovzxwq": 4}.get(m, 8)
            return self.wv_(d, f"o_{m}({self.rv(ops[1], w)})")
        if m == "cvtps2ph":
            if wide or ops[2].v not in (0, 4):
                raise Unsupported("256-bit form or rounding mode")
            e = f"o_cvtps2ph({self.x(ops[1].i)})"
            return f"ST{self.st(d)}8({self.addr(d)}, {e}.q[0]);" if isinstance(d, Mem) else self.wv_(d, e)
        if m in VUNI and isinstance(ops[2], Imm):
            f = "pshufd" if m == "permilps" else m
            sh = VUNI[m]
            return both(lambda h: f"o_{f}({self.rv(ops[1], 16, h)}, {ops[2].v >> (sh if h else 0)})")
        if m == "permilps":
            return both(lambda h: f"o_permilpsv({self.rv(ops[1], 16, h)}, {self.rv(ops[2], 16, h)})")
        if m in VBINI:
            w = {"insertps": 4, "roundss": 4, "roundsd": 8}.get(m, 16)
            i = ops[3].v
            if m == "insertps" and isinstance(ops[2], Mem):
                i &= 0x3F
            sh = VBINI[m]
            return both(lambda h: f"o_{m}({self.rv(ops[1], 16, h)}, {self.rv(ops[2], w, h)}, {i >> (sh if h else 0)})")
        if m in VSHIFT:
            if wide:
                raise Unsupported("AVX2")
            b = f"vq({ops[2].v})" if isinstance(ops[2], Imm) else self.rv(ops[2])
            return self.wv_(d, f"o_{m}({self.rv(ops[1])}, {b})")
        if m in ("pslldq", "psrldq"):
            return self.wv_(d, f"o_{m}({self.rv(ops[1])}, {min(ops[2].v, 16)})")
        if m in ("blendvps", "blendvpd", "pblendvb"):
            return both(lambda h: f"o_{m}({self.rv(ops[1], 16, h)}, {self.rv(ops[2], 16, h)}, {self.rv(ops[3], 16, h)})")
        if m in ("movss", "movsd"):
            w = 4 if m == "movss" else 8
            if isinstance(d, Mem):
                return f"ST{self.st(d)}{w}({self.addr(d)}, {self.x(ops[1].i)}.{'d' if w == 4 else 'q'}[0]);"
            if n == 2:
                return self.wv_(d, self.rv(ops[1], w))
            return self.wv_(d, f"o_{m}({self.rv(ops[1])}, {self.rv(ops[2])})")
        if m in ("movd", "movq"):
            w = 4 if m == "movd" else 8
            f = "d" if w == 4 else "q"
            s = ops[1]
            if isinstance(d, Vec):
                if isinstance(s, Vec):
                    return self.wv_(d, f"vq({self.x(s.i)}.q[0])")
                return self.wv_(d, f"vq({self.rd(s, w)})")
            return self.wr(d, f"{self.x(s.i)}.{f}[0]", w)
        if m in ("movlps", "movlpd", "movhps", "movhpd"):
            k = 1 if m[3] == "h" else 0
            if isinstance(d, Mem):
                return f"ST{self.st(d)}8({self.addr(d)}, {self.x(ops[1].i)}.q[{k}]);"
            a, b = self.rv(ops[1]), self.rd(ops[2], 8)
            return self.wv_(d, f"vqq({a}.q[0], {b})" if k else f"vqq({b}, {a}.q[1])")
        if m in ("cvtsi2ss", "cvtsi2sd"):
            s = ops[2]
            f, t = ("ps", "float") if m[-1] == "s" and m[-2] == "s" else ("pd", "double")
            return f"{{ V t = {self.rv(ops[1])}; t.{f}[0] = ({t})({IT[s.w]})({self.rd(s)}); {self.wv_(d, 't')} }}"
        if m in ("cvttss2si", "cvttsd2si", "cvtss2si", "cvtsd2si"):
            sd = "sd2" in m
            e = f"{self.rv(ops[1], 8 if sd else 4)}.{'pd' if sd else 'ps'}[0]"
            if m[3] != "t" and not m.startswith("cvtt"):
                e = f"__builtin_nearbyint{'' if sd else 'f'}({e})"
            return self.wr(d, f"cvtt_{'d' if sd else 'f'}2i{8*d.w}({e})")
        if m in ("ucomiss", "ucomisd", "comiss", "comisd"):
            sd = m.endswith("sd")
            t, f, w = ("double", "pd", 8) if sd else ("float", "ps", 4)
            return (f"{{ const {t} a = {self.x(d.i)}.{f}[0], b = {self.rv(ops[1], w)}.{f}[0];"
                    + self.flags(zf="!(a < b || a > b)", cf="!(a >= b)", pf="a != a || b != b", sf="0", of="0") + " }")
        if m == "ptest":
            a, b = self.rv(d), self.rv(ops[1])
            s = f"{{ V t, u; const V a = {a}, b = {b}; t.q = a.q & b.q; u.q = ~a.q & b.q; u64 z = t.q[0] | t.q[1], k = u.q[0] | u.q[1];"
            if wide:
                s += (f" const V a2 = {self.rv(d, 16, True)}, b2 = {self.rv(ops[1], 16, True)}; t.q = a2.q & b2.q;"
                      " u.q = ~a2.q & b2.q; z |= t.q[0] | t.q[1]; k |= u.q[0] | u.q[1];")
            return s + self.flags(zf="z == 0", cf="k == 0", sf="0", of="0", pf="0") + " (void)z; (void)k; }"
        if m in ("movmskps", "movmskpd", "pmovmskb"):
            e = f"o_{m}({self.x(ops[1].i)})"
            if wide:
                e += f" | o_{m}({self.x(ops[1].i, True)}) << {4 if m == 'movmskps' else 2}"
            return self.wr(d, e)
        if m in ("pinsrb", "pinsrw", "pinsrd", "pinsrq"):
            w = {"b": 1, "w": 2, "d": 4, "q": 8}[m[-1]]
            return (f"{{ V t = {self.rv(ops[1])}; t.{m[-1]}[{ops[3].v & (16 // w - 1)}] = ({UT[w]}){self.rd(ops[2], w)};"
                    f" {self.wv_(d, 't')} }}")
        if m in ("pextrb", "pextrw", "pextrd", "pextrq", "extractps"):
            f = "d" if m == "extractps" else m[-1]
            w = {"b": 1, "w": 2, "d": 4, "q": 8}[f]
            return self.wr(d, f"{self.x(ops[1].i)}.{f}[{ops[2].v & (16 // w - 1)}]", w)
        if m == "insertf128":
            b = self.rv(ops[2])
            if ops[3].v & 1:
                return f"{{ const V t = {b}; {self.wv_(d, self.x(ops[1].i), 't')} }}"
            return f"{{ const V t = {b}; {self.wv_(d, 't', self.x(ops[1].i, True))} }}"
        if m == "extractf128":
            e = self.x(ops[1].i, bool(ops[2].v & 1))
            return f"ST{self.st(d)}16({self.addr(d)}, {e});" if isinstance(d, Mem) else self.wv_(d, e)
        if m == "perm2f128":
            def pick(k):
                return "VZ" if k & 8 else self.rv(ops[2] if k & 2 else ops[1], 16, bool(k & 1))
            i = ops[3].v
            return f"{{ const V t = {pick(i & 15)}, u = {pick(i >> 4)}; {self.wv_(d, 't', 'u')} }}"
        if m == "stmxcsr":
            return self.wr(d, "GET_MXCSR(c)", 4)
        if m == "ldmxcsr":
            return f"SET_MXCSR(c, {self.rd(d, 4)});"
        raise Unsupported("mnemonic")


# ------------------------------------------------------------------------- commands
def lift_one(img, md, va):
    f = Function(img, md, va)
    f.text = f.lift()
    return f


_G: dict = {}


def _init(image, meta):
    _G["img"], _G["md"] = Image(image, meta), Cs(CS_ARCH_X86, CS_MODE_64)


def shape(ops, vector):
    """Operand kinds and widths; immediates of vector instructions select the operation."""
    return tuple((type(o).__name__, o.v if vector else 0) if isinstance(o, Imm) else
                 (type(o).__name__, o.w, getattr(o, "sh", 0)) for o in ops)


def _samples(f, img, found, limit=3):
    """Up to `limit` encodings of every instruction form, for single-instruction tests."""
    for a, n, mn, o in f.ins:
        if mn[0] == "j" or mn in NOPS:
            continue
        ops = parse_ops(o)
        got = found.setdefault((mn, shape(ops, mn[0] == "v")), {})
        if len(got) < limit and "rip" not in o and "sp" not in o.replace("bsp", ""):
            got.setdefault(img.b[a : a + n], o)


def _survey(chunk):
    out, found = [], {}
    for va in chunk:
        try:
            f = lift_one(_G["img"], _G["md"], va)
            _samples(f, _G["img"], found)
            out.append((va, len(f.ins), None, sorted(f.callees), f.imports, f.indirect, f.fs, bool(f.table),
                        sorted(f.mnems), len(f.text)))
        except Unsupported as e:
            out.append((va, 0, str(e), [], False, False, False, False, [], 0))
    return out, found


def survey(image, meta, jobs=None):
    """Lift every function in memory; returns (records, sample instruction encodings)."""
    img = Image(image, meta)
    step = 1500
    chunks = [img.starts[i : i + step] for i in range(0, len(img.starts), step)]
    jobs = jobs or max(1, (os.cpu_count() or 4) - 2)
    with multiprocessing.Pool(jobs, _init, (image, meta)) as pool:
        recs, found = [], {}
        for part, sub in pool.imap(_survey, chunks):
            recs += part
            for k, v in sub.items():
                got = found.setdefault(k, {})
                for code, text in v.items():
                    if len(got) < 3:
                        got.setdefault(code, text)
        return recs, found


def closure(img, md, roots, cache):
    """All functions reachable by direct calls, lifted."""
    todo, out = list(roots), {}
    while todo:
        va = todo.pop()
        if va in out:
            continue
        if va not in cache:
            cache[va] = lift_one(img, md, va)
        out[va] = cache[va]
        todo.extend(out[va].callees)
    return out


def write_units(funcs: dict, out_dir: str, units: int) -> int:
    """Write lifted functions as C files; returns the number of coverage points.

    Direct callees that are not in `funcs` are declared; the caller defines them.
    """
    os.makedirs(out_dir, exist_ok=True)
    for name in os.listdir(out_dir):
        if re.fullmatch(r"lifted_\d+\.c", name):
            os.remove(os.path.join(out_dir, name))
    order = sorted(funcs)
    cov = 0
    with open(os.path.join(out_dir, "lifted_decl.h"), "w", newline="\n") as h:
        h.write('#pragma once\n#include "wd2_lift_rt.h"\n')
        h.writelines(f"void f_{va:x}(Wd2Cpu* c);\n" for va in sorted(set(order).union(*(f.callees for f in funcs.values()))))
    parts = [[] for _ in range(units)]
    size = [0] * units
    with open(os.path.join(out_dir, "coverage.txt"), "w", newline="\n") as ct:
        for va in order:
            f = funcs[va]
            k = size.index(min(size))
            parts[k].append(f.text.replace("@C", str(cov)))
            size[k] += len(f.text)
            for i, m in enumerate(f.cov):
                ct.write(f"{cov + i} {va:x} {','.join(x.replace(' ', '_') for x in m)}\n")
            cov += len(f.cov)
    for k, p in enumerate(parts):
        with open(os.path.join(out_dir, f"lifted_{k:03d}.c"), "w", newline="\n") as f:
            f.write('#include "lifted_decl.h"\n' + "\n".join(p))
    return cov


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("survey")
    e = sub.add_parser("emit")
    for p in (s, e):
        p.add_argument("image")
        p.add_argument("meta")
    e.add_argument("out")
    e.add_argument("va", nargs="+", type=lambda v: int(v, 16))
    a = ap.parse_args()
    if a.cmd == "emit":
        img = Image(a.image, a.meta)
        funcs = closure(img, Cs(CS_ARCH_X86, CS_MODE_64), a.va, {})
        write_units(funcs, a.out, 1)
        print(f"{len(funcs)} functions -> {a.out}")
        return 0
    recs, _ = survey(a.image, a.meta)
    ok = [r for r in recs if r[2] is None]
    print(f"functions: {len(ok)}/{len(recs)} lifted ({100*len(ok)/len(recs):.2f}%), "
          f"{sum(r[1] for r in ok)} instructions, {sum(r[9] for r in ok)/1e6:.0f} MB of C")
    print(f"with jump tables: {sum(r[7] for r in ok)}, calling imports: {sum(r[4] for r in ok)}, "
          f"indirect calls: {sum(r[5] for r in ok)}")
    for why, n in collections.Counter(r[2] for r in recs if r[2]).most_common(40):
        print(f"  {n:6d}  {why}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
