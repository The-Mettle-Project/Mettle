# 1. Scope and conformance

This edition describes Mettle 0.18.0 and was checked against the compiler
built from this repository on 2026-12-02.

## 1.1 Scope

The standard defines the syntax of a Mettle program, the static rules that
make a program well-formed, and the run-time semantics of a well-formed
program.

These are outside it, with the document that covers each:

- the `mettle` command line: [compilation.md](../docs/compilation.md)
- diagnostic wording and the JSON form: [diagnostics.md](../docs/diagnostics.md)
- the standard library: [standard-library.md](../docs/standard-library.md)
- layouts, generators, passes and register allocators written in Mettle:
  [metaprogramming.md](../docs/metaprogramming.md)
- object formats and linking: [linker-build-pipelines.md](../docs/linker-build-pipelines.md)
- the optimizer and its reports: [explain.md](../docs/explain.md)

## 1.2 Terms

A module is one source file. A program is an entry module plus the modules
its `import` declarations reach (chapter 3).

An implementation translates programs. `mettle` in this text means the
reference implementation, the compiler in this repository. A statement about
`mettle` describes that compiler and binds no other implementation.

A target is a pair of instruction set and operating system. `mettle` names a
target by a triple such as `x86_64-windows`, `x86_64-linux`, `aarch64-linux`
or `x86_64-none`, and `mettle target <triple>` prints its description.

A diagnostic has a severity, error or warning, and a code. `mettle` reports
lexical errors as `E0001`, syntax errors as `E0002`, most static semantic
errors as `E0003` and type mismatches as `E0004`. Other families have their
own letter: `M` for memory and arithmetic checks, `O` for ownership, `P` for
declared-type proofs, `F` for effects, `D` for deadlines. The full index is in
[diagnostics.md](../docs/diagnostics.md).

## 1.3 Classes of behaviour

A program that violates a syntax rule or a static rule is ill-formed. Rules
of this kind say "is ill-formed" or state what a construct must be.

A fault ends execution at the operation that raises it. Deferred statements
do not run, and the process exits with a nonzero status. On hosted targets
`mettle` installs a handler that prints the kind of fault and a stack trace
before exiting ([runtime-model.md](../docs/runtime-model.md)). Integer
division by zero (`expr.arith.divide-zero`) and a failed slice bounds check
(`expr.place.slice-bound`) are faults.

Implementation-defined behaviour varies between implementations or targets,
and each implementation documents its choice. Pointer size is an example
(`type.size.address`).

Unspecified behaviour is a choice among outcomes the rule lists, made without
documentation. The value of an out-of-range float-to-integer cast is an
example (`expr.cast.float-to-int`).

Undefined behaviour carries no requirement. Chapter 15 enumerates it. The
list is short on purpose: [ideology.md](../docs/ideology.md) section 7 forbids
the optimizer from assuming a property nothing checked, which is why signed
overflow wraps (`expr.arith.wrap`) where C leaves it undefined.

## 1.4 Conformance

`conf.reject` An implementation rejects an ill-formed program: it emits at
least one diagnostic of severity error whose location is inside the offending
construct, and it produces no executable.

> `mettle` stops at the first syntax error in a declaration and resumes at the
> next declaration, so one run can report several. The examples in this
> standard check only the code of the first error.

`conf.accept` An implementation translates every well-formed program that
stays inside its translation limits. The limits of `mettle` 0.18.0 are:

- expressions, types and blocks nest at most 4096 deep
  (`PARSER_MAX_EXPRESSION_DEPTH`, `src/parser/parser.h`)
- an integer literal is below 2^64 (`lex.int.range`)
- module-scope `comptime for` expansion settles within 4096 rounds
  (`COMPTIME_MAX_ROUNDS`, `src/semantic/comptime_expand.c`)
- a `dispatch` statement passes at most 64 arguments
- a declared type takes at most 4 type parameters

