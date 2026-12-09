# Environment variables

Every `METTLE_*` variable the compiler reads. A switch counts as set when it
holds anything but an empty string or `0`, except where an entry gives other
values.

## Trust modes

Each of these records a claim the compiler did not check. Each prints
`warning[V0001]` on every build while it is set, and `--verify` refuses to run
beside one. `mettle explain V0001` covers them.

- `METTLE_TRUST_REFINEMENTS` accepts every declared-type conversion without
  running its proof. `--check-proofs` still checks the value at run time.
- `METTLE_TRUST_EFFECTS` skips every effect obligation.
- `METTLE_TRUST_DEADLINES` prices a loop with no bound at one pass.

## Building and linking

- `METTLE_HOSTED_RUNTIME` chooses how an ELF program links. `1` links through
  the system C compiler and libc, `0` builds the static image from Mettle's own
  runtime. Unset, a compiler built against the host libc links hosted.
- `METTLE_HOSTED_CC` names the C compiler for a hosted link. The default is
  `cc`.
- `METTLE_C_INCLUDE` names the C headers `mettle translate` reads. The default
  is the `stdlib/c/include` beside the compiler.
- `METTLE_JOBS`, `METTLE_PARALLEL_THREADS`, `METTLE_CACHE` and
  `METTLE_PROOF_CACHE` are in [Compilation](compilation.md) and
  [Explain](explain.md).
- `METTLE_REGISTRY` is in [Packages](packages.md).
- `METTLE_HEAP_DECAY_MS` is read by compiled programs, not the compiler; see
  [Heap allocation](heap-allocation.md).

## Diagnostics

- `METTLE_DIAG_COLUMNS` sets the width diagnostics wrap to.
  `METTLE_EXPLAIN_COLUMNS` does the same for `--explain` and is read when the
  first is unset.
- `METTLE_DIAG_UNICODE` forces box-drawing characters on with `1` or off with
  `0`. Unset, the terminal decides.
- `METTLE_EXPLAIN_REPORT_LINES` sets how many lines of the optimization
  report print to stderr. `0` or a negative number prints all of it.
- `METTLE_NO_ICE_BUNDLE` stops a compiler crash from writing its reproduction
  bundle.

## Measuring the compiler

- `METTLE_SELF_PROFILE` samples the compiler's own stacks while it runs, and
  `METTLE_SELF_PROFILE_OUT` names the file the samples go to. Windows only.
- `METTLE_ALLOC_REPORT` adds the compiler's allocation counts to `--profile`.
- `METTLE_TIME_FUNCTIONS` times the optimizer per function, and
  `METTLE_TIME_ONE_FUNCTION` restricts pass timing to the function it names.
- `METTLE_TIME_CODEGEN` and `METTLE_TIME_IR_PASSES` are in
  [Compilation](compilation.md) and [Architecture](ARCHITECTURE.md).
- `METTLE_ANALYSIS_STATS` prints how many analysis queries ran and how many
  rebuilt their tables.
- `METTLE_PGO_SUMMARY` prints the functions that take most of a loaded profile.
- `METTLE_SOFT_FLOAT_REPORT` lists each float operation the soft-float pass
  replaced.

## ML optimizer

`METTLE_ML_MODEL`, `METTLE_ML_DISP`, `METTLE_ML_ACTIONS`, `METTLE_ML_PTR`,
`METTLE_ML_TRACE` and `METTLE_ML_SPECULATIVE` are in [ML optimizer](ml-opt.md)
and [its oracle](ml-opt-oracle.md).

- `METTLE_ML_BWLIB` and `METTLE_ML_GF2LIB` name the bit-width and GF(2)
  rewrite libraries. The compiler points them at its bundled `mlopt` folder
  when they are unset.
- `METTLE_ML_AFFINE` turns on the affine rewrites.
- `METTLE_ML_COLLAPSE_ALL` proposes a collapse at every site, for testing the
  validation gate.
- `METTLE_ML_RISK` sets the risk threshold below which a proposal is applied.

## Self-tests that break the compiler on purpose

Each of these corrupts one step so that a checker can show it catches the
fault. A build with one set is wrong by design.

- `METTLE_VERIFY_BREAK=pass[:function]` changes a constant after the named
  pass. `--verify` has to catch and undo it.
- `METTLE_MIR_VERIFY_BREAK`, `METTLE_REGALLOC_VERIFY_BREAK` and
  `METTLE_RISCV_VERIFY_BREAK` break machine code before its verifier runs.
- `METTLE_SSA_SABOTAGE=incoming` drops a phi input before SSA repair.
- `METTLE_ML_SABOTAGE` corrupts ML proposals before the gate checks them.
- `METTLE_RA_STRESS=n` gives the register allocator only `n` registers.

