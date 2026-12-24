#!/usr/bin/env python3
import argparse
import concurrent.futures
import json
import pathlib
import re
import shutil
import subprocess
import sys

import grammar as grammar_parser

ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
SPEC = ROOT / "spec"
WORK = ROOT / ".tmp" / "spec"
UNCHECKED = SPEC / "unchecked.txt"
GRAMMAR = SPEC / "grammar.ebnf"
INDEX = SPEC / "rules.md"
DEFECTS = SPEC / "defects.md"

RULE = re.compile(r"^`([a-z]+(?:\.[a-z0-9-]+)+)`(?=\s|$)")
HEADING = re.compile(r"^(#+)\s+(.*)$")
FENCE = re.compile(r"^```(.*)$")
PRODUCTION = re.compile(r"^([a-z][a-z0-9-]*)\s*=", re.M)
ROOTS = ("source", "module")
CORPUS = ("stdlib/std", "examples", "website/registry/packages")
MODES = ("accept", "run", "reject", "warn", "test", "fault", "file")
HOSTS = {"win32": "windows", "linux": "linux", "darwin": "macos"}


class Example:
    def __init__(self, chapter, line, rule, info, source):
        self.chapter = chapter
        self.line = line
        self.rule = rule
        self.source = source
        self.mode = "accept"
        self.code = None
        self.options = {}
        self.expected = None
        self.files = {}
        words = info.split()
        if words and words[0] in MODES:
            self.mode = words.pop(0)
        if self.mode in ("reject", "warn"):
            if not words or "=" in words[0]:
                raise ValueError("%s needs a diagnostic code" % self.mode)
            self.code = words.pop(0)
        for word in words:
            key, sep, value = word.partition("=")
            if not sep:
                raise ValueError("unknown word '%s' in the fence" % word)
            self.options[key] = value

    @property
    def where(self):
        return "%s:%d" % (self.chapter.relative_to(ROOT).as_posix(), self.line)


class Chapter:
    def __init__(self, path):
        self.path = path
        self.rules = []
        self.examples = []
        self.grammar = []
        self.references = []
        self.problems = []
        self.title = path.stem
        self.parse(path.read_text(encoding="utf-8").split("\n"))

    def parse(self, lines):
        rule = None
        files = {}
        last = None
        at = 0
        while at < len(lines):
            line = lines[at]
            heading = HEADING.match(line)
            fence = FENCE.match(line)
            opens = at == 0 or not lines[at - 1].strip()
            found = RULE.match(line) if opens else None
            if heading:
                if heading.group(1) == "#":
                    self.title = heading.group(2).strip()
                rule = None
                last = None
            elif found:
                rule = found.group(1)
                self.rules.append((rule, at + 1))
                last = None
            if fence:
                start = at + 1
                at += 1
                body = []
                while at < len(lines) and not lines[at].startswith("```"):
                    body.append(lines[at])
                    at += 1
                last = self.block(fence.group(1).strip(), start, body, rule,
                                  files, last)
            else:
                if line.strip():
                    last = None
                for name in re.findall(r"`([a-z]+(?:\.[a-z0-9-]+)+)`", line):
                    self.references.append((name, at + 1))
            at += 1

    def block(self, info, line, body, rule, files, last):
        words = info.split(None, 1)
        language = words[0] if words else ""
        rest = words[1] if len(words) > 1 else ""
        text = "\n".join(body) + "\n"
        if language == "ebnf":
            self.grammar.append((line, text))
            return None
        if language == "text":
            if last is not None and last.mode in ("run", "fault"):
                last.expected = text
            return None
        if language != "mettle":
            return None
        try:
            example = Example(self.path, line, rule, rest, text)
        except ValueError as error:
            self.problems.append("%s:%d: %s" % (self.path.name, line, error))
            return None
        if example.mode == "file":
            name = example.options.get("name")
            if not name:
                self.problems.append("%s:%d: a file block needs name=PATH"
                                     % (self.path.name, line))
                return None
            files[name] = text
            return None
        example.files = dict(files)
        self.examples.append(example)
        return example


def diagnostics(stderr):
    found = []
    for line in stderr.splitlines():
        line = line.strip()
        if not line.startswith("{"):
            continue
        try:
            found.append(json.loads(line))
        except ValueError:
            continue
    return found


