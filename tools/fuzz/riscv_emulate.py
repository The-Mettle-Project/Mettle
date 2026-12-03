import base64
import contextlib
import fcntl
import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import evidence
ROOT = HERE.parent.parent


_versions = {}
_stats = {"hit": 0, "run": 0}


def stats():
    return dict(_stats)


def _slot_dir():
    named = os.environ.get("METTLE_TEST_SLOT_DIR", "")
    d = (pathlib.Path(named) if named else pathlib.Path(
        tempfile.gettempdir()) / f"mettle-test-slots-{os.getuid()}")
    d.mkdir(parents=True, exist_ok=True)
    return d


def slot_count():
    try:
        return max(1, int(os.environ.get("METTLE_TEST_SLOTS", "")))
    except ValueError:
        return evidence.jobs()


@contextlib.contextmanager
def slot():
    directory = _slot_dir()
    count = slot_count()
    start = os.getpid() % count
    held = None
    while held is None:
        for k in range(count):
            f = open(directory / f"slot-{(start + k) % count}", "w")
            try:
                fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                held = f
                break
            except OSError:
                f.close()
        if held is None:
            time.sleep(0.02)
    try:
        yield
    finally:
        held.close()


def run(args, timeout, cwd=None, env=None):
    with slot():
        try:
            p = subprocess.run(args, capture_output=True, timeout=timeout,
                               cwd=cwd, stdin=subprocess.DEVNULL, env=env)
            return p.returncode, p.stdout, p.stderr
        except subprocess.TimeoutExpired:
            return None, b"", b"timeout"


def cache_dir():
    where = os.environ.get("METTLE_RISCV_EMU_CACHE", "")
    if where == "off":
        return None
    if not where:
        base = os.environ.get("XDG_CACHE_HOME") or str(
            pathlib.Path.home() / ".cache")
        where = str(pathlib.Path(base) / "mettle" / "riscv-emulation")
    d = pathlib.Path(where)
    d.mkdir(parents=True, exist_ok=True)
    return d


def _version(program):
    if program not in _versions:
        try:
            out = subprocess.run([program, "--version"], capture_output=True,
                                 timeout=20, stdin=subprocess.DEVNULL).stdout
        except (OSError, subprocess.TimeoutExpired):
            out = b""
        line = out.splitlines()[0] if out else b"unknown"
        _versions[program] = line + b"\0" + evidence.tool_digest(
            program).encode()
    return _versions[program]


def _lookup(key):
    d = cache_dir()
    if d is None or evidence.forced():
        return None
    try:
        entry = json.loads((d / key[:2] / key).read_text())
        return entry["status"], base64.b64decode(entry["output"])
    except (OSError, ValueError, KeyError):
        return None


def _store(key, status, output):
    d = cache_dir()
    if d is None:
        return
    sub = d / key[:2]
    sub.mkdir(exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=sub)
    with os.fdopen(fd, "w") as f:
        json.dump({"status": status,
                   "output": base64.b64encode(output).decode()}, f)
    os.replace(tmp, sub / key)


def run_cached(args, files, timeout, stdin=None):
    h = hashlib.sha256(b"run\0" + _version(args[0]) + b"\0")
    digests = {str(f): hashlib.sha256(pathlib.Path(f).read_bytes()
                                      ).hexdigest() for f in files}
    for arg in args[1:]:
        arg = str(arg)
        for path in sorted(digests, key=len, reverse=True):
            arg = arg.replace(path, "<" + digests[path] + ">")
        h.update(arg.encode() + b"\0")
    h.update(b"stdin\0" + (pathlib.Path(stdin).read_bytes() if stdin
                           else b""))
    key = h.hexdigest()
    found = _lookup(key)
    if found is not None:
        _stats["hit"] += 1
        return found
    with slot():
        try:
            if stdin:
                with open(stdin, "rb") as f:
                    p = subprocess.run([str(a) for a in args], stdin=f,
                                       capture_output=True, timeout=timeout)
            else:
                p = subprocess.run([str(a) for a in args],
                                   stdin=subprocess.DEVNULL,
                                   capture_output=True, timeout=timeout)
            status, out = p.returncode, p.stdout
        except subprocess.TimeoutExpired:
            status, out = None, b""
    _stats["run"] += 1
    if status is not None and status >= 0:
        _store(key, status, out)
    return status, out