## Extra checks

These run checks a normal build skips.

- `METTLE_IR_DOMCHECK` checks that every use is dominated by its definition.
- `METTLE_IR_STRUCT` checks the IR's structure after each pass, and
  `METTLE_IR_STRUCT=strict` stops the build at the first fault.
- `METTLE_VALUE_IDS` checks the IR's value numbering, with `strict` stopping
  the build.
- `METTLE_VERIFY_FACTS` checks each fact an optimizer pass records against
  the IR.
- `METTLE_MIR_VERIFY`, `METTLE_REGALLOC_VERIFY` and `METTLE_RA_COALESCE_CHECK`
  are in [Architecture](ARCHITECTURE.md) and [Compilation](compilation.md).
- `METTLE_RISCV_VERIFY` runs the RISC-V machine-code verifier, and
  `METTLE_RISCV_CHECK` checks the RISC-V lowering against the IR.
- `METTLE_DISASM_CHECK` reports each emitted instruction the explain
  disassembler cannot decode.

## Pass switches

These change what the optimizer or a backend does. Builds use the defaults.

- `METTLE_CFG_REPAIR=0`, `METTLE_IR_SSA=0`, `METTLE_SSA_OPT=0` and
  `METTLE_SSA_REPAIR=0` turn off the step each names.
- `METTLE_IF_CONVERT` turns on if-conversion.
- `METTLE_FPO` omits the frame pointer on x86-64.
- `METTLE_ARM64_NO_HOMES` and `METTLE_RISCV_NO_HOMES` keep every local in its
  stack slot.
- `METTLE_CONST_HOIST_GP` and `METTLE_CONST_HOIST_XMM` set how many constants
  a loop may hoist into general and vector registers. The default is 8 each.
- `METTLE_PREFETCH_DIST` sets the software prefetch distance in elements.
- `METTLE_JUMP_INDEX` and `METTLE_PRODUCER_INDEX` choose between an index and
  a linear scan in two analyses, for comparing them.
- `METTLE_MIR_ADDR_STORE` folds address arithmetic into stores.
- `METTLE_FULL_CLEANUP` removes every function no root reaches, including ones
  kept for debugging.
- `METTLE_LOOP_FINGERPRINT` prints a fingerprint of each loop before
  optimization.
- `METTLE_NO_SIMD`, `METTLE_EGRAPH`, `METTLE_SKIP_PASS`,
  `METTLE_LINEAR_ALLOC`, `METTLE_INTERVAL_INTERFERENCE` and the
  `METTLE_RA_*` switches are in [Compilation](compilation.md) and
  [Architecture](ARCHITECTURE.md).
- The RISC-V backend's choices: `METTLE_RISCV_ALTERNATIVES`,
  `METTLE_RISCV_CANDIDATE`, `METTLE_RISCV_CONSTANT_ARGS`,
  `METTLE_RISCV_CONSTARGS`, `METTLE_RISCV_FORCE`, `METTLE_RISCV_SKIP`,
  `METTLE_RISCV_RULE_OFF`, `METTLE_RISCV_ONE_IMAGE`,
  `METTLE_RISCV_FULL_CHECKS` and `METTLE_RISCV_INT_FLOAT_ARGS`. Each names a
  pass, rule or strategy to force or skip; [RISC-V](riscv.md) covers the
  backend.

## Traces and dumps

Each prints the named stage's working state to stderr.

- IR: `METTLE_DUMP_IR_PASSES`, `METTLE_DUMP_PRE_INLINE`,
  `METTLE_TRACE_IR_PASSES`, `METTLE_TRACE`, `METTLE_TRACE_MAX`.
- Optimizer passes: `METTLE_ALIAS_TRACE`, `METTLE_BP_TRACE`,
  `METTLE_PROM_TRACE`, `METTLE_SHIFT_DEBUG`, `METTLE_SROA_DEBUG`,
  `METTLE_SSA_REPAIR_DEBUG`, `METTLE_SSA_STATS`, `METTLE_VERIFY_STATS`,
  `METTLE_BOUNDS_PROOFS`.
- Machine code: `METTLE_MIR_TRACE`, `METTLE_MIR_DUMP`, `METTLE_MIR_DUPLABEL`,
  `METTLE_RA_LIVE_DUMP`, `METTLE_REGALLOC_TRACE`, `METTLE_LINK_GC_REPORT`,
  `METTLE_METAL_DEBUG`.
- RISC-V: `METTLE_RISCV_REPORT`, `METTLE_RISCV_COUNTS`,
  `METTLE_RISCV_RULES`, `METTLE_RISCV_TIMES`, `METTLE_RISCV_TRACE`.
- Rules: `METTLE_DUMP_RULE_PROGRAM` prints the program a rule sees.
