#!/usr/bin/env python3
import argparse
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile

USAGE = """Shared libraries built by Mettle for RISC-V Linux, checked and run.

Builds tests/riscv/linux/shared/lib.mettle with helper.c (compiled -fPIC by
clang) into a shared library with `--build --shared`, for rv64 lp64, rv64
lp64d and rv32 ilp32. Reads the result and requires: ET_DYN with no entry
and no PT_INTERP, DT_SONAME, DF_SYMBOLIC and DF_BIND_NOW, every exported
symbol found through both .hash and .gnu.hash the way ld.so looks it up,
every dynamic relocation inside a writable segment, DT_RELACOUNT relative
relocations first, and every call from .text into .plt reaching a GOT slot
that carries the R_RISCV_JUMP_SLOT of the symbol called. When ld.lld is
found ($METTLE_RISCV_LLD, else ld.lld or ld.lld-20 on PATH), links the same
objects with `ld.lld -shared -Bsymbolic -z now -z notext` and requires the
same imports, exports, jump slots, symbolic relocations and call sites, then
links app.c against the Mettle library with ld.lld and requires it to bind
lib_add. Every variable the library publishes must be protected, so no
program can take a copy of it that the library would not see. Then links
main.mettle against the library with `-lshared` and requires ET_EXEC with
PT_INTERP first naming the glibc loader of the ABI, DT_NEEDED libshared.so,
the three symbols the library imports exported, every call into .plt
reaching the jump slot of lib_add or lib_word, and, with ld.lld, the same
imports, exports, slots and calls as ld.lld links from the same object and
library. Then, when qemu-riscv64 or qemu-riscv32 is found, builds
tests/riscv/linux/shared/loader.mettle with --pie, puts it under a prefix
at the PT_INTERP path of each ABI with the libraries in its lib directory,
and runs main.mettle and the run_*.mettle programs with `qemu -L prefix`,
once looking names up through .gnu.hash and once through .hash
(METTLE_LOADER_HASH=sysv). Each must print what the same sources print
joined into one file and linked statically, on RISC-V and on x86-64.
When a RISC-V glibc holds the loader the PT_INTERP of an ABI names, under
$METTLE_RISCV_GLIBC or else /usr/riscv64-linux-gnu or /usr/riscv32-linux-gnu
where gcc-riscv64-linux-gnu installs it, the same programs also run under
that ld.so with `qemu -L root` and LD_LIBRARY_PATH naming the libraries,
and must print the same. Without the emulator the programs do not run and
the output says so.

Last, requires a library reading an imported variable, a program reading a
library's variable, a program taking a library function's address,
thread-local storage and constructors in a library, and a library that
needs libc.so.6 to be refused by name with what to do instead.

The exit status is 0 when it passed or skipped (the reason is printed) and
1 on a failure.
"""

ROOT = pathlib.Path(__file__).resolve().parent.parent
DIR = ROOT / "tests" / "riscv" / "linux" / "shared"
METTLE = ROOT / "bin" / "mettle"

TARGETS = [
    ("rv64 lp64", 64, "riscv64-unknown-elf", "rv64imac", "lp64", []),
    ("rv64 lp64d", 64, "riscv64-unknown-elf", "rv64imafdc", "lp64d",
     ["--isa", "rv64imafdc", "--abi", "lp64d"]),
    ("rv32 ilp32", 32, "riscv32-unknown-elf", "rv32imac", "ilp32", []),
]

R_RELATIVE = 3
R_JUMP_SLOT = 5


def run(command, timeout=120):
    try:
        done = subprocess.run(command, capture_output=True, text=True,
                              timeout=timeout)
        return done.returncode, done.stdout + done.stderr
    except (OSError, subprocess.TimeoutExpired) as error:
        return 127, str(error)


def which(*names):
    for name in names:
        if name and (os.path.isfile(name) or shutil.which(name)):
            return name if os.path.isfile(name) else shutil.which(name)
    return None