def codes(found, severity):
    return [d.get("code") for d in found if d.get("severity") == severity]


def brief(found, stderr):
    if found:
        return "; ".join("%s[%s] %s" % (d.get("severity"), d.get("code"),
                                        d.get("message", "")[:160])
                         for d in found[:3])
    return stderr.strip()[-400:] or "no diagnostics"


def execute(command, cwd, timeout):
    try:
        done = subprocess.run(command, cwd=cwd, capture_output=True,
                              timeout=timeout)
    except subprocess.TimeoutExpired:
        return None, "", "timed out after %d seconds" % timeout
    return (done.returncode,
            done.stdout.decode("utf-8", "replace").replace("\r\n", "\n"),
            done.stderr.decode("utf-8", "replace").replace("\r\n", "\n"))


def check(example, compiler, stdlib):
    host = example.options.get("os")
    if host and host != HOSTS.get(sys.platform, sys.platform):
        return "skipped", None
    folder = WORK / example.chapter.stem / str(example.line)
    if folder.exists():
        shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True, exist_ok=True)
    for name, text in example.files.items():
        target = folder / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text, encoding="utf-8", newline="\n")
    source = example.source.encode("utf-8")
    if example.options.get("eol") == "crlf":
        source = source.replace(b"\n", b"\r\n")
    if example.options.get("start") == "bom":
        source = b"\xef\xbb\xbf" + source
    (folder / "main.mettle").write_bytes(source)
    flags = [f for f in example.options.get("flags", "").split(",") if f]
    base = [str(compiler), "--stdlib", str(stdlib), "--error-format=json"]

    if example.mode == "test":
        status, out, err = execute([str(compiler), "test", "--stdlib",
                                    str(stdlib)] + flags + ["main.mettle"],
                                   folder, 120)
        if status != 0:
            return "failed", "tests did not pass: %s" % (out + err)[-400:]
        return "passed", None

    runs = example.mode in ("run", "fault")
    program = folder / ("main.exe" if sys.platform == "win32" else "main")
    if runs:
        command = base + flags + ["--build", "--quiet", "main.mettle", "-o",
                                  str(program)]
    else:
        command = base + flags + ["main.mettle", "-o", "main.obj"]
    status, out, err = execute(command, folder, 300)
    found = diagnostics(err)
    errors = codes(found, "error")
    warnings = codes(found, "warning")

    if example.mode == "reject":
        if status == 0:
            return "failed", "expected error %s, and it compiled" % example.code
        if example.code == "none":
            if errors or "error: " not in (out + err).lower():
                return "failed", ("expected an error without a code, got: %s"
                                  % brief(found, err))
            return "passed", None
        if not errors or errors[0] != example.code:
            return "failed", ("expected error %s first, got: %s"
                              % (example.code, brief(found, err)))
        return "passed", None

    if status != 0:
        return "failed", "did not compile: %s" % brief(found, err)

    allowed = example.options.get("warns", "")
    allowed = set(allowed.split(",")) if allowed else set()
    if example.mode == "warn":
        if example.code not in warnings:
            return "failed", ("expected warning %s, got: %s"
                              % (example.code, brief(found, err)))
        allowed.add(example.code)
    stray = [w for w in warnings if w not in allowed]
    if stray:
        return "failed", "unexpected warning: %s" % brief(
            [d for d in found if d.get("code") in stray], err)
    if not runs:
        return "passed", None

    status, out, err = execute([str(program)], folder, 60)
    if status is None:
        return "failed", err
    if example.mode == "fault":
        if status == 0:
            return "failed", "expected a fault, and the program exited 0"
        wanted = (example.expected or "").strip().splitlines()
        missing = [w for w in wanted if w.strip() not in out + err]
        if missing:
            return "failed", ("the fault did not print '%s'; it printed: %s"
                              % (missing[0].strip(), (out + err)[-400:]))
        absent = example.options.get("absent")
        if absent and absent in out + err:
            return "failed", "the faulting program printed '%s'" % absent
        return "passed", None
    want_exit = int(example.options.get("exit", "0"))
    if sys.platform != "win32":
        want_exit &= 255
    if status != want_exit:
        return "failed", ("exit code %d, expected %d; output: %s"
                          % (status, want_exit, (out + err)[-400:]))
    if out != (example.expected or ""):
        return "failed", ("printed %r, expected %r"
                          % (out, example.expected or ""))
    return "passed", None


