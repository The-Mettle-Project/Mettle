#!/usr/bin/env python3
USAGE = """Records passes, so a check runs again only when something it reads changed.

A check's result is a function of its inputs: the compiler and its standard
library, the test sources, the tools that judge (QEMU, gcc, clang), the test
code itself, and the switches in the environment. When a check passes, the
pass is written down under a hash of exactly those inputs. A later run that
computes the same hash does not repeat the work; it says the check was
skipped and why ("same inputs as the pass recorded at ..."), and counts it
apart from what ran, so a run that did nothing can never pass for one that
checked.

The inputs are named conservatively: a whole directory is hashed where a
check could read any file in it (tests/, stdlib/, bin/), a program is hashed
by its bytes and not by its name or version string, and every variable in
the environment that starts with METTLE_ is part of every key (but the
METTLE_TEST_ ones, which steer the tests and not the compiler). Names and
timestamps alone never decide anything. A check whose inputs cannot be named
this way is not recorded and runs every time.

Only passes are recorded. A failure, a timeout or a killed run leaves
nothing behind and runs again. A record that cannot be read, or whose own
checksum does not match, counts as absent. The inputs a process hashed are
hashed again before its records are written; if any changed while it ran
(the compiler was rebuilt underneath it), nothing is written.

Records live in $METTLE_TEST_EVIDENCE, by default .tmp/evidence in the
checkout. Every record is written to a temporary file and renamed into
place, so several runs on one machine can share the directory.
METTLE_TEST_NO_CACHE=1 ignores every record
and every cached emulator result, runs everything and records afresh.

Parallelism. METTLE_TEST_JOBS sets how many compiles and emulators the
tests run at once; without it, half the CPUs this process may run on
(os.sched_getaffinity), so the machine stays usable while tests run.

From bash:

    key=$(python3 tools/fuzz/evidence.py key --text 'what' --file F --tree D --tool qemu-system-riscv64 --group compiler)
    python3 tools/fuzz/evidence.py seen "$key"          # 0 and the reason when recorded
    python3 tools/fuzz/evidence.py record "$key" 'what' --text 'what' ...   # same inputs again
    python3 tools/fuzz/evidence.py run --name NAME [inputs] -- command ...

`record` takes the inputs a second time and writes nothing unless they still
hash to the key, so a file that changed while the check ran cannot be
recorded as passed. `run` does all three for one command and replays the
output of the recorded pass, marked as such, when it skips.
"""
import argparse
import datetime
import fcntl
import hashlib
import json
import os
import pathlib
import platform
import shutil
import subprocess
import sys
import tempfile
import threading

ROOT = pathlib.Path(__file__).resolve().parent.parent.parent

SKIP_DIRS = {"__pycache__", ".git", "repros"}

_lock = threading.Lock()
_digests = {}
_pending = []