`conf.observable` The observable behaviour of an execution is, in order: each
call to an `extern` function with its argument values, each `syscall`, each
read and write of a `volatile` object, a fault if one occurs, and the exit
status.

`conf.as-if` An execution that encounters no undefined behaviour has the
observable behaviour this standard defines. Anything else about the
translated program, including whether a given expression is evaluated at all,
is the implementation's business.

> `mettle -O` departs from this rule in one documented place. Its vectorizers
> reassociate a `float32` or `float64` reduction into lanes, so a sum can
> differ in its last bits from the unoptimized result. Setting
> `METTLE_NO_SIMD=1` restores the written order
> ([types.md](../docs/types.md), "Floats"). Whether that stays an exception
> or becomes a rule of chapter 6 is undecided.

`conf.extensions` Accepting a program that uses syntax this standard does
not define is permitted, provided no well-formed program changes meaning.

`conf.options` A translation made with an option that changes the meaning of
a well-formed program does not conform. `mettle --assume-no-signed-overflow`
is such an option: it lets `int8`, `int16` and `int32` results skip the wrap
that `expr.arith.wrap` requires.

`conf.warning` Warnings on a well-formed program are permitted and do not
fail the translation.

## 1.5 Notation

### 1.5.1 Rules

A rule is a paragraph that opens with its name in code font, for example
`conf.reject`. The prefix is the chapter and the remaining parts say what the
rule is about. Names are stable across editions. A withdrawn rule keeps its
name, and no other rule takes it.

Block-quoted paragraphs are informative. They record rationale, history, and
facts about `mettle` that bind no other implementation.

### 1.5.2 Examples

Each example is a complete module. `tools/spec/check.py` extracts every
`mettle` code block from this directory and runs `mettle` on it. The words
after `mettle` on the opening fence select the check:

- no word: translation succeeds with no diagnostic
- `run`: as above, then the program runs and exits with status 0, and its
  standard output equals the `text` block that follows; `exit=N` expects
  status N
- `reject CODE`: translation fails and the first error has that code;
  `reject none` is for the errors `mettle` reports without a code, those of
  theorems, rewrite rules, `asm` blocks and device code generation
- `warn CODE`: translation succeeds and reports a warning with that code
- `fault`: the program runs and exits with a nonzero status, and each line of
  the `text` block that follows appears in its output; `absent=WORD` requires
  that `WORD` does not
- `test`: `mettle test` passes every `@test` function in the module
- `file name=PATH`: the block is an auxiliary file at that path, present for
  every later example of the chapter

`flags=A,B` adds command-line options. `os=NAME` restricts an example to one
host. `eol=crlf` writes the module with CRLF line ends and `start=bom`
prefixes a UTF-8 byte order mark.

The checker reports an error when a rule has no example, unless
[unchecked.txt](unchecked.txt) lists the rule with the reason. It also parses
each example that must translate with the grammar of section 1.5.4
(`tools/spec/grammar.py`), and `--corpus` parses `stdlib`, `examples` and the
registry packages the same way.

### 1.5.3 Defects

Where `mettle` 0.18.0 disagrees with a rule, the example that shows it
carries `defect=Dn` and [defects.md](defects.md) describes the disagreement.
The checker expects such an example to fail and reports an error once it
passes, so a fixed defect cannot stay listed.

### 1.5.4 Grammar

Productions use the notation below. [grammar.ebnf](grammar.ebnf) collects
them and is generated by `tools/spec/check.py --write`.

- `name = body ;` defines a nonterminal
- `"text"` and `'text'` are terminals
- `A B` is a sequence
- `A | B` is ordered choice: `B` is considered only where `A` fails to match
- `[ A ]` is optional, `{ A }` is zero or more repetitions, `( A )` groups
- `! A` is negative lookahead and consumes nothing
- `"a" .. "z"` is a character range
- `? text ?` describes a character set in prose

Ordered choice makes the grammar a parsing expression grammar. Chapter 2
productions consume bytes. Productions elsewhere consume tokens, after
`lex.line.end` has classified each line feed.
