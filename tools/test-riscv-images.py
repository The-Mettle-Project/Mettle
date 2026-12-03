#!/usr/bin/env python3
USAGE = """Stages 4, 6, 7 and 8 of tools/test-riscv.sh: compiled programs on QEMU.

    python3 tools/test-riscv-images.py --work DIR

The gate's stages that compile a program for RISC-V and boot the image
(the fixtures and the console programs held to x86-64, the standalone
programs and the board programs held to their .expect files) are run here,
with the same lists, the same switches, the same QEMU command lines and the
same lines of output as the gate's own description of them gives; see the
comment at the top of tools/test-riscv.sh. A line of
tests/riscv_boards.txt with a fifth field `elf` also writes the ELF file
(`--emit-elf`) and boots that instead, loaded by QEMU's `-kernel`, so the
ELF file is held to the same output and status as the flat image. What
differs is how the work is done:

- every compile and boot of every configuration goes into one pool of
  $METTLE_TEST_JOBS workers (evidence.jobs()), where the gate used to run
  them one at a time;
- every boot goes through tools/fuzz/riscv_emulate.py, so an image QEMU has
  already run (the same bytes, the same command, the same QEMU) is not
  booted again;
- a run that passes is recorded (tools/fuzz/evidence.py) under a hash of
  the compiler and its standard library, every file under tests/ and
 the test code, the emulators', the shims' and the host's
  bytes, the configuration and the native result; a later run with the
  same hash skips it and says so on its stage's line;
- the native x86-64 result of each program and mode is recorded under the
  compiler, tests/ and the program, so it is built once per compiler.

The boot shims are written to DIR/shim32.bin and DIR/shim64.bin for the
gate's later stages. Exit status: 0 every run passed, 1 one failed, 64
nothing failed but an emulator was missing.
"""
import argparse
import collections
import concurrent.futures
import os
import pathlib
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools" / "fuzz"))
import evidence
import riscv_emulate as emulate

BASE = "0x80000000"
PROGRAM_BASE = "0x80100000"
STACK_TOP = "0x88000000"
METTLE = str(ROOT / "bin" / "mettle")

TIMES = collections.Counter()
TIMES_LOCK = threading.Lock()


def timed(name, started):
    with TIMES_LOCK:
        TIMES[name] += time.time() - started


def riscv_qemu(xlen):
    name = (os.environ.get(f"METTLE_RISCV{xlen}_QEMU")
            or f"qemu-system-riscv{xlen}")
    return shutil.which(name) and name or ""


def isa_flag(xlen, isa):
    return {"im": ["--isa", f"rv{xlen}im"], "e": ["--isa", f"rv{xlen}emc"],
            "i": ["--isa", f"rv{xlen}ic"],
            "f": ["--isa", f"rv{xlen}imafc"],
            "d": ["--isa", f"rv{xlen}imafdc"]}.get(isa or "", [])


def isa_cpu(xlen, isa):
    return {"im": f"rv{xlen}i,m=on,zicsr=on,zifencei=on",
            "i": f"rv{xlen}i,c=on,zicsr=on,zifencei=on",
            "e": f"rv{xlen}i,e=on,i=off,m=on,c=on,zicsr=on,zifencei=on",
            "f": f"rv{xlen}i,m=on,a=on,f=on,c=on,zicsr=on,zifencei=on",
            "d": f"rv{xlen}i,m=on,a=on,f=on,d=on,c=on,zicsr=on,zifencei=on",
            }.get(isa or "", f"rv{xlen}i,m=on,c=on,zicsr=on,zifencei=on")


def mode_flags(mode):
    if mode == "release":
        return ["--release"]
    if mode in ("size", "speed"):
        return ["--release", "--objective", mode]
    if mode == "safe":
        return ["--safe"]
    if mode == "safe-release":
        return ["--release", "--safe"]
    return []


NO_VERIFY = set()
FAULTS = set()


def fault_flags(source):
    return ["--allow-faults"] if source in FAULTS else []


def verify_flags(source):
    return (["--no-verify"] if source in NO_VERIFY else []) + fault_flags(source)