def grammar_text(chapters):
    parts = []
    for chapter in chapters:
        blocks = [text.rstrip("\n") for _, text in chapter.grammar]
        if blocks:
            parts.append("(* %s *)\n\n%s\n" % (chapter.title,
                                              "\n\n".join(blocks)))
    return "\n".join(parts)


def strip_terminals(text):
    out = []
    at = 0
    while at < len(text):
        if text.startswith("(*", at):
            close = text.find("*)", at + 2)
            close = len(text) if close < 0 else close + 2
        elif text[at] in "\"'?":
            close = text.find(text[at], at + 1)
            close = len(text) if close < 0 else close + 1
        else:
            out.append(text[at])
            at += 1
            continue
        out.append(" " * (close - at))
        at = close
    return "".join(out)


def grammar_problems(text):
    problems = []
    defined = PRODUCTION.findall(text)
    seen = set()
    for name in defined:
        if name in seen:
            problems.append("grammar: '%s' is defined twice" % name)
        seen.add(name)
    stripped = strip_terminals(text)
    used = set(re.findall(r"\b[a-z][a-z0-9-]*\b", stripped))
    for name in sorted(used - seen):
        problems.append("grammar: '%s' is used and never defined" % name)
    bodies = {}
    for match in re.finditer(r"^([a-z][a-z0-9-]*)\s*=(.*?)^\s*;\s*$|"
                             r"^([a-z][a-z0-9-]*)\s*=(.*?);\s*$",
                             stripped, flags=re.M | re.S):
        name = match.group(1) or match.group(3)
        body = match.group(2) or match.group(4) or ""
        bodies[name] = set(re.findall(r"\b[a-z][a-z0-9-]*\b", body))
    if defined:
        reached = set()
        frontier = [name for name in ROOTS if name in seen]
        while frontier:
            name = frontier.pop()
            if name in reached:
                continue
            reached.add(name)
            frontier.extend(bodies.get(name, ()))
        for name in sorted(seen - reached):
            problems.append("grammar: '%s' is never reached from %s"
                            % (name, " or ".join(ROOTS)))
    return problems


def corpus_problems(rules):
    problems = []
    for folder in CORPUS:
        for path in sorted((ROOT / folder).rglob("*.mettle")):
            if not path.is_file():
                continue
            reason = grammar_parser.recognize(
                rules, path.read_text(encoding="utf-8"))
            if reason:
                problems.append("%s: the grammar does not match (%s)"
                                % (path.relative_to(ROOT).as_posix(), reason))
    return problems


def index_text(chapters):
    lines = ["# Rule index", "",
             "Every rule in the standard, in chapter order. "
             "`tools/spec/check.py --write` generates this file.", ""]
    for chapter in chapters:
        if not chapter.rules:
            continue
        lines.append("## %s" % chapter.title)
        lines.append("")
        for rule, _ in chapter.rules:
            lines.append("- `%s` in [%s](%s)" % (rule, chapter.title,
                                                 chapter.path.name))
        lines.append("")
    return "\n".join(lines)


def read_unchecked():
    listed = {}
    if not UNCHECKED.exists():
        return listed
    for line in UNCHECKED.read_text(encoding="utf-8").splitlines():
        if line.strip():
            name, _, reason = line.partition(" ")
            listed[name] = reason.strip()
    return listed


def generated(path, text, write, problems):
    current = path.read_text(encoding="utf-8") if path.exists() else None
    if current == text:
        return
    if write:
        path.write_text(text, encoding="utf-8", newline="\n")
    else:
        problems.append("%s is stale; run tools/spec/check.py --write"
                        % path.relative_to(ROOT).as_posix())


