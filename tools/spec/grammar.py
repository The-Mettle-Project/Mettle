import re
import sys

KEYWORDS = set("""asm barrier break case const continue default defer dispatch
else enum errdefer export extern fn for if impl import import_str match method
new private return struct switch this trait var where while workgroup float32
float64 int8 int16 int32 int64 string uint8 uint16 uint32 uint64""".split())
PUNCTUATION = sorted("""<<= >>= && || == != <= >= << >> += -= *= /= %= &= |=
^= ++ -- -> .. + - * / % ~ ! & | ^ < > = . , ; : @ ( ) { } [ ]""".split(),
                     key=len, reverse=True)
TRAILING = set("""+ - / % & | ^ << >> && || == != < <= >= = += -= *= /= %= &=
|= ^= <<= >>= -> . ..""".split()) | {">", "*"}
LEADING = set("+ - / % == != < <= > >= && || & | ^ << >> . ->".split())
SAME_LINE = {"(", "[", "*", "=", "++", "--", "..", "{{"} | {
    op + "=" for op in ("+", "-", "*", "/", "%", "&", "|", "^", "<<", ">>")}
WORD = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
NUMBER = re.compile(r"0[xX][0-9a-fA-F]+|0[bB][01]+|0[oO][0-7]+|"
                    r"[0-9]+(?:\.(?!\.)[0-9]*)?(?:[eE][+-]?[0-9]+)?")
CHAR = re.compile(r"'(?:\\x[0-9a-fA-F]{1,2}|\\.|[^'\\\n])'")


class Token:
    __slots__ = ("kind", "text", "line")

    def __init__(self, kind, text, line):
        self.kind = kind
        self.text = text
        self.line = line


class LexError(Exception):
    pass


def interpolation_end(text, at):
    depth = 1
    while at < len(text):
        c = text[at]
        if c == '"':
            at = string_end(text, at)
            continue
        if c == "'":
            found = CHAR.match(text, at)
            at = found.end() if found else at + 1
            continue
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return at
        at += 1
    raise LexError("open interpolation")


def string_end(text, at):
    at += 1
    while at < len(text):
        c = text[at]
        if c == "\\":
            at += 2
        elif c == '"':
            return at + 1
        elif c == "{" and text.startswith("{{", at):
            at += 2
        elif c == "{":
            at = interpolation_end(text, at + 1) + 1
        else:
            at += 1
    raise LexError("open string")


def asm_end(text, at):
    depth = 1
    while at < len(text):
        c = text[at]
        if c == ";" or c == "#" or text.startswith("//", at):
            end = text.find("\n", at)
            at = len(text) if end < 0 else end
            continue
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return at
        at += 1
    raise LexError("open asm block")


def tokenize(text):
    text = text.lstrip("﻿").replace("\r\n", "\n")
    tokens = []
    at = 0
    line = 1
    depth = 0
    while at < len(text):
        c = text[at]
        if c == "\n":
            last = tokens[-1] if tokens else None
            if depth == 0 and last and last.kind != "eol" and not (
                    last.kind == "punct" and last.text in TRAILING
                    and last.text not in ("*", ">")):
                tokens.append(Token("eol", "\n", line))
            line += 1
            at += 1
        elif c in " \t\r\v\f":
            at += 1
        elif text.startswith("//", at):
            end = text.find("\n", at)
            at = len(text) if end < 0 else end
        elif text.startswith("/*", at):
            level = 0
            while at < len(text):
                if text.startswith("/*", at):
                    level += 1
                    at += 2
                elif text.startswith("*/", at):
                    level -= 1
                    at += 2
                    if level == 0:
                        break
                else:
                    line += text[at] == "\n"
                    at += 1
        elif c == '"':
            end = string_end(text, at)
            tokens.append(Token("string", text[at:end], line))
            line += text.count("\n", at, end)
            at = end
        elif c == "'":
            found = CHAR.match(text, at)
            if not found:
                raise LexError("line %d: character literal" % line)
            tokens.append(Token("char", found.group(), line))
            at = found.end()
        elif c.isdigit():
            found = NUMBER.match(text, at)
            tokens.append(Token("number", found.group(), line))
            at = found.end()
        elif c.isalpha() or c == "_":
            found = WORD.match(text, at)
            word = found.group()
            tokens.append(Token("word", word, line))
            at = found.end()
            before = tokens[-2].text if len(tokens) > 1 else ""
            if word == "asm" and before not in ("with", "forbids", "requires",
                                                "provides", ","):
                brace = re.compile(r"\s*\{").match(text, at)
                if brace:
                    end = asm_end(text, brace.end())
                    tokens.append(Token("punct", "{", line))
                    tokens.append(Token("asm", text[brace.end():end], line))
                    tokens.append(Token("punct", "}", line))
                    line += text.count("\n", at, end)
                    at = end + 1
        else:
            for p in PUNCTUATION:
                if text.startswith(p, at):
                    break
            else:
                raise LexError("line %d: unknown character %r" % (line, c))
            if p in ("(", "["):
                depth += 1
            elif p in (")", "]"):
                depth = max(0, depth - 1)
            if p in LEADING:
                while tokens and tokens[-1].kind == "eol":
                    tokens.pop()
            tokens.append(Token("punct", p, line))
            at += len(p)
    tokens.append(Token("eof", "", line))
    return tokens


