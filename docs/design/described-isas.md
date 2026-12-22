# Described instruction sets

A program declares an instruction set in Mettle source, and `mettle` compiles any
other Mettle program to it: selection, register allocation, frames, calls,
branch relaxation, encoding, an ELF or flat image, a debugger's view, and an
emulator to run the result. Every step is checked against the description's own
semantics with the SMT solver, and every compiled program is checked against the
same source built for x86-64.

## What exists today

- `std/isa`, stage 1 of this plan. A machine declared in Mettle is checked,
  assembled for, disassembled and run on an emulator compiled from it.
  [Instruction sets](../isa.md) is the user's page.
- `std/machine` and the one-argument `mettle emulate`. One `MachineInsn` row per
  instruction, an encoding string of whole bytes, and a semantics function the
  compile-time interpreter runs. Stage 7 retires it.
- `TargetDesc` in `std/target`. It changes the calling convention and the cost
  model of a built-in target and cannot add a machine.
- `@regalloc` colours built-in registers only. `@pass` rewrites IR.
- `rewrite` rules are proven by `src/proof` over bit vectors and IEEE floats,
  with a fallback to generated inputs. That prover checks every selection rule
  below.
- Each built-in backend is hand-written. RISC-V has its own MIR in about 200
  files, and x86-64 and AArch64 share `mir.c` with x86 facts in `MirOpInfo`.
  None of them reads a description.

## How a machine is written

[Instruction sets](../isa.md) shows the form in full. The machine state is a
struct with a program counter, one `Memory` field and a fixed array per register
class. Each instruction is a function over a pointer to that state, marked
`@insn("pattern", name:, asm:, cycles:, delay:)`. One `IsaDesc` constant holds
the register classes, named operand values, the calling convention and the
memory map. `@alias("form", "operands")` gives an instruction another written
form, and `@device(base, size)` puts a function on the bus.

Stage 1 settled these points while building it.

- The state is found from the instructions' first parameter, so the
  description needs no decorator of its own.
- Aliases are decorator arguments. A string in the `IsaDesc` literal
  interpolates `{rd}`, and an alias belongs to one instruction anyway.
- A machine talks to the world through devices on its bus. The plan's host
  call became `@device`, which is how real machines do it, and lets `rv32im`
  declare QEMU `virt`'s UART and test device so one image runs on both.
- `Pcrel` is a plain type. Its scale comes from the pattern: `off[12:1]` leaves
  bit 0 out, so offsets are even.
- An operand type named in `operand_names` prints by name, such as a branch
  condition or a fence set.
- Two instructions may share a mnemonic when their written forms differ, as an
  accumulator machine's `lda #imm`, `lda addr` and `lda addr,x` do.

## The checks on a description

`mettle isa check` runs these. Each failure names the instruction and the fact.

1. Round trip. Each operand bit has exactly one position in the word, every
   operand's encoded bits run without a gap, and every type holds its field.
   Those three facts make decoding the inverse of encoding for every value in
   range, so the check is exact without a search. `mettle isa corpus` then
   encodes, decodes, prints and re-assembles thousands of instances as a second
   witness.
2. Disjoint patterns. Each instruction's fixed bits become a byte mask in memory
   order, and two instructions overlap when some byte sequence satisfies both
   masks over their common length.
3. Effects. Each semantics function is encoded by `ir_smt` with calls into
   `std/isa` kept opaque, then lifted out of memory: every state byte becomes a
   variable, and each register an operand names gets its own value variables
   with aliasing constraints for when two operands, or an operand and a fixed
   register, are one register. Reads walk the store chain into `ite` terms
   using affine address forms, so the register file never becomes a
   multiplexer. Dependence questions run on a copy where data arithmetic is
   uninterpreted, which over-approximates and never misses a dependence.
   Questions about an operand are split over its values, which turns each case
   into constant folding plus a few disequalities. RV32IM checks in about three
   seconds.
4. Defined everywhere. The solver searches for operands under which a semantics
   function reaches a Mettle trap, and refuses the machine if it finds one.
5. A compilable minimum. The machine loads, stores, branches on a condition,
   jumps to an address it encodes, and jumps through a register or memory.
   Whether it adds is a question for stage 2's coverage report, which asks it of
   every IR operation.
