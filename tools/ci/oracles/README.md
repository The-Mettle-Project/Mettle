# Differential harnesses for the Mettle compiler

The test suite checks behaviour. These scripts check compiler output, so they
catch a rewrite of an emitter, encoder or allocator that keeps behaviour and
changes bytes. A SPIR-V change that reordered id allocation changed every
emitted module while the suite still passed 1821 of 1821.

Each diff compares one compiler with another, so a wrong answer that both
compilers give passes. Prefer a self-checking program: compute the expected
answer outside the compiler, in Python with the declared widths, write it into
the generated program as a comparison, and return the verdict as the exit code.
Printing the verdict sends it through the standard library, the linker and the
runtime first.

A clean diff covers only the flags it ran with. A fact cache once answered
"assigned once" for a symbol assigned eight times. 788 identical objects, 171
identical `--explain` reports and identical call sequences all passed, because
all three ran at plain `-O` and the fault lived in the `METTLE_SKIP_PASS` modes.
Quote a diff result with its flags, and run `knobdiff.ps1` for optimizer
changes. Before trusting a clean run, check that the harness fails on a change
known to be bad.

## Scripts

| Script | Compares |
|---|---|
| `objdiff.ps1` | object bytes at `--release` |
| `knobdiff.ps1` | object bytes under each `METTLE_SKIP_PASS` mode the suite uses, debug and release |
| `explaindiff.ps1` | `--explain` text; catches a recognizer that stops firing |
| `modediff.ps1` | object bytes under extra arguments, for example `-ExtraArgs @("--emit-spirv") -Tag spirv` |
| `mldiff.ps1` | `--ml-opt` objects and the per-instruction decisions `METTLE_ML_ACTIONS` dumps |
| `callseq.py` | the ordered calls of one function before and after a split, with no build |
| `scaling.py` | compile time and peak memory of eight shapes at n and 2n; fails above 3x for a doubling |
| `twocopies.py` | one compiler at two paths of different length with padded environments, every test and example byte for byte; `--selftest` flips a byte to prove the check reads bytes |

`comments.py` and `mettle_comments.py` find comments in C and Mettle sources.
`stripsrc.py`, `striphdr.py` and `stripmettle.py` remove them; the C ones check
the token stream after stripping, and a stripped `.mettle` file is checked by
diffing compiler output.

The nightly fuzz workflow runs `twocopies.py` and `scaling.py`.

## Running them

From the repository root, copy the compiler aside before the change and pass it
as `-Prev`:

    Copy-Item bin/mettle.exe "$env:TEMP/baseline.exe"
    ./tools/ci/oracles/objdiff.ps1  -Prev "$env:TEMP/baseline.exe"
    ./tools/ci/oracles/knobdiff.ps1 -Prev "$env:TEMP/baseline.exe"

`callseq.py` takes a file, the git ref before the split and the function name:

    python callseq.py <file> <old-git-ref> <entry-function>

It inlines only helpers the split added, so it compares the split function with
the one it replaced. It compares call names and order and ignores arguments, so
a changed displacement or a swapped register is invisible to it, and code moved
into a helper that already existed reads as a deletion. Run it before the
build and the object diffs.

## Traps

The scripts run each compiler through `cmd /c "exe args > file 2>&1"`.
PowerShell 5.1 wraps a native program's stderr in ErrorRecords stamped with the
program's file name, so with `& $exe 2>&1` two compilers with different names
differ on every line of `--explain` output. Two copies with the same name do
not show it, so the harness looks clean when tested against a copy of itself.

Both compilers write to the same `-o` path, because the compiler prints that
path in its log.

`--explain` writes a `.explain.base` file beside the output, and the next run
reports "no optimization changes since the last explain build".
`explaindiff.ps1` deletes it and compares each compiler's second run.

Private stdlib names are mangled with `fnv1a(module_path)`, so the same stdlib
at two paths gives different `__import_<hash>_` names. Compare stdlib changes by
their effect on objects built from one stdlib path.

A quoted bash heredoc on Windows still turns a two-character escape into the
character it stands for. Write files with escapes in them with an editor.

`obj/` and `bin/` have no lock. Two `build.bat` runs at once link a
`mettle.exe` from a mix of both trees. When anyone else works in the tree,
build in a `git worktree` with its own `obj/` and `bin/`.