def main():
    parser = argparse.ArgumentParser(
        description="Run every example in spec/ against the compiler and "
                    "check that every rule has one.")
    parser.add_argument("--compiler")
    parser.add_argument("--stdlib", default=str(ROOT / "stdlib"))
    parser.add_argument("--write", action="store_true")
    parser.add_argument("--corpus", action="store_true")
    parser.add_argument("--only")
    parser.add_argument("--jobs", type=int, default=8)
    args = parser.parse_args()

    compiler = args.compiler
    if not compiler:
        name = "mettle.exe" if sys.platform == "win32" else "mettle"
        compiler = ROOT / "bin" / name
    compiler = pathlib.Path(compiler).resolve()
    if not compiler.exists():
        print("no compiler at %s" % compiler)
        return 2

    paths = sorted(p for p in SPEC.glob("[0-9]*.md"))
    chapters = [Chapter(p) for p in paths]
    problems = []
    for chapter in chapters:
        problems.extend(chapter.problems)

    owners = {}
    for chapter in chapters:
        for rule, line in chapter.rules:
            if rule in owners:
                problems.append("%s:%d: rule '%s' is already defined in %s"
                                % (chapter.path.name, line, rule,
                                   owners[rule]))
            owners[rule] = chapter.path.name
    prefixes = {rule.split(".")[0] for rule in owners}
    for chapter in chapters:
        for name, line in chapter.references:
            if name.split(".")[0] in prefixes and name not in owners:
                problems.append("%s:%d: no rule named '%s'"
                                % (chapter.path.name, line, name))

    covered = {e.rule for c in chapters for e in c.examples if e.rule}
    unchecked = read_unchecked()
    for rule in owners:
        if rule not in covered and rule not in unchecked:
            problems.append("%s: rule '%s' has no example and is not listed "
                            "in spec/unchecked.txt" % (owners[rule], rule))
    for rule, reason in unchecked.items():
        if rule not in owners:
            problems.append("spec/unchecked.txt names '%s', which is not a "
                            "rule" % rule)
        elif rule in covered:
            problems.append("spec/unchecked.txt names '%s', which has an "
                            "example" % rule)
        elif not reason:
            problems.append("spec/unchecked.txt gives no reason for '%s'"
                            % rule)

    grammar = grammar_text(chapters)
    problems.extend(grammar_problems(grammar))
    generated(GRAMMAR, grammar, args.write, problems)
    generated(INDEX, index_text(chapters), args.write, problems)

    examples = [e for c in chapters for e in c.examples
                if not args.only or args.only in c.path.name]
    rules = grammar_parser.load(grammar)
    for example in examples:
        if example.mode != "reject" and "defect" not in example.options:
            reason = grammar_parser.recognize(rules, example.source)
            if reason:
                problems.append("%s: the grammar does not match this example "
                                "(%s)" % (example.where, reason))
    if args.corpus:
        problems.extend(corpus_problems(rules))
    counts = {"passed": 0, "failed": 0, "skipped": 0, "defect": 0}
    stdlib = pathlib.Path(args.stdlib).resolve()
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        results = list(pool.map(lambda e: check(e, compiler, stdlib),
                                examples))
    known = set(re.findall(r"^## (D\d+)\b", DEFECTS.read_text(encoding="utf-8"),
                           flags=re.M)) if DEFECTS.exists() else set()
    cited = {e.options["defect"] for c in chapters for e in c.examples
             if "defect" in e.options}
    for name in sorted(cited - known):
        problems.append("an example cites defect %s, which spec/defects.md "
                        "does not describe" % name)
    for name in sorted(known - cited):
        problems.append("spec/defects.md describes %s and no example cites it"
                        % name)
    for example, (verdict, reason) in zip(examples, results):
        defect = example.options.get("defect")
        if defect and verdict == "failed":
            counts["defect"] += 1
            continue
        if defect and verdict == "passed":
            verdict = "failed"
            reason = ("defect %s no longer reproduces; remove the mark and "
                      "its entry in spec/defects.md" % defect)
        counts[verdict] += 1
        if verdict == "failed":
            problems.append("%s %s (%s): %s" % (example.where,
                                                example.rule or "no rule",
                                                example.mode, reason))

    for problem in problems:
        print(problem)
    print("%d chapters, %d rules, %d without an example, %d examples: "
          "%d passed, %d failed, %d skipped on this host, %d open defects"
          % (len(chapters), len(owners), len(unchecked), len(examples),
             counts["passed"], counts["failed"], counts["skipped"],
             counts["defect"]))
    if problems:
        return 1
    print("The standard holds.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