6. The ABI names registers that exist, once each, keeps the stack pointer out
   of the arguments and the callee-saved registers out of the arguments and
   results.

## The compiler pipeline

```mermaid
flowchart TD
  IR[Optimized IR] --> L[Legalize to word width and the covered op set]
  L --> S[Select: DAG covering with proven patterns]
  S --> V[Machine code over virtual registers]
  V --> R[Allocate: generic colouring, open to @regalloc]
  R --> F[Frames, prologues, calls, spills]
  F --> K[Schedule by cycles, fill delay slots]
  K --> X[Relax branches to field ranges]
  X --> E[Encode from bit patterns]
  E --> O[Flat image or ELF with derived relocations]
  D[IsaDesc and @insn functions] --> C[Checks]
  C --> P[Derived selector, cached by description hash]
  P --> S
  C --> R
  C --> F
```

The engine is C in libmtlc, under `src/codegen/described/`, driven by the checked
description. The built-in backends stay as they are; they carry tuning a
generic engine will not match, and the described RV32IM below measures that gap.

### Selection

The selector is derived from the semantics, and a written rule overrides it.
Stage 1's lifting is its starting point: an instruction's semantics already
come out as bit-vector terms over its operands' register values.

1. A goal library holds every IR operation the legalizer leaves, at every width
   the machine's word allows, as a solver term. The encoder the rewrite rules
   use already builds these.
2. For each goal, a search enumerates sequences of up to four instructions over
   abstract registers, with immediates as holes the solver fills. A candidate
   that the solver proves equal to the goal for all inputs is kept, priced by
   `cycles`. This finds `cmp` with `b` for a compare and branch, `addi` with a
   zero register for a move, and shift and add sequences for a missing multiply.
3. A second search runs IR trees of depth two and three against single
   instructions, which finds addressing modes (`ldw` with an offset), fused
   operations and compare forms.
4. The result is a pattern table cached under `.mettle/isa/` keyed by the
   description's hash and the solver build, the same way `proofs.bin` is keyed.
   `mettle isa derive` prints it as `@select` rules in Mettle.
5. A written `@select` rule has a `from` IR expression and a `to` instruction
   sequence, and is proven like a `rewrite` rule before use.
6. An IR operation with no sequence falls back to a `std/isa` routine written in
   Mettle and compiled to the machine: division, variable shifts, wide
   multiply, soft floats. With no routine either, the build stops at the
   function that uses the operation.

Covering is dynamic programming over each block's expression DAG with the
pattern costs.

### Legalization

Integer widths above the word split into word pieces, and the carry comes from
whatever the search found for a carrying add (a flag, a compare, or a
`sltu`-style instruction). Widths below the word use the machine's narrow loads
and stores when it has them and masking when it does not. This replaces what
`riscv_ir_pair*.c` does by hand for one machine.

### Registers and frames

The allocator colours the described classes with the `AllocGraph` shape
`std/regalloc` already uses, so a `@regalloc` function colours a described
machine too. The effects from stage 1 give each instruction's defs and uses:
an operand both read and written, such as `addi rd`, is a tie, and registers no
operand names, such as `callr`'s link register, are clobbers. A class of one
register (an accumulator) is legal and spills through it. Spill code, prologues
and epilogues come from the selector's own stack loads and stores, with an
out-of-range offset built through a scratch register. A call is the derived call
instruction, or a link write followed by a jump when the machine has none.

### Scheduling and branches

A list scheduler orders each block by `cycles`. `delay: N` on an instruction
makes its `pc` write land N instructions later, which the emulator already
models, and the scheduler fills the slots or places the derived no-op. Branch
relaxation starts every branch short and widens to the long form, an inverted
branch over a jump, when an offset misses its field's range.

### Output

A flat image and an ELF with the description's `elf_machine` already come out
of `mettle isa asm`. Compiled code adds a relocation number for each operand
field that can hold a symbol, which Mettle's own linker resolves from the
description. `--emit-asm` prints the description's mnemonics and aliases, and
the disassembler is the decoder from check 1.

## Running what it builds

