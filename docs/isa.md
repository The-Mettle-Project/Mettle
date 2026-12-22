# Instruction sets

An instruction set is a Mettle file. The machine's state is a struct, each
instruction is a function over that state marked with its bit layout, and one
`IsaDesc` constant holds the register classes, the calling convention and the
memory map. `mettle` checks the file, assembles and disassembles for it, and
runs images on an emulator it compiles from the same file.

```bash
mettle isa check examples/isa/rv32im.mettle
mettle isa asm examples/isa/rv32im.mettle hello.asm -o hello.bin
mettle isa disasm examples/isa/rv32im.mettle hello.bin
mettle emulate examples/isa/rv32im.mettle hello.bin
```

Compiling Mettle programs to a declared instruction set is the next stage of
[the plan](design/described-isas.md). This page covers what runs today.

## A machine

```mettle
import "std/io";
import "std/isa";

type Cond = uint8;

struct Little {
  r: uint32[16];
  pc: uint32;
  z: bool;
  n: bool;
  c: bool;
  v: bool;
  mem: Memory;
}

const LITTLE: IsaDesc = {
  name: "little",
  word_bits: 32,
  endian: ENDIAN_LITTLE,
  registers: [
    { type_name: "Reg", field: "r", count: 16,
      names: ["r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
              "r8", "r9", "r10", "r11", "r12", "r13", "lr", "sp"] },
  ],
  stack_pointer: "sp",
  link_register: "lr",
  int_args: ["r0", "r1", "r2", "r3"],
  int_results: ["r0", "r1"],
  callee_saved: ["r8", "r9", "r10", "r11", "r12", "r13"],
  stack_alignment: 8,
  ram_base: 0,
  ram_bytes: 0x100000,
  load_address: 0x1000,
  elf_machine: 0x9026,
};

@insn("0001 rd:4 ra:4 rb:4")
fn add(m: Little*, rd: Reg, ra: Reg, rb: Reg) {
  m->r[rd] = m->r[ra] + m->r[rb];
}

@insn("1001 rd:4 ra:4 0000 | off:16", asm: "{rd}, [{ra}, {off}]", cycles: 2)
fn ldw(m: Little*, rd: Reg, ra: Reg, off: int16) {
  m->r[rd] = m->mem.load32((uint64)(m->r[ra] + (uint32)(int32)off));
}

@insn("1101 off[12:1]", delay: 1, cycles: 2)
fn jmp(m: Little*, off: Pcrel) {
  m->pc = (uint32)off;
}
```

The state struct has a program counter, named by `pc:` in the description
and `pc` by default, one field of `Memory`, and one fixed array of unsigned
integers per register class. Any other field, such as a flag, is state the
instructions may read and write.

An instruction's first parameter points at the state. Its other parameters
are its operands, and each one appears in the bit pattern. The semantics
see `m->pc` as the address of the next instruction, and an instruction that
writes it branches.

## Bit patterns

A pattern reads from the most significant bit down.

- `0` and `1` are fixed bits the decoder matches.
- `.` is a bit the decoder ignores and the encoder writes as zero.
- `rd:4` holds the low four bits of `rd`.
- `off[12|10:5]` holds bit 12 of `off`, then bits 10 down to 5.
- `|` starts the next word.

Each word is a whole number of bytes, stored in the machine's byte order. An
operand's encoded bits run without a gap, and bits below the lowest encoded
one are zero, so `off[12:1]` holds even offsets from -4096 to 4094. Every
instruction has a fixed bit in its first word, and no sequence of bytes may
decode as two instructions.

## Operands

The type of a parameter says how its field converts.

- A type named in `registers` is a register: the field holds its number.
- A type named in `operand_names` takes values printed by name, such as the
  conditions of a branch.
- `Pcrel` is an address. The field holds its distance from the address of the
  instruction itself, and the semantics receive the address.
- `int8` to `int64` sign-extend the field, `uint8` to `uint64` zero-extend
  it, and `bool` is one bit.

A field wider than its type is refused. A register field narrower than the
class is refused. A wider one makes the unused numbers illegal encodings.

## Assembly

`asm:` gives an instruction's written form, with each operand as a hole such
as `{rd}`. Without it the operands follow the mnemonic in parameter order,
separated by commas. `{imm>>12}` prints an operand shifted right and reads it
shifted left. `name:` gives the mnemonic when the function name cannot be
one, such as `and` or `fence.i`. Two instructions may share a mnemonic when
their forms differ, as `lda #{imm}`, `lda {addr}` and `lda {addr},{i}` do on
acc8, and the assembler takes the first form that matches the line.

`@alias` gives an instruction another written form. The second argument lists
every operand in parameter order, each a hole or a constant:

```mettle
@insn("imm:12 rs1:5 000 rd:5 0010011", asm: "{rd},{rs1},{imm}")
@alias("nop", "zero, zero, 0")
@alias("mv {rd},{rs1}", "{rd}, {rs1}, 0")
fn addi(m: Rv32*, rd: Reg, rs1: Reg, imm: int16) {
  set(m, rd, m->x[rs1] + (uint32)(int32)imm);
}
```