class Elf:
    def __init__(self, path):
        self.data = pathlib.Path(path).read_bytes()
        self.wide = self.data[4] == 2
        w = self.wide
        head = "<HHIQQQIHHHHHH" if w else "<HHIIIIIHHHHHH"
        f = struct.unpack_from(head, self.data, 16)
        self.type, self.entry = f[0], f[3]
        self.phoff, self.shoff = f[4], f[5]
        self.phnum, self.shnum, self.shstrndx = f[9], f[11], f[12]
        self.segments = [self._segment(i) for i in range(self.phnum)]
        self.sections = [self._section(i) for i in range(self.shnum)]
        names = self.sections[self.shstrndx]
        for s in self.sections:
            s["name"] = self._string(names["offset"], s["name_at"])
        self.by_name = {s["name"]: s for s in self.sections}
        self.dynsym = self._symbols(".dynsym", ".dynstr")
        self.dynamic = self._dynamic()

    def _segment(self, i):
        if self.wide:
            at = self.phoff + i * 56
            t, fl, off, va, _, fs, ms, al = struct.unpack_from(
                "<IIQQQQQQ", self.data, at)
        else:
            at = self.phoff + i * 32
            t, off, va, _, fs, ms, fl, al = struct.unpack_from(
                "<IIIIIIII", self.data, at)
        return {"type": t, "flags": fl, "vaddr": va, "memsz": ms}

    def _section(self, i):
        if self.wide:
            f = struct.unpack_from("<IIQQQQIIQQ", self.data,
                                   self.shoff + i * 64)
        else:
            f = struct.unpack_from("<IIIIIIIIII", self.data,
                                   self.shoff + i * 40)
        return {"name_at": f[0], "type": f[1], "addr": f[3],
                "offset": f[4], "size": f[5], "link": f[6]}

    def _string(self, base, at):
        end = self.data.index(b"\0", base + at)
        return self.data[base + at:end].decode()

    def _symbols(self, table, strings):
        if table not in self.by_name:
            return []
        s = self.by_name[table]
        names = self.by_name[strings]["offset"]
        size = 24 if self.wide else 16
        out = []
        for i in range(s["size"] // size):
            at = s["offset"] + i * size
            if self.wide:
                n, info, other, ndx, value, sz = struct.unpack_from(
                    "<IBBHQQ", self.data, at)
            else:
                n, value, sz, info, other, ndx = struct.unpack_from(
                    "<IIIBBH", self.data, at)
            out.append({"name": self._string(names, n), "value": value,
                        "size": sz, "bind": info >> 4, "kind": info & 15,
                        "ndx": ndx, "other": other & 3})
        return out

    def _dynamic(self):
        s = self.by_name.get(".dynamic")
        if not s:
            return []
        fmt, size = ("<qQ", 16) if self.wide else ("<iI", 8)
        out = []
        for i in range(s["size"] // size):
            tag, value = struct.unpack_from(fmt, self.data,
                                            s["offset"] + i * size)
            if tag == 0:
                break
            out.append((tag, value))
        return out

    def tag(self, tag):
        found = [v for t, v in self.dynamic if t == tag]
        return found[0] if found else None

    def word(self, address, size=None):
        size = size or (8 if self.wide else 4)
        for s in self.sections:
            if s["type"] != 8 and s["addr"] <= address < s["addr"] + \
                    s["size"] and s["addr"]:
                at = s["offset"] + address - s["addr"]
                return int.from_bytes(self.data[at:at + size], "little")
        return None

    def relas(self, address, size):
        out = []
        width = 24 if self.wide else 12
        for s in self.sections:
            if s["addr"] == address and s["type"] == 4:
                base = s["offset"]
                break
        else:
            return out
        for i in range(size // width):
            at = base + i * width
            if self.wide:
                off, info, add = struct.unpack_from("<QQq", self.data, at)
                sym, kind = info >> 32, info & 0xFFFFFFFF
            else:
                off, info, add = struct.unpack_from("<IIi", self.data, at)
                sym, kind = info >> 8, info & 0xFF
            out.append({"offset": off, "type": kind, "symbol":
                        self.dynsym[sym]["name"] if sym else "",
                        "addend": add})
        return out

    def dyn_relas(self):
        rela = self.relas(self.tag(7) or -1, self.tag(8) or 0)
        plt = self.relas(self.tag(23) or -1, self.tag(2) or 0)
        return rela, plt


def gnu_hash(name):
    h = 5381
    for c in name.encode():
        h = (h * 33 + c) & 0xFFFFFFFF
    return h


def elf_hash(name):
    h = 0
    for c in name.encode():
        h = ((h << 4) + c) & 0xFFFFFFFF
        g = h & 0xF0000000
        if g:
            h ^= g >> 24
        h &= ~g & 0xFFFFFFFF
    return h


def sysv_lookup(elf, name):
    s = elf.by_name[".hash"]
    words = struct.unpack_from("<%dI" % (s["size"] // 4), elf.data,
                               s["offset"])
    buckets = words[0]
    i = words[2 + elf_hash(name) % buckets]
    while i:
        if elf.dynsym[i]["name"] == name:
            return i
        i = words[2 + buckets + i]
    return 0


def gnu_lookup(elf, name):
    s = elf.by_name[".gnu.hash"]
    at = s["offset"]
    buckets, offset, words, shift = struct.unpack_from("<4I", elf.data, at)
    bits = 64 if elf.wide else 32
    at += 16
    bloom = struct.unpack_from("<%d%s" % (words, "Q" if elf.wide else "I"),
                               elf.data, at)
    at += words * bits // 8
    h = gnu_hash(name)
    mask = bloom[(h // bits) % words]
    if not (mask >> (h % bits)) & 1 or not (mask >> ((h >> shift) % bits)) & 1:
        return 0
    i = struct.unpack_from("<I", elf.data, at + 4 * (h % buckets))[0]
    chains = at + 4 * buckets
    while i:
        value = struct.unpack_from("<I", elf.data, chains + 4 * (i - offset))[0]
        if (value | 1) == (h | 1) and elf.dynsym[i]["name"] == name:
            return i
        if value & 1:
            return 0
        i += 1
    return 0


def jal_target(word):
    imm = ((word >> 31) & 1) << 20 | ((word >> 12) & 0xFF) << 12 | \
        ((word >> 20) & 1) << 11 | ((word >> 21) & 0x3FF) << 1
    return imm - (1 << 21) if imm & (1 << 20) else imm


def cj_target(half):
    bits = [(12, 11), (11, 4), (10, 9), (9, 8), (8, 10), (7, 6), (6, 7),
            (5, 3), (4, 2), (3, 1), (2, 5)]
    imm = 0
    for src, dst in bits:
        imm |= ((half >> src) & 1) << dst
    return imm - (1 << 12) if imm & (1 << 11) else imm


def short_call(half, wide):
    quadrant_one = half & 3 == 1
    return quadrant_one and (half >> 13 == 5 or (half >> 13 == 1 and
                                                 not wide))


def decode_calls(elf):
    text = elf.by_name[".text"]
    plt = elf.by_name.get(".plt")
    if not plt:
        return []
    data = elf.data[text["offset"]:text["offset"] + text["size"]]
    calls = []
    i = 0
    mask = (1 << (64 if elf.wide else 32)) - 1
    while i + 4 <= len(data):
        a = int.from_bytes(data[i:i + 4], "little")
        target = None
        if a & 3 != 3:
            if short_call(a & 0xFFFF, elf.wide):
                target = text["addr"] + i + cj_target(a & 0xFFFF)
            step = 2
        else:
            b = int.from_bytes(data[i + 4:i + 8], "little")
            rd = (a >> 7) & 31
            if a & 0x7F == 0x6F:
                target = text["addr"] + i + jal_target(a)
            elif a & 0x7F == 0x17 and b & 0x707F == 0x67 and \
                    (b >> 15) & 31 == rd:
                hi = a & 0xFFFFF000
                hi = hi - (1 << 32) if hi & 0x80000000 else hi
                lo = b >> 20
                lo = lo - 4096 if lo & 0x800 else lo
                target = text["addr"] + i + hi + lo
            step = 4
        if target is not None and \
                plt["addr"] <= target & mask < plt["addr"] + plt["size"]:
            calls.append((text["addr"] + i, target & mask))
        i += step
    return calls


def plt_slot(elf, stub):
    a = elf.word(stub, 4)
    b = elf.word(stub + 4, 4)
    hi = a & 0xFFFFF000
    hi = hi - (1 << 32) if hi & 0x80000000 else hi
    lo = b >> 20
    lo = lo - 4096 if lo & 0x800 else lo
    return (stub + hi + lo) & ((1 << (64 if elf.wide else 32)) - 1)


def owner(elf, address):
    for s in elf.dynsym:
        if s["ndx"] and not s["name"].startswith("mettle_") and \
                s["value"] <= address < s["value"] + max(s["size"], 1):
            return s["name"]
    return "?"


def facts(elf):
    rela, plt = elf.dyn_relas()
    slots = {r["offset"]: r["symbol"] for r in plt}
    calls = sorted((owner(elf, site), slots.get(plt_slot(elf, stub), "?"))
                   for site, stub in decode_calls(elf))
    got = elf.by_name.get(".got")
    in_got = (lambda a: got and got["addr"] <= a < got["addr"] + got["size"])
    symbolic = sorted((r["symbol"], r["addend"],
                       "got" if in_got(r["offset"]) else
                       owner(elf, r["offset"]))
                      for r in rela if r["type"] not in (0, R_RELATIVE))
    relative = sorted((owner(elf, r["offset"]), owner(elf, r["addend"]))
                      for r in rela if r["type"] == R_RELATIVE and
                      not in_got(r["offset"]))
    imports = sorted(s["name"] for s in elf.dynsym if s["name"] and
                     s["ndx"] == 0)
    exports = sorted((s["name"], s["kind"], s["bind"]) for s in elf.dynsym
                     if s["ndx"] and not s["name"].startswith("mettle_"))
    return {"imports": imports, "exports": exports,
            "jump slots": sorted(slots.values()), "symbolic": symbolic,
            "relative": relative, "calls": calls}


def check_own(elf, soname):
    problems = []
    if elf.type != 3 or elf.entry != 0:
        problems.append("not ET_DYN with entry 0")
    if any(s["type"] == 3 for s in elf.segments):
        problems.append("has PT_INTERP")
    if not any(s["type"] == 2 for s in elf.segments):
        problems.append("no PT_DYNAMIC")
    strtab = elf.by_name[".dynstr"]["offset"]
    if elf.tag(14) is None or elf._string(strtab, elf.tag(14)) != soname:
        problems.append("DT_SONAME is not %s" % soname)
    if (elf.tag(30) or 0) & 0xA != 0xA:
        problems.append("DT_FLAGS lacks DF_SYMBOLIC or DF_BIND_NOW")
    for s in elf.dynsym:
        if s["ndx"] and s["kind"] == 1 and s["other"] != 3:
            problems.append("the variable %s is not protected" % s["name"])
    for i, s in enumerate(elf.dynsym):
        if not s["ndx"]:
            continue
        if sysv_lookup(elf, s["name"]) != i:
            problems.append(".hash does not find %s" % s["name"])
        if gnu_lookup(elf, s["name"]) != i:
            problems.append(".gnu.hash does not find %s" % s["name"])
    for name in ("absent_symbol", "lib_addx"):
        if sysv_lookup(elf, name) or gnu_lookup(elf, name):
            problems.append("a hash table finds %s, which is not there" %
                            name)
    rela, plt = elf.dyn_relas()
    writable = [s for s in elf.segments if s["type"] == 1 and s["flags"] & 2]
    for r in rela + plt:
        if r["type"] and not any(s["vaddr"] <= r["offset"] <
                                 s["vaddr"] + s["memsz"] for s in writable):
            problems.append("relocation at 0x%x is outside every writable "
                            "segment" % r["offset"])
    count = elf.tag(0x6ffffff9) or 0
    if any(r["type"] != R_RELATIVE for r in rela[:count]) or \
            any(r["type"] == R_RELATIVE for r in rela[count:]):
        problems.append("the relative relocations are not the first "
                        "DT_RELACOUNT")
    if any(r["type"] != R_JUMP_SLOT for r in plt):
        problems.append(".rela.plt holds something other than jump slots")
    calls = facts(elf)["calls"]
    if not calls or any(name == "?" for _, name in calls):
        problems.append("a call into .plt does not reach a jump slot: %s" %
                        calls)
    return problems


def compare(mine, theirs):
    problems = []
    a = facts(mine)
    b = facts(theirs)
    for key in a:
        if a[key] != b[key]:
            problems.append("%s differ from ld.lld: %s against %s" %
                            (key, a[key], b[key]))
    return problems


def one(target, work, clang, lld):
    label, xlen, triple, march, mabi, flags = target
    helper = work / "helper.o"
    code, out = run([clang, "--target=" + triple, "-march=" + march,
                     "-mabi=" + mabi, "-O2", "-fPIC", "-c",
                     str(DIR / "helper.c"), "-o", str(helper)])
    if code:
        return ["clang failed: " + out[:300]]
    lib = work / "libshared.so"
    code, out = run([str(METTLE), "--build", "--emit-obj", "--shared",
                     "--quiet", str(DIR / "lib.mettle"), "--target",
                     "riscv%d-linux" % xlen, "-o", str(lib), "--link-arg",
                     str(helper)] + flags)
    if code:
        return ["mettle --shared failed: " + " ".join(out.split())[:400]]
    elf = Elf(lib)
    problems = check_own(elf, "libshared.so")
    if not lld:
        return problems
    obj = lib.with_suffix(".o")
    theirs = work / "liblld.so"
    code, out = run([lld, "-shared", "-Bsymbolic", "-z", "now", "-z",
                     "notext", "-soname", "libshared.so", "-o", str(theirs),
                     str(obj), str(helper)])
    if code:
        return problems + ["ld.lld failed: " + out[:300]]
    problems += compare(elf, Elf(theirs))
    app = work / "app.o"
    code, out = run([clang, "--target=" + triple, "-march=" + march,
                     "-mabi=" + mabi, "-O2", "-fno-pic", "-c",
                     str(DIR / "app.c"), "-o", str(app)])
    exe = work / "app"
    code, out = run([lld, "-e", "app_main", "-o", str(exe), str(app),
                     str(lib)]) if not code else (code, out)
    if code:
        return problems + ["ld.lld cannot link a program against the "
                           "library: " + out[:300]]
    prog = Elf(exe)
    strtab = prog.by_name[".dynstr"]["offset"]
    needed = [prog._string(strtab, v) for t, v in prog.dynamic if t == 1]
    rela, plt = prog.dyn_relas()
    if needed != ["libshared.so"] or \
            [r["symbol"] for r in plt] != ["lib_add"] or rela:
        problems.append("ld.lld bound the program as NEEDED %s, slots %s, "
                        "relocations %s" % (needed, plt, rela))
    return problems


LOADERS = {"rv64 lp64": "/lib/ld-linux-riscv64-lp64.so.1",
           "rv64 lp64d": "/lib/ld-linux-riscv64-lp64d.so.1",
           "rv32 ilp32": "/lib/ld-linux-riscv32-ilp32.so.1"}


def program_facts(elf):
    strtab = elf.by_name[".dynstr"]["offset"]
    rela, plt = elf.dyn_relas()
    slots = {r["offset"]: r["symbol"] for r in plt}
    calls = sorted(slots.get(plt_slot(elf, stub), "?")
                   for _, stub in decode_calls(elf))
    return {"needed": [elf._string(strtab, v) for t, v in elf.dynamic
                       if t == 1],
            "jump slots": sorted(slots.values()),
            "imports": sorted((s["name"], s["kind"]) for s in elf.dynsym
                              if s["name"] and not s["ndx"]),
            "exports": sorted((s["name"], s["kind"]) for s in elf.dynsym
                              if s["ndx"]),
            "calls": sorted(set(calls)),
            "other relocations": sorted(r["type"] for r in rela if r["type"])}


def check_program(elf, loader):
    problems = []
    if elf.type != 2:
        problems.append("the program is not ET_EXEC")
    if not elf.segments or elf.segments[0]["type"] != 3:
        problems.append("PT_INTERP is not the first program header")
    interp = elf.by_name.get(".interp")
    if not interp or elf.data[interp["offset"]:interp["offset"] +
                              interp["size"]] != loader.encode() + b"\0":
        problems.append("PT_INTERP does not name %s" % loader)
    f = program_facts(elf)
    if f["needed"] != ["libshared.so"]:
        problems.append("DT_NEEDED is %s" % f["needed"])
    want = ["host_scale", "host_twice", "host_value"]
    if [name for name, _ in f["exports"]] != want:
        problems.append("the program exports %s, not %s" % (f["exports"],
                                                             want))
    if f["calls"] != ["lib_add", "lib_word"]:
        problems.append("calls into .plt reach %s" % f["calls"])
    for i, sym in enumerate(elf.dynsym):
        if sym["ndx"] and (sysv_lookup(elf, sym["name"]) != i or
                           gnu_lookup(elf, sym["name"]) != i):
            problems.append("a hash table does not find %s" % sym["name"])
    return problems


def program(target, work, lld):
    label, xlen, triple, march, mabi, flags = target
    exe = work / "app"
    code, out = run([str(METTLE), "--build", "--emit-obj", "--quiet",
                     str(DIR / "main.mettle"), "--target",
                     "riscv%d-linux" % xlen, "-o", str(exe), "-L" + str(work),
                     "-lshared"] + flags)
    if code:
        return ["mettle -lshared failed: " + " ".join(out.split())[:400]]
    elf = Elf(exe)
    problems = check_program(elf, LOADERS[label])
    if not lld:
        return problems
    theirs = work / "app-lld"
    code, out = run([lld, "-o", str(theirs), str(exe.with_suffix(".o")),
                     str(work / "libshared.so"), "-z", "now", "-e", "_start",
                     "--dynamic-linker", LOADERS[label]])
    if code:
        return problems + ["ld.lld failed on the program: " + out[:300]]
    a = program_facts(elf)
    b = program_facts(Elf(theirs))
    for key in a:
        if a[key] != b[key]:
            problems.append("program %s differ from ld.lld: %s against %s" %
                            (key, a[key], b[key]))
    return problems


def refused_libc(work, clang, lld):
    target = TARGETS[0]
    objs = []
    for name in ("fakec", "needs_c"):
        out = work / (name + ".o")
        code, text = run([clang, "--target=" + target[2],
                          "-march=" + target[3], "-mabi=" + target[4], "-O2",
                          "-fPIC", "-c", str(DIR / (name + ".c")), "-o",
                          str(out)])
        if code:
            return ["clang failed: " + text[:200]]
        objs.append(out)
    fake = work / "libc.so.6"
    needs = work / "libneedsc.so"
    if run([lld, "-shared", "-soname", "libc.so.6", "-o", str(fake),
            str(objs[0])])[0] or \
            run([lld, "-shared", "-o", str(needs), str(objs[1]),
                 str(fake)])[0]:
        return ["ld.lld could not build the libc stand-in"]
    code, out = run([str(METTLE), "--build", "--quiet",
                     str(DIR / "main.mettle"), "--target", "riscv64-linux",
                     "-o", str(work / "app-c"), "--link-arg", str(needs)])
    text = " ".join(out.split())
    if code == 0 or "needs 'libc.so.6'" not in text:
        return ["a library that needs libc.so.6 was not refused: " +
                text[:300]]
    return []


def refused(work):
    problems = []
    code, out = run([str(METTLE), "--build", "--shared", "--quiet",
                     str(DIR / "import_data.mettle"), "--target",
                     "riscv64-linux", "-o", str(work / "libbad.so")])
    text = " ".join(out.split())
    if code == 0 or "against 'host_value'" not in text or \
            "call a function of that module" not in text:
        problems.append("import_data.mettle was not refused by name: " +
                        text[:300])
    code, out = run([str(METTLE), "--build", "--quiet",
                     str(DIR / "import_var.mettle"), "--target",
                     "riscv64-linux", "-o", str(work / "app-var"),
                     "-L" + str(work / "rv64-lp64"), "-lshared"])
    text = " ".join(out.split())
    if code == 0 or "against 'lib_total'" not in text or \
            "copy relocation" not in text or \
            "call a library function that reads or writes it" not in text:
        problems.append("import_var.mettle was not refused by name: " +
                        text[:300])
    code, out = run([str(METTLE), "--build", "--quiet",
                     str(DIR / "import_fn.mettle"), "--target",
                     "riscv64-linux", "-o", str(work / "app-fn"),
                     "-L" + str(work / "rv64-lp64"), "-lshared"])
    text = " ".join(out.split())
    if code == 0 or "against 'lib_add'" not in text or \
            "have the library return the pointer" not in text:
        problems.append("import_fn.mettle was not refused by name: " +
                        text[:300])
    return problems


def refused_c(work, clang):
    problems = []
    target = TARGETS[0]
    for name, flags, want in (
            ("tls", ["-ftls-model=local-exec"],
             ["holds no thread-local storage",
              "link the object with the thread-local into the program"]),
            ("ctor", [], ["section '.init_array' lists constructors",
                          "call it from main instead"])):
        obj = work / (name + ".o")
        problem = c_object(clang, target, name, obj, True)
        if not problem and flags:
            code, text = run([clang, "--target=" + target[2],
                              "-march=" + target[3], "-mabi=" + target[4],
                              "-O2", "-fPIC", "-c", str(DIR / (name + ".c")),
                              "-o", str(obj)] + flags)
            problem = "clang failed: " + text[:200] if code else None
        if problem:
            problems.append(problem)
            continue
        code, out = run([str(METTLE), "--build", "--shared", "--quiet",
                         str(DIR / "run_base_lib.mettle"), "--target",
                         "riscv64-linux", "-o", str(work / ("lib%s.so" %
                                                            name)),
                         "--link-arg", str(obj)])
        text = " ".join(out.split())
        if code == 0 or any(w not in text for w in want):
            problems.append("a library with %s.c was not refused as it "
                            "should be: %s" % (name, text[:300]))
    return problems


RUNS = [
    ("main", [("shared", "lib", ["helper"], [])]),
    ("run_calls", [("calls", "run_calls_lib", [], [])]),
    ("run_float", [("float", "run_float_lib", [], [])]),
    ("run_data", [("data", "run_data_lib", ["run_data"], [])]),
    ("run_chain", [("base", "run_base_lib", [], []),
                   ("chain", "run_chain_lib", [], ["base"])]),
]


def user_qemu(xlen):
    name = os.environ.get("METTLE_RISCV%d_USER_QEMU" % xlen, "")
    home = os.path.expanduser("~/.local/opt/qemu-user/bin/qemu-riscv%d" %
                              xlen)
    return which(name, home, "qemu-riscv%d" % xlen)


def glibc_root(target):
    label, xlen = target[0], target[1]
    for root in (os.environ.get("METTLE_RISCV_GLIBC", ""),
                 "/usr/riscv%d-linux-gnu" % xlen):
        if root and os.path.exists(root + LOADERS[label]):
            return root
    return None


def run_under(qemu, prefix, exe, env):
    try:
        done = subprocess.run([qemu, "-L", str(prefix), str(exe)],
                              capture_output=True, text=True, timeout=120,
                              env=env)
        return done.returncode, done.stdout + done.stderr
    except (OSError, subprocess.TimeoutExpired) as error:
        return 127, str(error)


def c_object(clang, target, source, out, pic):
    label, xlen, triple, march, mabi, flags = target
    command = [clang, "-O2", "-c", str(DIR / (source + ".c")), "-o",
               str(out)]
    if triple:
        command += ["--target=" + triple, "-march=" + march, "-mabi=" + mabi]
    command.append("-fPIC" if pic else "-fno-pic")
    code, text = run(command)
    return None if code == 0 else "clang failed on %s: %s" % (source,
                                                             text[:300])


def mettle_flags(target):
    label, xlen, triple, march, mabi, flags = target
    return ["--target", "riscv%d-linux" % xlen] + flags if triple else []


def one_file(prog, libs, out):
    texts = [(DIR / (prog + ".mettle")).read_text()]
    texts += [(DIR / (lib[1] + ".mettle")).read_text() for lib in libs]
    defined = set()
    for t in texts:
        defined |= set(re.findall(r"^(?:export )?fn (\w+)\(", t, re.M))
        defined |= set(re.findall(r"^export var (\w+):", t, re.M))
    pattern = re.compile(r"^extern (?:fn|var) (\w+)[^;]*;\n", re.M | re.S)
    joined = "\n".join(pattern.sub(
        lambda m: "" if m.group(1) in defined else m.group(0), t)
        for t in texts)
    out.write_text(joined)


def static_output(target, work, clang, prog, libs, qemu):
    source = work / (prog + "-static.mettle")
    one_file(prog, libs, source)
    exe = work / (prog + "-static")
    command = [str(METTLE), "--build", "--quiet", str(source), "-o",
               str(exe)] + mettle_flags(target)
    for lib in libs:
        for c in lib[2]:
            obj = work / (c + "-c-static.o")
            problem = c_object(clang, target, c, obj, False)
            if problem:
                return None, problem
            command += ["--link-arg", str(obj)]
    code, out = run(command)
    if code:
        return None, "the static build of %s failed: %s" % (
            prog, " ".join(out.split())[:300])
    code, out = run(([qemu] if qemu else []) + [str(exe)])
    if code:
        return None, "the static %s exits %d" % (prog, code)
    return out, None


def loader_names(xlen):
    return [name[5:] for label, name in LOADERS.items()
            if label.startswith("rv%d" % xlen)] + \
        (["ld-linux-riscv32-ilp32d.so.1"] if xlen == 32 else [])


def build_loader(target, root):
    label, xlen, triple, march, mabi, flags = target
    lib = root / "lib"
    lib.mkdir(parents=True, exist_ok=True)
    exe = root / "loader"
    code, out = run([str(METTLE), "--build", "--quiet",
                     str(DIR / "loader.mettle"), "--target",
                     "riscv%d-linux" % xlen, "--pie", "-o", str(exe)])
    if code:
        return "the loader did not build: " + " ".join(out.split())[:300]
    for name in loader_names(xlen):
        shutil.copyfile(exe, lib / name)
        os.chmod(lib / name, 0o755)
    return None


def dynamic_run(target, work, clang, qemu, glibc):
    label, xlen, triple, march, mabi, flags = target
    root = work / "root"
    problem = build_loader(target, root)
    if problem:
        return [problem], 0, 0
    problems = []
    ran = 0
    under_glibc = 0
    host = (label, 64, None, None, None, [])
    for prog, libs in RUNS:
        bad = None
        for soname, source, cs, needs in libs:
            command = [str(METTLE), "--build", "--shared", "--quiet",
                       str(DIR / (source + ".mettle")), "-o",
                       str(root / "lib" / ("lib%s.so" % soname))] + \
                mettle_flags(target)
            for c in cs:
                obj = work / (c + ".o")
                bad = bad or c_object(clang, target, c, obj, True)
                command += ["--link-arg", str(obj)]
            for need in needs:
                command += ["-L" + str(root / "lib"), "-l" + need]
            code, out = run(command)
            if code and not bad:
                bad = "the library %s did not build: %s" % (
                    source, " ".join(out.split())[:300])
        exe = work / prog
        command = [str(METTLE), "--build", "--quiet",
                   str(DIR / (prog + ".mettle")), "-o", str(exe),
                   "-L" + str(root / "lib"), "-l" + libs[-1][0]] + \
            mettle_flags(target)
        code, out = run(command)
        if code and not bad:
            bad = "%s did not build: %s" % (prog,
                                            " ".join(out.split())[:300])
        want, why = static_output(target, work, clang, prog, libs, qemu)
        bad = bad or why
        if bad:
            problems.append(bad)
            continue
        native, why = static_output(host, work, "clang", prog, libs, None)
        if why or native != want:
            problems.append("%s linked statically prints %r on RISC-V and "
                            "%r on x86-64%s" % (prog, want, native,
                                                " (%s)" % why if why else ""))
        for hash_table in ("gnu", "sysv"):
            env = dict(os.environ, METTLE_LOADER_HASH=hash_table)
            code, out = run_under(qemu, root, exe, env)
            if code or out != want:
                problems.append("%s through the loader (%s hash) exits %d "
                                "and prints %r; linked statically it "
                                "prints %r" % (prog, hash_table, code,
                                               out[:300], want))
            else:
                ran += 1
        if glibc:
            env = dict(os.environ, LD_LIBRARY_PATH=str(root / "lib"))
            code, out = run_under(qemu, glibc, exe, env)
            if code or out != want:
                problems.append("%s under the glibc ld.so in %s exits %d "
                                "and prints %r; linked statically it "
                                "prints %r" % (prog, glibc, code, out[:300],
                                               want))
            else:
                under_glibc += 1
    return problems, ran, under_glibc


def main():
    argparse.ArgumentParser(
        description=USAGE,
        formatter_class=argparse.RawDescriptionHelpFormatter).parse_args()
    if not METTLE.exists():
        print("SKIPPED: bin/mettle is not built")
        return 0
    clang = which(os.environ.get("METTLE_RISCV_CLANG", ""), "clang")
    if not clang or "riscv64" not in run([clang, "-print-targets"])[1]:
        print("SKIPPED: no clang with the RISC-V targets")
        return 0
    lld = which(os.environ.get("METTLE_RISCV_LLD", ""), "ld.lld",
                "ld.lld-20", "ld.lld-19")
    if not lld:
        print("note: no ld.lld; the comparison and the program link are "
              "skipped")
    failures = 0
    with tempfile.TemporaryDirectory() as root:
        for target in TARGETS:
            work = pathlib.Path(root) / target[0].replace(" ", "-")
            work.mkdir()
            problems = one(target, work, clang, lld)
            if not problems:
                problems = program(target, work, lld)
            for p in problems:
                print("FAIL %s: %s" % (target[0], p))
            if not problems:
                print("ok %s%s" % (target[0], " (and agrees with ld.lld)"
                                   if lld else ""))
            failures += bool(problems)
            qemu = user_qemu(target[1])
            if not qemu:
                print("not run %s: no qemu-riscv%d, so the programs did not "
                      "run" % (target[0], target[1]))
                continue
            glibc = glibc_root(target)
            problems, ran, under_glibc = dynamic_run(target, work, clang,
                                                     qemu, glibc)
            for p in problems:
                print("FAIL %s: %s" % (target[0], p))
            if not problems:
                print("ran %s: %d programs with each hash table through "
                      "the test loader under %s, each printing what it "
                      "prints linked statically and on x86-64" % (
                          target[0], ran // 2, os.path.basename(qemu)))
                if glibc:
                    print("ran %s: %d programs under the glibc ld.so in %s"
                          % (target[0], under_glibc, glibc))
                else:
                    print("not run %s under glibc: no %s in "
                          "$METTLE_RISCV_GLIBC or /usr/riscv%d-linux-gnu" % (
                              target[0], LOADERS[target[0]], target[1]))
            failures += bool(problems)
        extra = refused(pathlib.Path(root)) + \
            refused_c(pathlib.Path(root), clang)
        if lld:
            extra += refused_libc(pathlib.Path(root), clang, lld)
        for p in extra:
            print("FAIL " + p)
            failures += 1
        if not extra:
            print("refused as expected: a variable imported by a library, a "
                  "variable imported by a program, a library function's "
                  "address taken by a program, thread-local storage and "
                  "constructors in a library%s" %
                  (", a library that needs libc.so.6" if lld else ""))
    print("PASS" if not failures else "FAIL")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
