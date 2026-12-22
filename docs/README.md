# Documentation

This repository holds two things. Mettle is a typed, assembly-inspired
systems language. libmtlc is the native compiler backend it drives, which any
frontend can drive instead. The documentation is organized the same way.

## Start here

- [Getting started](getting-started.md): install, build your first program,
  and a short tour of the language.
- [Quick reference](quick-reference.md): the idioms you look up.
- [Known limitations](known-limitations.md): what does not work yet.

## The language

- [The standard](../spec/README.md): the language's rules, each with examples
  the suite runs.

- [Lexical structure](lexical-structure.md): comments, names, literals,
  keywords.
- [Types](types.md): the type system, sizes, and conversions, and what a
  declared type's predicate is proven from: a call's postcondition, a loop's
  carried bound, a relation to another binding, and a float interval with its
  rounding term. `where cycles < N` says the same kind of thing about a
  function's longest path.
- [Declarations](declarations.md): functions, variables, structs, enums,
  methods, closures, decorators.
- [Expressions](expressions.md): operators, precedence, casts, interpolation.
- [Control flow](control-flow.md): branching, loops, `match`, `defer`.
- [Modules and imports](modules.md): files, `export`, path resolution.
- [Standard library](standard-library.md): every module under `stdlib/std`.

## Memory

- [Ownership](ownership.md): drops and moves the compiler inserts, how to see
  each one, and `@explicit`.
- [Heap allocation](heap-allocation.md): the allocators and how to pair them.
- [Memory safety](memory-safety.md): what the compiler proves, and `--safe`.
- [Borrow checker](borrow-checker.md): pointers that outlive what they point
  at, including across a task boundary.

## Building and tooling

- [Compilation](compilation.md): the driver and every option.
- [Environment variables](environment.md): every `METTLE_*` variable the compiler reads.
- [Diagnostics](diagnostics.md): reading errors, the code index, JSON output.
- [Packages](packages.md): `mettle pkg`, the registry, and publishing.
- [Compile-time execution](testing.md): `mettle test` and `mettle trace`.
- [Linker and build pipelines](linker-build-pipelines.md): which linker runs
  when.
- [Runtime model](runtime-model.md): what an emitted program assumes of the OS, and a frame written down as data.
- [Live programs](live.md): `mettle live` changes a running program on every save.
- [Metaprogramming](metaprogramming.md): layouts, generators, optimizer passes and
  register allocation written in Mettle.
- [Bare metal](bare-metal.md): inline assembly, `volatile`, `@naked` and
  `@interrupt`, cross-compilation, a described calling convention, a described
  instruction set, a chosen link address, 16-bit code, and one table of what
  was proven on which machine.
- [Instruction sets](isa.md): a machine declared in Mettle, checked by the
  solver, assembled, disassembled, and run on an emulator compiled from it.
- [UEFI](uefi.md): programs firmware starts, the standard library there,
  files, the display, firmware tables, devices, processors, and a loader that
  hands a kernel the machine.
- [RISC-V](riscv.md): a first program, boards, Linux executables, the
  instruction set, floating point and calling conventions, size against speed,
  debugging, and how the output compares with clang's and gcc's.
- [C interoperability](c-interop.md): calling out, being called, the struct
  ABI, C variadic functions, and `syscall`.
- [Translating C](translate.md): `mettle translate`, which turns C99 source
  into Mettle source.
- [Shared libraries](shared-libraries.md): binding a `.so`, emitting one, and
  what the ELF linker refuses.

## Optimization

- [Profile-guided optimization](pgo.md): `--pgo`, with no training run.
- [Translation validation](translation-validation.md): `--verify`, which
  catches the optimizer's own bugs, and `reference` twins, which point the same
  differential at two functions the program says agree.
- [Proofs](proofs.md): `theorem` with tactic proofs checked on every build,
  `mettle prove`, the SMT solver behind it, `mettle smt` and
  `mettle prove-compiler`.
- [Rewrite rules](rewrite-rules.md): `rewrite`, identities from your own code
- [Rules](rules.md): `@rule` over the checked program or over the machine it
  became, a property the program requires of itself, checked on every build
  that the compiler proves, applies, and checks. `--report-rules` and
  `--rule-budget=N` keep the cost on a ledger, as `--report-proofs` /
  `--proof-budget=N` and `--report-effects` / `--effect-budget=N` do for the
  declared-type prover and the effect pass.
- [Effects](effects.md): `effect`, `with`, `forbids`, `requires`, `provides`; what a function does and needs, inferred through the call graph and proven on every build, down to a global two threads write with nothing ordering them.
- [ML-driven IR optimization](ml-opt.md): `--ml-opt` and its validation gate.
- [mettle explain](explain.md): the report as a terminal UI, a tab for each
  part of what the compiler did.
- [The --explain-json schema](explain-json.md): the machine-readable
  optimization report.
- [gnn_oracle](ml-opt-oracle.md): the design of the successor model.

## GPU

- [GPU offload](gpu.md): `kernel`, `dispatch`, and the PTX, SPIR-V and Metal
  targets.
- [macOS and Metal](macos.md): building on a Mac, Mac targets from other
  machines, Metal from `std/gpu`, and what has run where.
- [GPU architecture](gpu-architecture.md): the target matrix and the
  acceptance gates.

## The backend

libmtlc owns the IR, the optimizers, code generation for four targets, and
linking. Any frontend can build IR and drive it through the C API in
[`include/mtlc/`](../include/mtlc/).

- [Writing a frontend](embedding.md): the tutorial, with a complete non-Mettle
  example.
- [libmtlc reference](libmtlc/README.md): the API, the IR model, the type
  system, the pipeline, and the internals.
- [Mettle and libmtlc](mettle-and-libmtlc.md): where the frontend ends and the
  backend begins.

A second, non-Mettle frontend that exercises the whole public API lives in
[`examples/calc`](../examples/calc).

## Design

- [What is wrong with systems programming](ideology.md): what Mettle is, and the
  rules a proposal has to pass.
- [Architecture](ARCHITECTURE.md): the pipeline, subsystem by subsystem.
- [Benchmarks](benchmarks/README.md): the suites, how they are measured, and
  how to regenerate them.

## Contributing

[CONTRIBUTING.md](../.github/CONTRIBUTING.md) has the build and test workflow, and the
rules that keep the backend frontend-agnostic.