def lowering_env(lowering):
    env = dict(os.environ)
    for name in ("METTLE_RISCV_CHECK", "METTLE_RISCV_BASELINE",
                 "METTLE_RISCV_NO_HOMES"):
        env.pop(name, None)
    if lowering in ("opt", "graph"):
        env["METTLE_RISCV_CHECK"] = "1"
    if lowering == "graph":
        env["METTLE_RISCV_SKIP"] = "classic"
    elif "METTLE_RISCV_SKIP" in env and lowering != "graph":
        env.pop("METTLE_RISCV_SKIP")
    if lowering in ("baseline", "slots"):
        env["METTLE_RISCV_BASELINE"] = "1"
    if lowering == "slots":
        env["METTLE_RISCV_NO_HOMES"] = "1"
    return env


def env_text(env):
    return "\n".join(f"{k}={env[k]}" for k in sorted(env)
                     if k.startswith("METTLE_") and not
                     k.startswith("METTLE_TEST_"))


def list_lines(path):
    out = []
    for line in (ROOT / path).read_text().splitlines():
        fields = line.split()
        if not fields or fields[0].startswith("#"):
            continue
        out.append(fields)
    return out


def first_line(text, words):
    for line in text.splitlines():
        if any(w in line for w in words):
            return line
    return None


def head(data, n):
    return data[:n].decode("utf-8", "replace")


CRASH_REPORT = re.compile(rb"^(  --> .*|Stack trace:|  #\d+ .* at .* \(0x[0-9A-F]+\))\r?\n",
                          re.M)


def without_report(out):
    return CRASH_REPORT.sub(b"", out)


def indent(text, n=None):
    lines = text.splitlines()
    if n is not None:
        lines = lines[:n]
    return "".join("    " + line + "\n" for line in lines)


def diff_text(want, got, n=8):
    a = want.decode("utf-8", "replace").splitlines()
    b = got.decode("utf-8", "replace").splitlines()
    out = []
    for i in range(max(len(a), len(b))):
        x = a[i] if i < len(a) else None
        y = b[i] if i < len(b) else None
        if x != y:
            if x is not None:
                out.append(f"< {x}")
            if y is not None:
                out.append(f"> {y}")
        if len(out) >= n:
            break
    return indent("\n".join(out), n)


class Native:

    def __init__(self, work, fixed):
        self.work = work
        self.fixed = fixed
        self.lock = threading.Lock()
        self.cells = {}

    def get(self, source, mode):
        nflags = ([] if mode == "debug" else ["--release"]) + fault_flags(source)
        cell_key = (source, tuple(nflags))
        with self.lock:
            cell = self.cells.setdefault(cell_key, [threading.Lock(), None])
        with cell[0]:
            if cell[1] is None:
                cell[1] = self.compute(source, nflags)
            return cell[1]

    def compute(self, source, nflags):
        ins = evidence.Inputs("gate native")
        for name, value in self.fixed:
            ins.text(name, value)
        key = ins.text("program", source).text("flags", nflags).key()
        entry = evidence.lookup(key)
        if entry is not None and isinstance(entry.get("data"), list):
            return entry["data"][0], bytes.fromhex(entry["data"][1]), ""
        started = time.time()
        d = pathlib.Path(tempfile.mkdtemp(dir=self.work, prefix="native-"))
        try:
            exe = d / "native"
            rc, out, err = emulate.run(
                [METTLE, "--build", "--no-verify"] + nflags + [source, "-o",
                 str(exe)], 300,
                cwd=ROOT, env=lowering_env("opt"))
            if rc != 0 or not exe.exists():
                return None, b"", (out + err).decode("utf-8", "replace")
            try:
                p = subprocess.run([str(exe)], stdin=subprocess.DEVNULL,
                                   stdout=subprocess.PIPE,
                                   stderr=subprocess.DEVNULL, timeout=300)
            except subprocess.TimeoutExpired:
                return None, b"", "the native program ran for 300 s"
            status = p.returncode if p.returncode >= 0 else 128 - p.returncode
            evidence.record(key, "gate native " + source,
                            [status, p.stdout.hex()])
            return status, p.stdout, ""
        finally:
            shutil.rmtree(d, ignore_errors=True)
            timed("native build and run", started)