def jobs():
    try:
        n = int(os.environ.get("METTLE_TEST_JOBS", ""))
        if n >= 1:
            return n
    except ValueError:
        pass
    try:
        cpus = len(os.sched_getaffinity(0))
    except (AttributeError, OSError):
        cpus = os.cpu_count() or 2
    return max(1, cpus // 2)


def forced():
    return os.environ.get("METTLE_TEST_NO_CACHE", "") == "1"


def store():
    where = os.environ.get("METTLE_TEST_EVIDENCE", "")
    d = pathlib.Path(where) if where else ROOT / ".tmp" / "evidence"
    d.mkdir(parents=True, exist_ok=True)
    return d


def _file_digest(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def _tree_digest(path):
    h = hashlib.sha256()
    base = pathlib.Path(path)
    for top, dirs, files in os.walk(base, followlinks=True):
        dirs[:] = sorted(d for d in dirs if d not in SKIP_DIRS)
        rel = os.path.relpath(top, base)
        for name in sorted(files):
            full = os.path.join(top, name)
            h.update(f"{rel}/{name}\0".encode())
            try:
                h.update(_file_digest(full).encode())
            except OSError:
                h.update(b"unreadable")
    return h.hexdigest()


def _remember(kind, path, compute):
    key = (kind, str(path))
    with _lock:
        if key in _digests:
            return _digests[key][0]
    value = compute(path)
    with _lock:
        _digests[key] = (value, compute)
    return value


def file_digest(path):
    try:
        return _file_digest(path)
    except OSError:
        return "missing"


def tool_path(name):
    if not name:
        return None
    found = shutil.which(name) if os.sep not in str(name) else str(name)
    if not found or not os.path.exists(found):
        return None
    return os.path.realpath(found)


def tool_digest(name):
    found = tool_path(name)
    if not found:
        return f"absent {name}"
    return _remember("file", found, _file_digest)


def tree_digest(path):
    p = pathlib.Path(path)
    if not p.is_dir():
        return f"absent {path}"
    return _remember("tree", os.path.realpath(p), _tree_digest)


def environment():
    names = sorted(n for n in os.environ if n.startswith("METTLE_")
                   and not n.startswith("METTLE_TEST_"))
    names += [n for n in ("NO_SLP", "XDG_CACHE_HOME", "HOME", "TMPDIR",
                          "LANG", "LC_ALL") if n in os.environ]
    return "\n".join(f"{n}={os.environ[n]}" for n in names)


TOOL_CODE = ["tools/fuzz"]


def tool_code_digest():
    def compute(_):
        h = hashlib.sha256()
        for p in sorted((ROOT / "tools").glob("*")):
            if p.is_file() and p.suffix in (".py", ".sh"):
                h.update(p.name.encode() + b"\0" + _file_digest(p).encode())
        for d in TOOL_CODE:
            h.update(d.encode() + b"\0" + _tree_digest(ROOT / d).encode())
        return h.hexdigest()
    return _remember("tools", "tools", compute)


def host_digest():
    parts = [platform.machine(), platform.release(), sys.version]
    for lib in ("/lib/x86_64-linux-gnu/libc.so.6",
                "/lib/x86_64-linux-gnu/libm.so.6"):
        parts.append(lib + " " + (_remember("file", lib, _file_digest)
                                  if os.path.exists(lib) else "absent"))
    for cc in ("gcc", "clang", "python3", "timeout"):
        parts.append(cc + " " + tool_digest(cc))
    return "\n".join(parts)


def qemu_names():
    names = []
    for xlen in (32, 64):
        names.append(os.environ.get(f"METTLE_RISCV{xlen}_QEMU")
                     or f"qemu-system-riscv{xlen}")
        user = os.environ.get(f"METTLE_RISCV{xlen}_USER_QEMU")
        local = pathlib.Path.home() / ".local/opt/qemu-user/bin" / f"qemu-riscv{xlen}"
        names.append(user or (str(local) if local.exists()
                              else f"qemu-riscv{xlen}"))
    return names


GROUPS = {
    "compiler": lambda: "\n".join([
        "bin " + tree_digest(ROOT / "bin"),
        "stdlib " + tree_digest(ROOT / "stdlib"),
        "env " + environment()]),
    "sources": lambda: "\n".join([
        "src " + tree_digest(ROOT / "src"),
        "include " + tree_digest(ROOT / "include")]),
    "tests": lambda: "tests " + tree_digest(ROOT / "tests"),
    "tools": lambda: "tools " + tool_code_digest(),
    "emulators": lambda: "\n".join(f"{n} {tool_digest(n)}"
                                   for n in qemu_names()),
    "host": host_digest,
    "esp": lambda: "esp " + tree_digest(pathlib.Path(os.path.realpath(
        os.environ.get("METTLE_ESP32C3_QEMU") or pathlib.Path.home()
        / ".local/opt/esp-qemu/bin/qemu-system-riscv32")).parent.parent),
    "baseline": lambda: "baseline " + tree_digest(
        ROOT / ".tmp" / "riscv-baseline" / "cmp" / "src"),
}

WORLD = ["compiler", "sources", "tests", "tools", "emulators", "host"]


class Inputs:

    def __init__(self, what):
        self.h = hashlib.sha256()
        self.text("check", what)

    def text(self, name, value):
        data = value if isinstance(value, bytes) else str(value).encode()
        self.h.update(name.encode() + b"\0" + hashlib.sha256(data).digest())
        return self

    def file(self, path):
        return self.text("file", file_digest(path))

    def tree(self, path):
        return self.text("tree", tree_digest(path))

    def tool(self, name):
        return self.text("tool " + str(name), tool_digest(name))

    def group(self, name):
        return self.text("group " + name, GROUPS[name]())

    def key(self):
        return self.h.hexdigest()


def _path(key):
    return store() / key[:2] / (key + ".json")


def _checksum(entry):
    body = {k: v for k, v in entry.items() if k != "sum"}
    return hashlib.sha256(json.dumps(body, sort_keys=True).encode()
                          ).hexdigest()


def lookup(key):
    if forced():
        return None
    try:
        entry = json.loads(_path(key).read_text())
        if entry.get("key") != key or entry.get("sum") != _checksum(entry):
            return None
        return entry
    except (OSError, ValueError, AttributeError):
        return None


def reason(entry):
    return f"same inputs as the pass recorded at {entry['at']}"


def _write(entry):
    path = _path(entry["key"])
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=path.parent, prefix=".tmp-")
    try:
        with os.fdopen(fd, "w") as f:
            json.dump(entry, f)
        os.replace(tmp, path)
    except OSError:
        try:
            os.unlink(tmp)
        except OSError:
            pass


def record(key, what, data=None, now=False):
    entry = {"key": key, "what": what, "data": data,
             "at": datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")}
    entry["sum"] = _checksum(entry)
    if now:
        _write(entry)
        return
    with _lock:
        _pending.append(entry)


def unchanged():
    with _lock:
        items = list(_digests.items())
    for (_, path), (value, compute) in items:
        try:
            again = compute(path)
        except OSError:
            return False
        if again != value:
            return False
    return True


def commit():
    with _lock:
        entries = list(_pending)
        _pending.clear()
    if not entries:
        return 0
    if not unchanged():
        print("evidence: an input changed while the checks ran; "
              "no pass recorded", file=sys.stderr)
        return 0
    for entry in entries:
        _write(entry)
    return len(entries)


FRESH_FLOOR = 1_000_000


def fresh_start(span):
    path = store() / "fuzz-next-start"
    with open(path, "a+") as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        f.seek(0)
        try:
            start = max(FRESH_FLOOR, int(f.read().strip() or 0))
        except ValueError:
            start = FRESH_FLOOR
        f.seek(0)
        f.truncate()
        f.write(f"{start + span}\n")
        f.flush()
        os.fsync(f.fileno())
    return start


def _inputs_from(args):
    ins = Inputs(args.text_main)
    for kind, value in args.inputs:
        if kind == "text":
            ins.text("argument", value)
        else:
            getattr(ins, kind)(value)
    return ins


class _Collect(argparse.Action):
    def __call__(self, parser, namespace, values, option_string=None):
        items = getattr(namespace, "inputs", None) or []
        items.append((self.dest, values))
        namespace.inputs = items


def _add_inputs(ap):
    ap.add_argument("--name", dest="text_main", required=True,
                    help="what the check is")
    for kind in ("text", "file", "tree", "tool", "group"):
        ap.add_argument("--" + kind, dest=kind, action=_Collect, default=None)
    ap.set_defaults(inputs=[])


def main():
    ap = argparse.ArgumentParser(description=USAGE.splitlines()[0])
    sub = ap.add_subparsers(dest="command", required=True)
    k = sub.add_parser("key")
    _add_inputs(k)
    s = sub.add_parser("seen")
    s.add_argument("key")
    r = sub.add_parser("record")
    r.add_argument("key")
    r.add_argument("--data", default="")
    _add_inputs(r)
    run = sub.add_parser("run")
    _add_inputs(run)
    run.add_argument("command", nargs=argparse.REMAINDER)
    sub.add_parser("jobs")
    args = ap.parse_args()
    for kind, value in getattr(args, "inputs", []):
        if kind == "group" and value not in GROUPS and value != "world":
            ap.error(f"unknown group {value}")
    if hasattr(args, "inputs"):
        expanded = []
        for kind, value in args.inputs:
            if kind == "group" and value == "world":
                expanded += [("group", g) for g in WORLD]
            else:
                expanded.append((kind, value))
        args.inputs = expanded
    if args.command == "jobs":
        print(jobs())
        return 0
    if args.command == "key":
        print(_inputs_from(args).key())
        return 0
    if args.command == "seen":
        entry = lookup(args.key)
        if entry is None:
            return 1
        print(reason(entry))
        if isinstance(entry.get("data"), str) and entry["data"]:
            print(entry["data"])
        return 0
    if args.command == "record":
        if _inputs_from(args).key() != args.key:
            print("evidence: an input changed while the check ran; "
                  "no pass recorded", file=sys.stderr)
            return 1
        record(args.key, args.text_main, data=args.data, now=True)
        return 0
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    key = _inputs_from(args).key()
    entry = lookup(key)
    if entry is not None:
        print(f"SKIPPED {args.text_main}: {reason(entry)}; the output of "
              "that pass follows")
        data = entry.get("data") or ""
        sys.stdout.write(data if data.endswith("\n") or not data
                         else data + "\n")
        print("evidence: ran 0, skipped 1")
        return 0
    p = subprocess.run(command, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, text=True, errors="replace")
    sys.stdout.write(p.stdout)
    if p.returncode == 0:
        if _inputs_from(args).key() == key:
            record(key, args.text_main, data=p.stdout[-200000:], now=True)
        else:
            print("evidence: an input changed while the check ran; "
                  "no pass recorded", file=sys.stderr)
    print("evidence: ran 1, skipped 0")
    return p.returncode


if __name__ == "__main__":
    sys.exit(main())