`mettle emulate <isa> <image>` writes a Mettle program that decodes the
machine's words and calls its semantics functions, compiles it with the
x86-64 backend under `--release`, caches it next to the description, and runs
the image on it. The interpreter path stays for `--verify` of the semantics.

The standard library reaches a described machine through its platform suffix
files. A described machine gets `std/*.isa.mettle` variants that write to the
devices the description declares, and startup is a derived stub that sets the
stack pointer, calls `main`, and stops the machine through a device.

## How it is checked end to end

```mermaid
flowchart LR
  Src[Mettle source] --> N[x86-64 native build]
  Src --> D[Described ISA build]
  D --> Em[Compiled emulator]
  D --> Q[QEMU virt, for the described RV32IM]
  N --> Cmp{Same output and exit code}
  Em --> Cmp
  Q --> Cmp
```

- Every selection pattern, derived or written, is proven before use.
- The allocator's output passes a checker like `mir_regalloc_verify.c` on every
  function.
- `--verify-stages` adds translation validation of each selected function
  against its IR through the semantics, opt-in like the other stage checks.
- The examples differential harness gets a column per described machine.
- The described RV32IM runs the same images on QEMU's `virt` board. QEMU's
  user-mode emulator does not exist on Windows, so the board, with the UART and
  test device the description declares, is the outside CPU here.

Three machines ship in `examples/isa/`:

- `rv32im.mettle`, checked by QEMU and compared with the hand-written RISC-V
  backend for instruction count and cycles on the suite 3 applications.
- `little.mettle`, with mixed 16 and 32 bit encodings, flags, two-address forms
  and delay slots.
- `acc8.mettle`, an 8-bit accumulator machine of our own design with one
  accumulator, two index registers and no multiply, which drives legalization
  and spills hardest.

## Stages

```mermaid
flowchart TD
  A[1 std/isa, bit patterns, checks, compiled emulator, assembler and disassembler] --> B[2 Goal library, synthesis, cache, @select, coverage report]
  B --> C[3 Legalize, select, allocate, frames, calls, relax, encode, flat and ELF, startup]
  C --> D[4 std routines and platform files, wide ints, soft floats, differential harness]
  D --> E[5 @regalloc on described machines, inline asm, @interrupt, where cycles, explain, DWARF]
  E --> F[6 Vector register classes for the lane vectorizer, atomics for @parallel]
  F --> G[7 retire std/machine, update bare-metal and known limitations]
```

1. Done. QEMU's decoder prints every instruction of a 2304-word RV32IM corpus
   as the description prints it, the RV32IM program prints the same text and
   stops with the same code on `virt` as on its emulator, and the hand-assembled
   programs for all three machines run on their compiled emulators. The suite
   runs both as `isa_described_in_mettle` and `isa_rv32im_against_qemu`.
2. `mettle isa derive` covers every core IR operation on RV32IM and `little`
   with proven patterns, and names what `acc8` needs a routine for.
3. `tests/isa/` passes on all three machines, and RV32IM images boot on `virt`.
4. The examples differential harness agrees on all three machines.
5. A `@regalloc` from `std/regalloc` builds all three, and `where cycles < N`
   holds against the emulator's cycle count.
6. The lane vectorizer emits a described vector class, and `@parallel` runs on a
   described machine with atomics and is refused on one without.
7. `examples/machine/little.mettle` moves to the new form and `std/machine`
   goes, with the break in the release notes.

New `.c` files go in `build.bat` and the `Makefile` both.

## Choices made here

- Decorated functions and one literal describe the machine, with a bit pattern
  string as the only new text form. A struct of field records would avoid that
  string and would be four times longer per instruction.
- The selector is derived by search and proof, and written rules override it.
  The search costs compile time on the first build of a machine and nothing
  after, through the cache.
- The engine is C in libmtlc. A backend in Mettle running in the compile-time
  interpreter would be too slow to build the suite.
- The emulator is generated Mettle compiled by the x86-64 backend, so it runs
  at native speed and its source can be printed and read.
- The built-in targets stay hand-written.
- `std/machine` is retired. Two ways to describe a machine would split the
  examples and the docs.
- VLIW bundles and machines with exposed pipeline hazards are outside what a
  description says. Both need a scheduler that places instructions into slots,
  and this plan does not build one.