class Gate:
    def __init__(self, work):
        self.work = pathlib.Path(work)
        self.fixed = []
        self.native = None
        self.shims = {}
        self.expected = {}
        self.recorded = []

    def setup(self):
        self.fixed = [
            ("compiler", evidence.GROUPS["compiler"]()),
            ("tests", evidence.GROUPS["tests"]()),
            ("tools", evidence.GROUPS["tools"]()),
            ("host", evidence.GROUPS["host"]()),
            ("emulators", evidence.GROUPS["emulators"]())]
        self.native = Native(self.work, self.fixed)
        for line in (ROOT / "tests" / "arm64" / "expected.txt").read_text(
                ).splitlines():
            fields = line.split()
            if len(fields) >= 2:
                self.expected[fields[0]] = fields[1]

    def build_shims(self):
        cc = shutil.which("gcc") or shutil.which("clang")
        tool = self.work / "riscv_boot_shim"
        rc, out, err = emulate.run(
            [cc, "-std=c99", "-Wall", "-Wextra", "-Werror", "-g", "-O0",
             "-Isrc", "-Iinclude", "tests/riscv_boot_shim.c",
             "bin/libmtlc.a", "-lm", "-o", str(tool)], 300, cwd=ROOT)
        if rc != 0:
            return (out + err).decode("utf-8", "replace")
        for xlen in (32, 64):
            shim = self.work / f"shim{xlen}.bin"
            rc, out, err = emulate.run([str(tool), str(xlen), PROGRAM_BASE,
                                        STACK_TOP, str(shim)], 60)
            if rc != 0:
                return (out + err).decode("utf-8", "replace")
            self.shims[xlen] = shim
        self.fixed.append(("shims", repr([evidence.file_digest(self.shims[x])
                                          for x in (32, 64)])))
        return ""

    def key(self, job):
        ins = evidence.Inputs("gate image run")
        for name, value in self.fixed:
            ins.text(name, value)
        ins.text("job", repr(job))
        return ins

    def compile(self, args, env, image):
        started = time.time()
        rc, out, err = emulate.run([METTLE] + args, 300, cwd=ROOT, env=env)
        timed("compile", started)
        text = (out + err).decode("utf-8", "replace")
        ok = rc == 0 and image.exists() and image.stat().st_size > 0
        return ok, text

    def boot(self, args, files, timeout, stdin=None):
        started = time.time()
        status, out = emulate.run_cached(args, files, timeout, stdin)
        timed("boot", started)
        return (124 if status is None else status), out


    def run_job(self, job):
        kind = job[0]
        d = pathlib.Path(tempfile.mkdtemp(dir=self.work, prefix="job-"))
        try:
            return getattr(self, "job_" + kind)(job, d)
        finally:
            shutil.rmtree(d, ignore_errors=True)

    def recorded_or(self, ins, compute):
        key = ins.key()
        entry = evidence.lookup(key)
        if entry is not None:
            return True, "", evidence.reason(entry)
        passed, text = compute()
        if passed:
            evidence.record(key, "gate image run")
        return passed, text, None

    def job_fixtures(self, job, d):
        _, tag, xlen, lowering, isa, mode, source = job
        name = pathlib.Path(source).stem
        want, want_out, why = self.native.get(source, mode)
        if want is None:
            return False, (f"[{tag}] FAIL {name} ({mode}): the native build "
                           f"failed\n" + indent(why, 5)), None
        expect = self.expected.get(name)
        if expect is not None and int(expect) != want:
            return False, (f"[{tag}] FAIL {name} ({mode}): x86-64 returned "
                           f"{want}, expected.txt says {expect}\n"), None
        ins = self.key(job).text("want", want)

        def compute():
            image = d / "prog.bin"
            ok, text = self.compile(
                mode_flags(mode) + verify_flags(source)
                + [source, "--target", f"riscv{xlen}-none"]
                + isa_flag(xlen, isa) + ["--image-base", PROGRAM_BASE,
                                         "--emit-flat", str(image)],
                lowering_env(lowering), image)
            if not ok:
                return False, (f"[{tag}] FAIL {name} ({mode}): "
                               f"{first_line(text, ['Error']) or 'no image written'}\n")
            got, out = self.boot(
                [riscv_qemu(xlen), "-M", "virt", "-cpu", isa_cpu(xlen, isa),
                 "-bios", "none", "-display", "none", "-monitor", "none",
                 "-serial", "stdio", "-device",
                 f"loader,file={self.shims[xlen]},addr={BASE},force-raw=on",
                 "-device",
                 f"loader,file={image},addr={PROGRAM_BASE},force-raw=on"],
                [self.shims[xlen], image], 30)
            if got != want:
                return False, (f"[{tag}] FAIL {name} ({mode}): RV{xlen} "
                               f"returned {got}, x86-64 returned {want} "
                               + head(out, 60).replace("\n", " ") + "\n")
            return True, ""
        return self.recorded_or(ins, compute)

    def job_console(self, job, d):
        _, tag, xlen, lowering, isa, mode, source = job
        name = pathlib.Path(source).stem
        want, want_out, why = self.native.get(source, mode)
        if want is None:
            return False, (f"[{tag}] FAIL {name} ({mode}): the native build "
                           f"failed\n" + indent(why, 5)), None
        ins = self.key(job).text("want", f"{want}\0{want_out.hex()}")

        def compute():
            image = d / "prog.bin"
            ok, text = self.compile(
                mode_flags(mode) + [source, "--target", f"riscv{xlen}-none"]
                + isa_flag(xlen, isa) + ["--board", "qemu-virt",
                                         "--image-base", PROGRAM_BASE,
                                         "--emit-flat", str(image)],
                lowering_env(lowering), image)
            if not ok:
                return False, (f"[{tag}] FAIL {name} ({mode}): "
                               f"{first_line(text, ['Error', 'error']) or 'no image written'}\n")
            got, out = self.boot(
                [riscv_qemu(xlen), "-M", "virt", "-cpu", isa_cpu(xlen, isa),
                 "-bios", "none", "-display", "none", "-monitor", "none",
                 "-serial", "stdio", "-device",
                 f"loader,file={self.shims[xlen]},addr={BASE},force-raw=on",
                 "-device",
                 f"loader,file={image},addr={PROGRAM_BASE},force-raw=on"],
                [self.shims[xlen], image], 60)
            if got != want:
                return False, (f"[{tag}] FAIL {name} ({mode}): RV{xlen} "
                               f"returned {got}, x86-64 returned {want}\n"
                               + indent(head(out, 200)))
            if out != want_out:
                return False, (f"[{tag}] FAIL {name} ({mode}): output differs "
                               f"(< x86-64, > RV{xlen})\n"
                               + diff_text(want_out, out))
            return True, ""
        return self.recorded_or(ins, compute)

    def job_standalone(self, job, d):
        _, tag, xlen, lowering, isa, mode, source, want, needs = job
        name = pathlib.Path(source).stem
        expect = ROOT / pathlib.Path(source).parent / f"{name}.expect"
        if not expect.is_file():
            return False, f"[{tag}] FAIL {name}: {expect.relative_to(ROOT)} is missing\n", None
        use = needs or isa

        def compute():
            image = d / "alone.bin"
            ok, text = self.compile(
                mode_flags(mode) + [source, "--target", f"riscv{xlen}-none"]
                + isa_flag(xlen, use) + ["--board", "qemu-virt",
                                         "--image-base", BASE,
                                         "--emit-flat", str(image)],
                lowering_env(lowering), image)
            if not ok:
                return False, (f"[{tag}] FAIL {name} ({mode}): "
                               f"{first_line(text, ['Error', 'error']) or 'no image written'}\n")
            got, out = self.boot(
                [riscv_qemu(xlen), "-M", "virt", "-cpu", isa_cpu(xlen, use),
                 "-bios", "none", "-display", "none", "-monitor", "none",
                 "-serial", "stdio", "-device",
                 f"loader,file={image},addr={BASE},force-raw=on"],
                [image], 60)
            if got != want:
                return False, (f"[{tag}] FAIL {name} ({mode}): ended with "
                               f"status {got}, expected {want}\n"
                               + indent(head(out, 200)))
            wanted = expect.read_bytes()
            if mode in ("debug", "safe"):
                out = without_report(out)
            if out != wanted:
                return False, (f"[{tag}] FAIL {name} ({mode}): output differs "
                               f"(< expected, > RV{xlen})\n"
                               + diff_text(wanted, out))
            return True, ""
        return self.recorded_or(self.key(job), compute)

    def job_boards(self, job, d):
        _, tag, xlen, lowering, isa, mode, source, board, want, boot = job
        name = pathlib.Path(source).stem
        folder = ROOT / pathlib.Path(source).parent
        names = [f"{name}.{board}.expect", f"{name}.expect"]
        if mode in ("safe", "safe-release"):
            names = [f"{name}.safe{xlen}.expect", f"{name}.safe.expect"] + names
        expect = next((folder / n for n in names if (folder / n).is_file()),
                      folder / f"{name}.expect")
        if not expect.is_file():
            return False, f"[{tag}] FAIL {name}: {expect.relative_to(ROOT)} is missing\n", None
        given = folder / f"{name}.input"
        given = given if given.is_file() else None

        def compute():
            image = d / "board.bin"
            elf = d / "board.elf"
            ok, text = self.compile(
                mode_flags(mode) + fault_flags(source)
                + [source, "--target", f"riscv{xlen}-none"]
                + isa_flag(xlen, isa) + ["--board", board, "--emit-flat",
                                         str(image)]
                + (["--emit-elf", str(elf)] if boot == "elf" else []),
                lowering_env(lowering), image)
            if ok and boot == "elf":
                ok, image = elf.is_file(), elf
            where = (f"{name} on {board} rv{xlen} ({mode}"
                     + (", ELF)" if boot == "elf" else ")"))
            if not ok:
                return False, (f"[{tag}] FAIL {where}: "
                               f"{first_line(text, ['Error', 'error']) or 'no image written'}\n")
            got, out = (self.boot_elf(board, xlen, image, isa, given)
                        if boot == "elf" else
                        self.boot_board(board, xlen, image, isa, given, d))
            if got != want:
                return False, (f"[{tag}] FAIL {where}: ended with status "
                               f"{got}, expected {want}\n"
                               + indent(head(out, 200)))
            wanted = expect.read_bytes()
            if mode in ("debug", "safe"):
                out = without_report(out)
            if out != wanted:
                return False, (f"[{tag}] FAIL {where}: output differs "
                               f"(< expected, > QEMU)\n"
                               + diff_text(wanted, out))
            return True, ""
        return self.recorded_or(self.key(job), compute)

    def boot_elf(self, board, xlen, elf, isa, given):
        qemu = riscv_qemu(xlen)
        machine = (["-M", "virt", "-cpu", isa_cpu(xlen, isa), "-bios", "none"]
                   if board == "qemu-virt" else
                   ["-M", "sifive_e", "-cpu", "sifive-e31"
                    + (",c=off" if isa == "im" else ""),
                    "-semihosting-config", "enable=on,target=native"])
        return self.boot(
            [qemu] + machine + ["-display", "none", "-monitor", "none",
                                "-serial", "stdio", "-kernel", str(elf)],
            [elf], 60, given)

    def boot_board(self, board, xlen, image, isa, given, d):
        qemu = riscv_qemu(xlen)
        if board == "qemu-virt":
            return self.boot(
                [qemu, "-M", "virt", "-cpu", isa_cpu(xlen, isa), "-bios",
                 "none", "-display", "none", "-monitor", "none", "-serial",
                 "stdio", "-device",
                 f"loader,file={image},addr={BASE},force-raw=on"],
                [image], 60, given)
        if board == "sifive-e":
            data = image.read_bytes()
            pieces, loaders = [], []
            for n, at in enumerate(range(0, len(data), 16384)):
                piece = d / f"piece.{n:03d}"
                piece.write_bytes(data[at:at + 16384])
                pieces.append(piece)
                loaders += ["-device", f"loader,file={piece},addr="
                            f"{hex(0x20400000 + at)},force-raw=on"]
            cpu = "sifive-e31" + (",c=off" if isa == "im" else "")
            return self.boot(
                [qemu, "-M", "sifive_e", "-cpu", cpu, "-display", "none",
                 "-monitor", "none", "-serial", "stdio",
                 "-semihosting-config", "enable=on,target=native"] + loaders,
                pieces, 60, given)
        return 125, b""