The disassembler prints the first alias whose constants match, and the
assembler accepts every alias. Aliases are decorator arguments because a
string literal in the description itself interpolates its braces.

The assembler reads one label, instruction or directive per line. Operands
are expressions over numbers, labels, `.` for the current address and the
operators `+ - * / % & | ^ ~ << >>`. A `Pcrel` operand written as a label,
or as a label plus a constant, is that address. Written as any other
expression, it is the distance the disassembler prints. The directives are
`.byte`, `.half`, `.word`, `.dword`, `.ascii`, `.asciz`, `.zero`, `.align`,
`.org` and `.equ`. `;` and `//` start a comment, and so does `#` on a machine
whose own syntax never uses it.

`mettle isa asm` writes a flat image, or an ELF executable with the
description's `elf_machine` when the output ends in `.elf` or `--elf` is
given. `mettle isa disasm` prints each instruction with its address and
words.

## Delay slots

`delay: 1` on an instruction makes its write to the program counter land one
instruction later. The emulator runs the next instruction first, and refuses
a delayed instruction placed in another's delay slot as illegal. `little`'s
calls and jumps have one slot.

## Devices

`@device(base, size)` marks a function the emulator calls for each load and
store in its window:

```mettle
@device(0x10000000, 0x100)
fn uart(offset: uint64, width: int64, value: uint64, store: bool) -> uint64 {
  if (store && offset == 0) {
    putchar((int32)(value & 255));
    return 0;
  }
  if (!store && offset == 5) {
    return 0x60;
  }
  return 0;
}
```

A device may print, read input and stop the machine with `isa_halt(code)`.
A load or store outside memory and every device stops the emulator with the
address and the program counter. `isa_trap(cause)` in a semantics function
stops it with a trap. `rv32im` declares the UART and test device of QEMU's
`virt` board, so one image runs on both.

## What check proves

`mettle isa check` stops at the first of these that fails, at the line that
caused it.

- Every operand fits its field and its type, and every field names an
  operand.
- No two encodings overlap, so the decoder never has a choice. Decoding what
  the encoder wrote gives back the same operands for every value in range,
  because each operand bit has one position in the word.
- The calling convention names registers of the machine, once each, and keeps
  the stack pointer out of the arguments and callee-saved registers out of
  the results.
- Every semantics function is defined for every operand it can encode. The
  solver searches for operands under which it reaches a Mettle trap, such as
  a division by zero, and refuses the machine if it finds one.
- The machine loads, stores, branches on a condition, jumps to an address it
  encodes and jumps through a register or memory.

Then it prints what each instruction reads and writes:

```text
  jalr   reads rs1, pc; writes rd; always branches
  beq    reads rs1, rs2; writes nothing; branches on a condition
  sw     reads rs1, rs2; writes nothing; stores
```

These come from the solver. Each semantics function becomes terms over the
initial state, with a variable for each register an operand names and
constraints for when two operands, or an operand and a fixed register, are
the same register. An operand is written when some operand values change its
register while it differs from the instruction's other operands. It is read
when changing its register's starting value changes something else the
instruction does. Registers no operand names, such as the link register
`callr` writes, are found the same way, one at a time. A register an
instruction writes only when it aliases another operand is not reported as
written. Questions the solver cannot settle are counted as possible and
printed.

`mettle isa corpus <isa> -o <dir>` writes each instruction with many operand
values, extremes included. Each one is decoded back, printed with its
aliases, and assembled from that text again, and all three steps have to give
back the same bytes. `corpus.bin` and `corpus.txt` are left in the directory
for an outside decoder to read.

## The emulator

`mettle emulate <isa> <image>` writes a Mettle program that decodes the
machine's words and calls its semantics functions, compiles it with
`--release`, and runs the image on it. The emulator is cached under
`.mettle/isa/` next to the description, keyed by the description, the
compiler and `std/isa`. `mettle isa emulator <isa>` prints its source, and
`-o` builds it.

An ELF image loads at the addresses of its segments and starts at its entry
point. A flat image loads at `load_address` and starts at `reset`. `--stats`
prints the instructions and cycles run, and `--steps N` stops a runaway
program. The exit code is the code given to `isa_halt`, 124 for a fault or
trap, and 125 when the step limit runs out.

## What has run where

QEMU's decoder prints all 48 instructions of `rv32im`, across a 2304-word
corpus, as the description prints them. `examples/isa/programs/rv32im_hello.asm`
prints the same text and stops with the same code on QEMU's `virt` board as on
the emulator compiled from the description. The suite runs both where
`qemu-system-riscv32` is installed.

`little` and `acc8` are machines of this project's own design, so no outside
decoder exists for them. Their corpora round-trip and their programs run on
their emulators.