TERM = re.compile(r"""\s+|\(\*.*?\*\)|(?P<lit>"[^"]*"|'[^']*')|"""
                  r"""(?P<prose>\?[^?]*\?)|(?P<name>[a-z][a-z0-9-]*)|"""
                  r"""(?P<op>[=;|!(){}\[\]])""", re.S)


def load(text):
    tokens = []
    at = 0
    while at < len(text):
        found = TERM.match(text, at)
        if not found:
            if text.startswith("..", at):
                tokens.append(("op", ".."))
                at += 2
                continue
            raise ValueError("grammar: cannot read %r" % text[at:at + 30])
        if found.lastgroup:
            tokens.append((found.lastgroup, found.group(found.lastgroup)))
        at = found.end()
    rules = {}
    at = 0

    def choice():
        options = [sequence()]
        while tokens[position[0]] == ("op", "|"):
            position[0] += 1
            options.append(sequence())
        return options[0] if len(options) == 1 else ("choice", options)

    def sequence():
        items = []
        while True:
            kind, value = tokens[position[0]]
            if kind == "op" and value in "|);]}":
                break
            items.append(item())
        return ("seq", items)

    def item():
        kind, value = tokens[position[0]]
        position[0] += 1
        if kind == "lit":
            if tokens[position[0]] == ("op", ".."):
                position[0] += 2
                return ("never",)
            return ("lit", value[1:-1])
        if kind == "prose":
            return ("prose", value[1:-1].strip())
        if kind == "name":
            return ("rule", value)
        if value == "!":
            return ("not", item())
        close = {"(": ")", "[": "]", "{": "}"}[value]
        inner = choice()
        if tokens[position[0]] != ("op", close):
            raise ValueError("grammar: expected %s" % close)
        position[0] += 1
        return {"(": inner, "[": ("opt", inner), "{": ("many", inner)}[value]

    position = [0]
    while position[0] < len(tokens):
        kind, name = tokens[position[0]]
        position[0] += 2
        rules[name] = choice()
        position[0] += 1
    return rules


class Parser:
    def __init__(self, rules, tokens):
        self.rules = rules
        self.tokens = tokens
        self.memo = {}
        self.far = 0

    def skip(self, at):
        while self.tokens[at].kind == "eol":
            at += 1
        return at

    def literal(self, text, at):
        found = at if text in SAME_LINE else self.skip(at)
        token = self.tokens[found]
        self.far = max(self.far, found)
        if token.kind in ("word", "punct") and token.text == text:
            return found + 1
        if token.kind == "punct" and text == ">" and token.text in (">>", ">="):
            rest = Token("punct", token.text[1:], token.line)
            self.tokens[found:found + 1] = [Token("punct", ">", token.line), rest]
            self.memo.clear()
            return found + 1
        if token.kind == "punct" and text == "..=" and token.text == "..":
            after = self.tokens[found + 1]
            if after.kind == "punct" and after.text == "=":
                return found + 2
        return None

    def named(self, name, at):
        if name == "end-of-line":
            token = self.tokens[at]
            return self.skip(at) if token.kind == "eol" else None
        if name == "end-of-module":
            return at if self.tokens[self.skip(at)].kind == "eof" else None
        kinds = {"number": "number", "char-literal": "char",
                 "string-literal": "string"}
        found = self.skip(at)
        token = self.tokens[found]
        self.far = max(self.far, found)
        if name in kinds:
            return found + 1 if token.kind == kinds[name] else None
        if name == "name":
            good = token.kind == "word" and token.text not in KEYWORDS
            return found + 1 if good else None
        return False

    def run(self, node, at):
        kind = node[0]
        if kind == "lit":
            return self.literal(node[1], at)
        if kind == "rule":
            return self.rule(node[1], at)
        if kind == "seq":
            for item in node[1]:
                at = self.run(item, at)
                if at is None:
                    return None
            return at
        if kind == "choice":
            for option in node[1]:
                found = self.run(option, at)
                if found is not None:
                    return found
            return None
        if kind == "opt":
            found = self.run(node[1], at)
            return at if found is None else found
        if kind == "many":
            while True:
                found = self.run(node[1], at)
                if found is None or found == at:
                    return at
                at = found
        if kind == "not":
            return at if self.run(node[1], at) is None else None
        if kind == "prose":
            token = self.tokens[at]
            return at + 1 if token.kind == "asm" else None
        return None

    def rule(self, name, at):
        found = self.named(name, at)
        if found is not False:
            return found
        if name in ("statement", "expression", "declaration",
                    "unary-expression"):
            at = self.skip(at)
        key = (name, at)
        if key in self.memo:
            return self.memo[key]
        found = self.run(self.rules[name], at)
        self.memo[key] = found
        return found


def recognize(rules, text):
    try:
        tokens = tokenize(text)
    except LexError as error:
        return "tokens: %s" % error
    parser = Parser(rules, tokens)
    sys.setrecursionlimit(20000)
    end = parser.rule("module", 0)
    if end is not None and tokens[parser.skip(end)].kind == "eof":
        return None
    token = parser.tokens[parser.far]
    return "line %d, at '%s'" % (token.line, token.text.strip() or token.kind)