def riscv_widths():
    text = subprocess.run([METTLE, "--help"], capture_output=True,
                          text=True, errors="replace")
    help_text = text.stdout + text.stderr
    return [x for x in (64, 32) if f"riscv{x}-none" in help_text]


def plan(widths):
    tags = []
    listed = list_lines("tests/riscv_fixtures.txt")
    fixtures = [f[0] for f in listed]
    NO_VERIFY.update(f[0] for f in listed if "noverify" in f[1:])
    FAULTS.update(f[0] for f in list_lines("tests/riscv_faults.txt"))
    console = [f[0] for f in list_lines("tests/riscv_console.txt")]
    standalone = list_lines("tests/riscv_standalone.txt")
    boards = list_lines("tests/riscv_boards.txt")
    checks = list_lines("tests/riscv_checks.txt")

    def runs(kind, xlen, lowering, isa, modes, otag=""):
        tag = f"{kind}:rv{xlen}:{lowering}" + (f":{isa}" if isa else "") + otag
        sources = fixtures if kind == "fixtures" else console
        jobs = [(kind, tag, xlen, lowering, isa, mode, s)
                for s in sources for mode in modes]
        tags.append((tag, kind, xlen, jobs))

    for kind in ("fixtures", "console"):
        for xlen in widths:
            for lowering in (("opt", "graph", "baseline", "slots")
                             if kind == "fixtures"
                             else ("opt", "graph", "baseline")):
                runs(kind, xlen, lowering, "", ("debug", "release"))
            runs(kind, xlen, "opt", "im", ("debug", "release"))
            runs(kind, xlen, "opt", "", ("size", "speed"), ":objectives")
            if xlen == 32:
                for lowering in ("opt", "baseline"):
                    runs(kind, 32, lowering, "e", ("debug", "release"))
            elif kind == "fixtures":
                runs(kind, xlen, "opt", "e", ("debug", "release"))
            for isa in ("f", "d"):
                for lowering in ("opt", "baseline"):
                    runs(kind, xlen, lowering, isa, ("debug", "release"))
    for xlen in widths:
        for lowering, isa in (("opt", ""), ("graph", ""), ("baseline", ""),
                              ("opt", "im")):
            tag = f"standalone:rv{xlen}:{lowering}" + (f":{isa}" if isa
                                                      else "")
            jobs = []
            for fields in standalone:
                source, want = fields[0], int(fields[1])
                widths_field = fields[2] if len(fields) > 2 else "32,64"
                needs = fields[3] if len(fields) > 3 else ""
                if str(xlen) not in widths_field.split(","):
                    continue
                if needs and isa:
                    continue
                for mode in ("debug", "release"):
                    jobs.append(("standalone", tag, xlen, lowering, isa, mode,
                                 source, want, needs))
            tags.append((tag, "standalone", xlen, jobs))
    for lowering, isa in (("opt", ""), ("graph", ""), ("baseline", ""),
                          ("opt", "im"), ("opt", "d"), ("baseline", "d")):
        tag = f"boards:{lowering}" + (f":{isa}" if isa else "")
        jobs = []
        for fields in boards:
            source, board, xlen, want = fields[:4]
            boot = fields[4] if len(fields) > 4 else "flat"
            if isa == "d" and board != "qemu-virt":
                continue
            for mode in ("debug", "release"):
                jobs.append(("boards", tag, int(xlen), lowering, isa, mode,
                             source, board, int(want), boot))
        tags.append((tag, "boards", None, jobs))
    for lowering in ("opt", "graph", "baseline"):
        tag = f"checks:{lowering}"
        jobs = [("boards", tag, int(xlen), lowering, "", mode, source, board,
                 int(want), "flat")
                for source, board, xlen, want in (f[:4] for f in checks)
                for mode in ("debug", "safe", "safe-release")]
        tags.append((tag, "boards", None, jobs))
    return tags


SUMMARY = {
    "fixtures": "runs return what x86-64 returns",
    "console": "runs print and return what x86-64 does",
    "standalone": "runs boot unaided and print what is expected",
    "boards": "runs boot on their board and print what is expected",
}


def main():
    ap = argparse.ArgumentParser(description=USAGE.splitlines()[0])
    ap.add_argument("--work", required=True)
    ap.add_argument("--jobs", type=int, default=evidence.jobs())
    ap.add_argument("--only", default="",
                    help="run only the tags that contain this")
    args = ap.parse_args()
    gate = Gate(args.work)
    gate.work.mkdir(parents=True, exist_ok=True)
    gate.setup()
    host_ok = platform.machine() == "x86_64"
    failed = skipped = False
    why = gate.build_shims()
    if why:
        print("[fixtures] FAIL the boot shim did not build")
        print(indent(why), end="")
        return 1
    widths = riscv_widths()
    tags = [t for t in plan(widths) if args.only in t[0]]
    runnable, skips = [], {}
    for tag, kind, xlen, jobs in tags:
        if kind in ("fixtures", "console") and not (riscv_qemu(xlen)
                                                    and host_ok):
            skips[tag] = (f"[{tag}] SKIP no qemu-system-riscv{xlen} found"
                          if kind == "fixtures" else
                          f"[{tag}] SKIP needs qemu-system-riscv{xlen}, an "
                          "x86-64 host and the shim")
            continue
        if kind == "standalone" and not riscv_qemu(xlen):
            skips[tag] = f"[{tag}] SKIP no qemu-system-riscv{xlen} found"
            continue
        for job in jobs:
            if kind == "boards" and not riscv_qemu(job[2]):
                skips[tag] = f"[{tag}] SKIP no qemu-system-riscv{job[2]} found"
                continue
            runnable.append(job)
    started = time.time()
    results = {}
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        futures = {pool.submit(gate.run_job, job): job for job in runnable}
        for future in concurrent.futures.as_completed(futures):
            job = futures[future]
            try:
                results[job] = future.result()
            except Exception as error:
                results[job] = (False, f"[{job[1]}] FAIL {job[-1]}: the "
                                f"harness failed: {error!r}\n", None)
    ran = skipped_runs = 0
    for tag, kind, xlen, jobs in tags:
        if tag in skips:
            print(skips[tag])
            skipped = True
            if kind != "boards":
                continue
        done = [results[j] for j in jobs if j in results]
        for passed, text, _ in done:
            if not passed:
                print(text, end="")
                failed = True
        agreed = sum(1 for passed, _, _ in done if passed)
        recorded = sum(1 for _, _, r in done if r is not None)
        ran += len(done) - recorded
        skipped_runs += recorded
        if kind in ("console", "standalone") and not done:
            continue
        note = (f" ({recorded} skipped: same inputs as a recorded pass)"
                if recorded else "")
        print(f"[{tag}] {agreed} of {len(done)} {SUMMARY[kind]}{note}")
    evidence.commit()
    booted = emulate.stats()
    print(f"[images] images booted: {booted['run']}, answered from the "
          f"cache: {booted['hit']}; {time.time() - started:.0f} s")
    print(f"evidence: ran {ran}, skipped {skipped_runs}")
    for name, seconds in TIMES.most_common():
        print(f"time: images {name} {seconds:.1f}")
    return 1 if failed else 64 if skipped else 0


if __name__ == "__main__":
    sys.exit(main())
