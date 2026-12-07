# Bare metal

A program with no operating system under it needs things an ordinary program
never asks for: the exact instruction the manual specifies, a load address the
firmware chose, a function the CPU enters rather than a caller, memory whose
reads and writes are the point rather than a means to a value, and sometimes a
processor mode that is forty years old.

This page covers the six features that make that possible: inline assembly,
`volatile`, `@naked` and `@interrupt`, cross-compilation, a chosen link
address, and 16-bit code generation.

## Inline assembly

An `asm` block holds the target's assembly: Intel syntax for x86, GNU syntax
for AArch64 (see [AArch64 blocks](#aarch64-blocks)). It is assembled by the
compiler itself into the function it appears in: there is no external
assembler, no text handed to a tool, and no separate object to link.

```mettle
fn count_set_bits(value: uint64) -> int64 {
    var total: int64 = 0
    asm {
        mov rcx, {value}
        xor rax, rax
    next:
        test rcx, rcx
        je done
        mov rdx, rcx
        and rdx, 1
        add rax, rdx
        shr rcx, 1
        jmp next
    done:
        mov {total}, rax
    }
    return total
}
```

### Operand bindings

`{name}` names a Mettle local, parameter, or global, and expands to where that
variable lives. A local or parameter expands to its stack home; a global
expands to a rip-relative reference in 64-bit code and an absolute one in
16- and 32-bit code, where there is no such addressing. Write it wherever an
operand goes:

```mettle
mov rax, {a}        // read a
mov {result}, rax   // write result
```

The binding is a memory operand, so a pointer variable is *loaded* by
`mov rax, {p}`; to reach what it points at, load it first and then dereference
the register.

A machine register is written directly (`rax`, `xmm3`, `cr0`), never through a
binding. The compiler keeps no value in a register across an `asm` block, so a
block may clobber whatever it likes; it must still preserve the callee-saved
registers its calling convention names, and restore the stack it moves.

### What the assembler accepts

Intel syntax, one instruction per line, `;`, `#`, `//` and `/* */` comments.

- The full integer instruction set a systems program reaches for: the ALU
  group, `mov`/`movzx`/`movsx`/`movsxd`/`movabs`/`movbe`, `lea`, `test`,
  `xchg`, the shift and rotate group including `shld`/`shrd`, `imul` in all
  three forms, `div`/`idiv`, `push`/`pop`, `inc`/`dec`, `not`/`neg`, `bswap`,
  `setcc`, `cmovcc`, `bt`/`bts`/`btr`/`btc`,
  `bsf`/`bsr`/`popcnt`/`lzcnt`/`tzcnt`, `xadd`, `cmpxchg`,
  `cmpxchg8b`/`cmpxchg16b`, and the string instructions with
  `rep`/`repe`/`repne`.
- Control transfer: `jmp`, `call`, `ret`, `retf`, `jcc`, `loop`, `jrcxz`, far
  `jmp`/`call` in the `selector:offset` form.
- System instructions: `cli`, `sti`, `hlt`, `cld`, `std`, `int`, `iret`,
  `iretd`, `iretq`, `in`, `out`, `lgdt`, `lidt`, `sgdt`, `sidt`, `lldt`, `ltr`,
  `lmsw`, `smsw`, `invlpg`, `cpuid`, `rdmsr`, `wrmsr`, `rdtsc`, `rdtscp`,
  `swapgs`, `xgetbv`, `xsetbv`, `syscall`, `sysret`, `sysenter`, `sysexit`,
  `wbinvd`, `invd`, `clts`, `lar`, `lsl`, `verr`, `verw`, `arpl`, and `mov` to
  and from the control and debug registers.
- Machine state and the cache: `fxsave`, `fxrstor`, `xsave`, `xrstor`,
  `clflush`, `prefetchnta`, `prefetcht0`, `prefetcht1`, `prefetcht2`,
  `mfence`, `lfence`, `sfence`, `pause`, and `endbr64`/`endbr32`.
- SSE and SSE2 moves and arithmetic, `movd`/`movq`, and the conversions.
- Prefixes: `lock`, `rep`, segment overrides written `fs:[...]`.
- Directives: `db`, `dw`, `dd`, `dq` (constants, symbols, and strings), `resb`
  and friends, `align`, `times`, and `bits 16` / `bits 32` / `bits 64` inside a
  `@naked` function.
- `$` is the current address and `$$` the image origin, so
  `times 510-($-$$) db 0` means what it means everywhere else.

Labels defined in a block are local to it. A name the block does not define is
a symbol reference, and the compiler relocates it like any other: `call
some_function` reaches a Mettle function, and `dq some_global` stores its
address.

Branches are relaxed: a branch that reaches its target in one signed byte takes
the short form, and the assembler repeats the layout until no more shrink. That
is what keeps 16-bit output inside encodings an 8086 accepts.

An unrecognized instruction, an ambiguous operand size, or an unreachable
branch is a compile error naming the line inside the block.

### What it costs

A function containing an `asm` block is emitted by the baseline code generator
rather than the register allocator, and nothing is promoted to a register
across it. That is the price of letting the block clobber registers freely and
of `{x}` resolving to a stack home that actually exists.

### AArch64 blocks

On an AArch64 target the block is GNU-syntax assembly, one instruction per
line, with `//`, `;` and `/* */` comments. The assembler takes the integer
instruction set (add, subtract, logic, moves, shifts, bitfields, multiply and
divide, conditional select and compare, bit and byte reversal), loads and
stores in every addressing mode with pairs, exclusive, acquire and release
forms and the LSE atomics, `prfm`, branches, `adr` and `adrp`, barriers,
exceptions, `mrs`/`msr` with named and `s3_3_c13_c0_2`-style registers, `dc`,
`ic` and `tlbi`, and scalar floating point. Directives are `.byte`, `.hword`,
`.word`, `.quad`, `.align`, `.p2align`, `.balign`, `.zero`, `.ascii` and
`.asciz`. Every encoding is checked against GNU `as` in
`tests/arm64_asm_test.c`.

```mettle
fn count_set_bits(value: uint64) -> int64 {
    var total: int64 = 0
    asm {
        ldr x9, {value}
        mov x10, #0
    next:
        cbz x9, done
        and x11, x9, #1
        add x10, x10, x11
        lsr x9, x9, #1
        b next
    done:
        str x10, {total}
    }
    return total
}
```

`{name}` is a memory operand, as on x86. A local or parameter is addressed
from the frame pointer `x29`, so a block that moves `sp` still reaches it. A
global becomes `adrp`, `add` and the access through a scratch register: the
loaded register itself for a load, `x16` for a store (`x17` when the stored
register is `x16`). `adr xN, {name}` puts the variable's address in `xN`. An
access wider than the variable is refused, and after the block a narrow
integer the block wrote is widened again, so compiled code reads the value the
block stored.

Labels are local to the block, `1:` labels take `1f` and `1b`, and a name the
block does not define is a symbol. `bl` and `b` reach a Mettle or C function
anywhere, `adrp` and `add xN, xN, :lo12:sym` (or `sym@PAGE` and `sym@PAGEOFF`)
reach any symbol, and a load or store takes `[xN, :lo12:sym]`. A conditional
branch, `cbz`, `tbz`, `adr` and a literal load reach labels in the block. The
assembler keeps no literal pool, so `ldr x0, =value` is refused: build a
constant with `mov`, or `movz` and `movk`.

### Checks on a board

A RISC-V build without `--release` checks pointers and array indexes the way
an x86-64 build does. A failed check prints its message on the board's console
and stops the board with status 1, or executes `ebreak` without `--board`
([Checked and unchecked builds](riscv.md#checked-and-unchecked-builds)).

Other freestanding targets emit no checks, the way `--release` does, because
they have no runtime to report to. On them `--safe` is refused: its checks
consult a shadow map the runtime owns, and a flat image links no library.
On every freestanding target the diagnostics that warn about a constant low
address stay quiet: there, zero is often the interrupt vector table or a boot
ROM.

## `volatile`

`volatile T` says that reading or writing a `T` is observable in itself. Such
an access is never removed, never merged with another, never hoisted out of a
loop, and never served from a register.

```mettle
fn wait_for_ready(status: volatile uint32*) {
    while (*status == 0) { }
}
```

The qualifier binds to the value being accessed, so `volatile uint16*` is a
pointer to volatile `uint16` -- the shape memory-mapped hardware has. Write it
anywhere a type goes: on a parameter, a local, a global, or a struct field.

A `volatile` global is the flag an interrupt handler writes and the main line
reads. Its accesses are not loads through a pointer, so the qualifier travels
with the symbol: every instruction that names such a global is marked, no pass
may drop or move one, and the function holding it keeps every value in memory.

```mettle
var vga: volatile uint16* = (volatile uint16*)0xB8000
vga[0] = 0x0F41
```

The guarantee is enforced twice. Each optimization pass that could move or drop
a memory access is taught to leave volatile ones alone, and the pass driver
takes a signature of the function's volatile accesses -- how many, in what
order, at what width -- before and after every pass. A pass that changes it
fails the compile naming itself, so a missed guard is a loud error rather than a
silent miscompile.

A function holding a volatile access is emitted by the baseline code generator,
for the same reason an `asm` block is: the register allocator's job is to keep
values out of memory, which is the one thing volatile forbids.

## `@naked` and `@interrupt`

### `@naked`

A `@naked` function has no prologue, no frame, and no epilogue. Its body may
hold only `asm` blocks, and the block returns by itself.

```mettle
@naked fn cpu_vendor_ebx() -> uint32 {
    asm {
        push rbx
        xor eax, eax
        cpuid
        mov eax, ebx
        pop rbx
        ret
    }
}
```

`@naked` is where `bits 16` and `bits 32` are allowed, because a naked function
is the only one whose bytes the compiler contributes nothing to. It is how a
boot sector's entry point is written.

On AArch64 a naked function reads its arguments from `x0` to `x7` and returns
with `ret`:

```mettle
@naked fn add3(a: int64, b: int64, c: int64) -> int64 {
    asm {
        add x0, x0, x1
        add x0, x0, x2
        ret
    }
}
```

### `@interrupt`

An `@interrupt` function is entered by the CPU, not by a caller. The compiler
emits the entry sequence: it clears the direction flag, saves all fifteen
general-purpose registers, aligns the stack, runs the body, restores the
registers, and returns with `iretq`.

```mettle
@interrupt fn timer_isr() {
    ticks = ticks + 1
}

@interrupt fn page_fault(frame: InterruptFrame*, error_code: uint64) {
    handle_fault(frame, error_code)
}
```

The parameters say what the vector pushes:

| Parameters | Meaning |
| --- | --- |
| none | a vector with no error code |
| one pointer | the pointer receives the interrupt frame |
| a pointer and an integer | the vector pushes an error code, which the entry reads and pops before `iretq` |

An `@interrupt` function returns nothing: the interrupt return has nowhere to
hand a value back to.

The 16- and 32-bit targets take `@interrupt` too. There the entry saves the
general and segment registers one at a time, so the sequence is one an 8086
accepts, and the exit returns through `iret` at the mode's own width. Real
mode pushes no error code, so a 16-bit handler takes no parameters or the
frame pointer alone, and asking for the error code is a compile error.

On AArch64 the entry saves `x0` to `x18`, `x29`, `x30`, `ELR_EL1` and
`SPSR_EL1` in 192 bytes of stack, runs the body, restores them and returns
with `eret`. A handler takes no parameter, or one pointer to the saved
registers:

```mettle
struct ExceptionFrame {
  x: uint64[19];
  fp: uint64;
  lr: uint64;
  elr: uint64;
  spsr: uint64;
}

@interrupt fn on_call(frame: ExceptionFrame*) {
  frame.x[0] = frame.x[0] * 2;
}
```

A write to the frame changes what the interrupted code gets back, which is
how a system call returns its result. The floating-point registers are not
saved, so a handler does no float arithmetic. The vector table is a `@naked`
function on a 2 KiB boundary whose sixteen entries, 128 bytes apart, branch to
the handlers:

```mettle
@align(2048) @naked fn vectors() {
    asm {
        b on_fault
        .balign 128
        b on_fault
        .balign 128
        ...
    }
}
```

`msr vbar_el1` takes its address.
[`tests/test_kernel_aarch64_interrupts.mettle`](../tests/test_kernel_aarch64_interrupts.mettle)
is a whole kernel that handles an `svc` and a timer interrupt.

## `@align`

`@align(N)` before a global variable or a function puts its address on a
multiple of `N` bytes, where `N` is a power of two up to 2 MiB:

```mettle
@align(4096) var page_table: uint64[512];
@align(64) var counter: int64 = 0;
@align(2048) @naked fn vectors() { ... }
```

In an image the base has to be a multiple of the largest alignment, and one
that is not is a compile error naming the multiple. A UEFI application aligns
to 4096 at most, because the firmware places it on a page. A Windows program
aligns to 8192 at most.

## Cross-compilation

`--target <triple>` compiles for a machine that is not this one. It picks the
object format, the calling convention, and the width the code generators and
the inline assembler emit for.

| Triple | Output |
| --- | --- |
| `x86_64-windows` | COFF object, MS-x64 convention |
| `x86_64-linux` | ELF object, System V AMD64 convention |
| `x86_64-none` | ELF object or flat image, freestanding |
| `aarch64-linux` | AArch64 ELF object |
| `aarch64-none` | AArch64 ELF object or flat image, freestanding |
| `x86_64-uefi`, `aarch64-uefi` | UEFI application ([UEFI applications](#uefi-applications)) |
| `i386-none`, `i686-none` | 32-bit, flat image only |
| `i8086-none` | 16-bit real mode, flat image only |
| `riscv64-none`, `riscv32-none` | RISC-V, a flat image for a board |
| `riscv64-linux`, `riscv32-linux` | RISC-V ELF object, or with `--build` a static executable |

```bash
mettle server.mettle --target x86_64-linux --emit-obj -o server.o
```

A trailing vendor or environment is accepted and ignored, so
`x86_64-unknown-linux-gnu` selects the same target as `x86_64-linux`.

The 16- and 32-bit targets have no object format that carries their
relocations, so they produce a flat image and nothing else.

The two `riscv*-none` targets produce a flat image too, laid out for the
board `--board` names ([RISC-V](#risc-v) below).

`--target` produces an object for the named machine. It does not link one:
`--build` runs this machine's linker against this machine's runtime, and
neither belongs to the machine you named, so `--build` with a foreign or
freestanding target is a compile error saying so. `riscv64-linux` and
`riscv32-linux` are the exception: Mettle links them itself. Cross-compiling
means emitting the object here and linking it there. Naming this machine's own
triple changes nothing at all: the object is byte-identical to the one that
comes out with no `--target` at all, which is what the test suite checks.

## Describing a target

A target is data the compiler reads. `mettle target <triple>` prints a
built-in target's description as Mettle:

```bash
mettle target x86_64-none
```

```mettle
import "std/target";

export const TARGET: TargetDesc = {
  name: "x86_64-none",
  arch: "x86_64",
  os: "none",
  format: "elf",
  pointer_bits: 64,
  stack_alignment: 16,
  shadow_space: 0,
  red_zone: 0,
  int_args: ["rdi", "rsi", "rdx", "rcx", "r8", "r9"],
  float_args: ["xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"],
  indirect_return: "rdi",
  separate_classes: true,
  widths: [8, 16, 32, 64],
  vector_width: 256,
  address_spaces: []
};
```

That is an ordinary Mettle module: `TargetDesc` is a struct in `std/target`,
the literal is checked by the type checker, and there is no second syntax to
learn. Save it, edit it, and hand it back:

```bash
mettle app.mettle --target mine.mettle --emit-obj -o app.o
```

Feeding a printed description back unchanged reproduces the built-in target
byte for byte, which the test suite checks for every triple. That is the
description's proof: it is verified against the machinery it describes, not
believed.

What a description may change is what an emitter can honour. A freestanding
`x86_64` target chooses its calling convention: which of `rdi`, `rsi`, `rdx`,
`rcx`, `r8` and `r9` carry integer arguments and in what order, which of
`xmm0` to `xmm7` carry floats, whether the two classes count separately, the
shadow space, and the indirect-return register (always the first integer
register). A hosted target's convention is the platform's, and a description
that rewrites it is refused, because the code on the other side of every
`extern` call was compiled by someone who did not read the description.
Pointer width, stack alignment, the integer widths, the vector width and the
absence of address spaces are the machine's; a description that claims
otherwise is refused and told which emitter fact it contradicted. The
register file's callee-saved set is fixed per architecture and is not
described.

A description also carries what an instruction costs: `cost_op`, `cost_load`,
`cost_store`, `cost_branch`, `cost_multiply`, `cost_multiply_float`,
`cost_divide`, `cost_divide_float`, `cost_call` and `cost_allocate`. Nothing
in the emitter reads them, which is why a description may choose them freely
where it may not choose the calling convention: their only consumer is the
deadline prover, so a machine a program described gets its `where cycles < N`
costed against the model that description carries. A description that says
nothing about costs keeps the machine's own; one that says anything has to say
all of it, because a model with a hole in it would price an instruction at
nothing.

`--report-target` prints the description in effect, built-in or described, so
a build can be read back as the machine it was made for.

A freestanding aarch64 target chooses its integer argument registers the same
way, as a reordering, a shortening, or both:

```mettle
int_args: ["x3", "x2", "x1", "x0"],
```

That is a convention no ARM document describes: four registers, reversed, with
everything past the fourth on the stack. It reaches the emitted code, which is
the whole of the claim and is checked rather than asserted. The build with the
described order and the build with the architecture's own order are different
bytes, and both give the same answer under an emulated AArch64 CPU, which is
what `arm64_convention_described_in_data` runs on every build where a
`qemu-aarch64` is reachable and reports as skipped where one is not.

A register outside x0 to x7 cannot carry an integer argument, no register may
appear twice, and the indirect-return register is `x8` because the
architecture fixes it; each is refused and told which fact it contradicted.
The float argument registers are `v0` to `v7` and the callee-saved set is per
architecture; neither is chosen here, and a description that tries is refused
rather than quietly ignored.

This is the reachable half of a larger claim. Handing out the description
keeps the machinery, and every concept above arrived by editing that
machinery: `kernel`, `@interrupt`, the 16-bit mode, a new object format. A
description cannot add one. Whether a description is enough for a genuinely
new machine is not proven, and this document does not claim it.

## Describing a machine

A target description says what an existing machine has. A machine description
says what a machine *is*: `std/machine`'s `MachineInsn`, one row per
instruction, carrying its mnemonic, its encoding, which operands it reads and
writes, and the name of the Mettle function that says what it does.

```mettle
import "std/machine";

var REG: int64[8];

fn ins_add(a: int64, b: int64, c: int64) -> int64 {
  REG[a] = REG[b] + REG[c];
  return -1;
}

const ISA: MachineInsn[1] = [
  { name: "add", encoding: "11 %0 %1 %2", operands: 3,
    reads: "%1,%2", writes: "%0", semantics: "ins_add" },
];

const PROGRAM: string[1] = [ "add 0, 1, 2" ];
```

Nothing here is a compiler concept. The registers are a global array, the
meaning of an instruction is a function, and the encoding is a string: pairs
of hex digits, with `%N` standing for the byte an operand occupies. A
semantics function takes the three operand slots and returns the index of the
next instruction, or -1 to fall through.

```bash
mettle machine app.mettle    # print the machine
mettle emulate app.mettle    # assemble PROGRAM, decode it back, run it
```

The description is checked before anything runs on it: every instruction
starts with at least one fixed byte and no two share their fixed prefix,
because that prefix is what a decoder matches on; `operands` matches the slots
the encoding carries; `reads` and `writes` name only operands that are there;
and the semantics function exists with the right shape. Each is `N0001`,
reported at the row.

Then `PROGRAM` is assembled into the machine's own bytes and decoded back out
of them by a separate walk over the same description. Re-assembling what the
decoder read has to give the same bytes, or the description is not one
machine: it writes bytes it cannot read (`N0004`). That is the same shape as a
printed target description having to reproduce its built-in target byte for
byte, and for the same reason: a description is verified, never believed.

Each decoded instruction's semantics function then runs in the compile-time
interpreter, on one interpreter that lasts the whole program, which is why the
register file carries from one instruction to the next. `--verify` validates
those functions exactly as it validates any other Mettle, so what an
instruction means is held to the standard the rest of the program is held to.
[`examples/machine/`](../examples/machine/) is a worked one: eight registers,
six instructions, and the tenth Fibonacci number computed by a machine nobody
built.

What this does not do is aim the compiler's backend at a described machine.
The register allocator does not schedule around a described instruction, and a
rewrite rule cannot map IR onto one, because both need the emitters open to
Mettle. [The ideology](ideology.md#5-the-compiler-is-open) calls for that and
nothing builds it yet. [`@regalloc`](metaprogramming.md#register-allocation)
opens the allocator, and it only colours a built-in target's registers.
[Known limitations](known-limitations.md) says so.

## What is proven, and on which machine

A claim about a machine is worth exactly what ran it. This is what each of
Mettle's machine claims rests on, and where the evidence stops.

| Claim | What ran it | What is not claimed |
|---|---|---|
| x86-64 code is correct | The whole suite, natively on Windows, and the same suite on Linux through `run_tests.ps1` against a Linux-built compiler | Nothing about a CPU older than SSE2, or about AVX-512 |
| AArch64 code is correct | Every `tests/arm64/` fixture emitted by this compiler and run under a user-mode `qemu-aarch64`, plus the from-scratch encoder's own ELFs. CI's Linux arm64 job builds the compiler and runs smoke programs natively, and its macOS job runs programs on Apple silicon | The full fixture set has only run on QEMU, and where no emulator is reachable the gate reports itself skipped rather than passed |
| A described aarch64 calling convention reaches the code | The same emulator, on a probe whose answer depends on every argument landing in the right parameter, built three ways and giving the same answer each time with different bytes | Nothing about interoperating with code built by anything else; a described convention is self-consistent and calls nothing outside its own build |
| A printed target description is the built-in target | Every built-in triple printed, fed back with `--target`, and compared byte for byte | Nothing about a triple that is not built in |
| PTX is well-formed | The portable modules assembled by NVIDIA's `ptxas` where one is installed | No GPU has run any of it in the suite; a device is needed and the gate skips without one |
| SPIR-V is well-formed | Structural validation only | No Vulkan driver has consumed it here |
| Metal kernels run | The 25 contract kernels, the interpreter's selftests, a Mettle host program and `examples/gpu_inference` on an M4 Pro, listed in [macOS and Metal](macos.md#what-has-run-where) | CI's runners have no Metal 3 device, so CI compiles the kernels with Apple's `metal` and runs none |
| 16-bit and flat images are correct | Structural validation and the byte layout of the emitted image | No 8086 and no bootloader has been booted from one in the suite |
| x86-64 and AArch64 kernels boot | A Multiboot kernel on `qemu-system-x86_64`, and a flat and an ELF kernel on `qemu-system-aarch64`'s `virt`, each checked by what it printed on the serial port | No hardware. Where QEMU is missing the suite checks the image's headers and reports the boot skipped |
| UEFI applications run | One application on QEMU with EDK2 firmware for x86-64 and for AArch64: it prints, reads the memory map, finds ACPI, leaves boot services and shuts the machine down | No firmware but EDK2, and no hardware |
| RISC-V code is correct | QEMU's decoder agrees with every word the encoder emits, and compiled programs boot on QEMU's `virt` and return what the same source returns on x86-64, at `-O0` and `--release` | Nothing about a chip ([What has run where](#what-has-run-where)). QEMU allows misaligned accesses that a chip may trap on |
| A described machine runs | The compile-time interpreter, executing the semantics functions the description names, with `--verify` validating those functions | Nothing about a physical machine; a described machine is one this compiler runs, not one it targets |

Two lines of that table are the edge of the whole chapter. The full AArch64
fixture set has only run on an emulator, and the suite checks PTX and SPIR-V for
form and runs neither. Both are stated here because a gate that skips quietly is
the same as no gate.

The machinery is out of a description's reach. A description says what a machine
has, and the emitter decides what to do about it. Mettle can replace the
[register allocator](metaprogramming.md#register-allocation) and add
[passes](metaprogramming.md#passes) through their own decorators. The emitters
and the order of the built-in passes are libmtlc's today, and
[the ideology](ideology.md#5-the-compiler-is-open) calls for opening them.

## A chosen link address

`--image-base <addr>` sets where the linked image is loaded, replacing the
format's default. It applies to all three products: a PE's `ImageBase`, an ELF
executable's load address, and where a flat image's first byte lands. A PE
loads on a 64K boundary and an ELF on a page, and a base that does not sit on
one is a compile error rather than an image nothing can load.

`--emit-flat <file>` writes a raw image with no container at all: sections laid
out from the image base, every relocation resolved against the final addresses,
and the bytes written out.

```bash
mettle boot.mettle --target i8086-none --image-base 0x7c00 --emit-flat boot.bin
mettle kernel.mettle --target aarch64-none --image-base 0x40080000 --emit-flat kernel.bin
```

The entry point is a function named `_start`, or `main` when there is none, and
it is placed at offset zero. At image base `0x7c00` the compiler recognizes a
boot sector: the image is padded to 512 bytes and signed `0x55AA`.

A flat image links no library, so every name it uses has to be defined in it.
A program that reaches the runtime -- string formatting, the allocator --
names symbols nothing in the image provides, and the compiler says which
section referenced what. Define them yourself, or keep the image to code that
does not need them. A freestanding x86 or AArch64 target emits no
null-pointer check, so an ordinary dereference costs the image nothing. A
RISC-V image built for a board has its runtime compiled in, and checks
pointers and indexes unless it is built with `--release`
([Checks on a board](#checks-on-a-board)).

Zero-initialized data is laid out last and written into the image as zeros.
There is no loader to reserve it and no header to ask one to, so a stack or a
table declared without an initializer takes up its own size in the file. That
is why a boot sector keeps them small: the 512-byte limit counts them. A
RISC-V image built for a board is the exception: its startup code clears that
data, so the file leaves it out ([Boards and startup](#boards-and-startup)).

## Kernel images

`x86_64-none` and `aarch64-none` write a kernel three ways: a flat image, an
ELF executable, and, on the `uefi` triples, a UEFI application.

```mermaid
flowchart LR
  S[kernel.mettle] --> F["--emit-flat: raw bytes at --image-base"]
  S --> E["--emit-elf: ELF executable with symbols"]
  S --> U["--emit-efi: UEFI application"]
  F --> M[Multiboot loader, QEMU -kernel, U-Boot]
  E --> G[QEMU -kernel on AArch64, a debugger]
  U --> W[UEFI firmware on a PC or an Arm board]
```

### ELF executables

`--emit-elf <file>` links the program into an ELF executable loaded at
`--image-base`. Code and constants go in one read-and-execute segment and
data in a read-and-write segment on the next page. Zero-initialized data takes
no room in the file: the segment's memory size covers it and the loader
clears it. The file carries a symbol table, so a debugger names every
function and global.

```bash
mettle kernel.mettle --target aarch64-none --image-base 0x40080000 --emit-elf kernel.elf
qemu-system-aarch64 -M virt -cpu cortex-a72 -nographic -kernel kernel.elf
```

### Layout symbols

Every image defines these names, and an `asm` block reads them like any other
symbol:

```text
__mettle_image_start   __mettle_image_end   __mettle_image_size
__mettle_entry
__mettle_data_start    __mettle_data_end
__mettle_bss_start     __mettle_bss_end
```

`__mettle_image_size` is a number and the others are addresses.
`__mettle_image_end` is the first byte past the image in memory, after the
zero-initialized data.

### An AArch64 kernel

This kernel sets its stack, prints on the PL011 of QEMU's `virt` machine and
powers the machine off through PSCI:

```mettle
var stack: uint64[2048];

@naked fn _start() {
    asm {
        adrp x9, __mettle_bss_end
        add x9, x9, :lo12:__mettle_bss_end
        mov sp, x9
        bl kernel_main
    park:
        wfe
        b park
    }
}

fn putc(c: uint8) {
  var uart: volatile uint32* = (volatile uint32*)0x09000000;
  *uart = (uint32)c;
}

fn kernel_main() {
  for c in "hello\n" { putc(c); }
  asm {
    movz x0, #0x0008
    movk x0, #0x8400, lsl #16
    hvc #0
  }
}
```

`_start` is placed first in the image wherever the source declares it.

### An x86-64 kernel through Multiboot

A Multiboot loader, such as GRUB or QEMU's `-kernel`, starts a kernel in
32-bit protected mode. `std/boot/multiboot` holds the header and an entry that
maps the first 4 GiB with 2 MiB pages, switches SSE and AVX on, enters long
mode on a 64 KiB stack and calls `kernel_main`:

```mettle
import "std/boot/multiboot";

fn outb(port: uint16, value: uint8) {
  asm {
    mov dx, {port}
    mov al, {value}
    out dx, al
  }
}

fn kernel_main(magic: uint32, info: MultibootInfo*) {
  for c in "hello\n" { outb(0x3F8, c); }
  for i in 0..multiboot_region_count(info) {
    var region: MultibootRegion = multiboot_region(info, i);
  }
}
```

```bash
mettle kernel.mettle --target x86_64-none --image-base 0x100000 --emit-flat kernel.bin
qemu-system-x86_64 -cpu max -nographic -kernel kernel.bin
```

The module defines `_start`, so the program must not. `magic` is
`MULTIBOOT_MAGIC` when a Multiboot loader started the kernel. Mettle encodes
float arithmetic with AVX, so the kernel needs a CPU that has it; QEMU's
default CPU does not, and `-cpu max` does. `kernel_main` runs with interrupts
off and no interrupt table.

### UEFI applications

`--target x86_64-uefi` and `--target aarch64-uefi` build for UEFI firmware,
and `--emit-efi <file>` writes the application. The firmware loads it at an
address it chooses, so the file carries base relocations and `--image-base`
is refused. On x86-64 every function uses the Microsoft calling convention,
which is what the firmware calls and is called with.

The entry is `efi_main`. `std/uefi` declares the firmware's tables as structs
whose fields are function pointers, and wraps the common calls:

```mettle
import "std/uefi";

fn efi_main(image: uint64, system: EfiSystemTable*) -> uint64 {
  efi_init(image, system);
  efi_print("hello from UEFI\n");
  var screen: EfiFramebuffer = efi_framebuffer();
  var map: EfiMemoryMap = { buffer: (uint8*)0, size: 0, key: 0,
                            descriptor_size: 0, descriptor_version: 0, count: 0 };
  if (efi_failed(efi_exit_boot_services(&map))) {
    return 1;
  }
  efi_shutdown();
  return 0;
}
```

```bash
mettle app.mettle --target x86_64-uefi --emit-efi esp/EFI/BOOT/BOOTX64.EFI
qemu-system-x86_64 -nographic -drive if=pflash,format=raw,readonly=on,file=edk2-x86_64-code.fd \
    -drive format=raw,file=fat:rw:esp
```

An AArch64 application is named `BOOTAA64.EFI`. These are the wrappers:

```text
efi_init(image, system)             efi_failed(status) -> bool
efi_print(text)                     efi_print_int(value)
efi_print_hex(value)                efi_print_wide(text)
efi_clear_screen()                  efi_read_key() -> EfiInputKey
efi_stall(microseconds)             efi_allocate_pages(pages) -> uint64
efi_free_pages(address, pages)      efi_allocate(bytes) -> uint8*
efi_free(buffer)                    efi_locate_protocol(guid) -> rawptr
efi_loaded_image()                  efi_configuration_table(guid) -> rawptr
efi_framebuffer() -> EfiFramebuffer efi_memory_map(map) -> uint64
efi_memory_descriptor(map, index)   efi_exit_boot_services(map) -> uint64
efi_reset(kind)                     efi_shutdown()
```

`efi_init` stores the two arguments in `efi_image` and `efi_system` and turns
the firmware's five-minute watchdog off. `efi_exit_boot_services` reads the
memory map, leaves boot services and fills `map` with the final map. After it
the console and the allocator are gone, the memory is the program's, and
`efi_reset` still works. Any other firmware call goes through the tables:
`efi_system.boot_services.stall(1000)`.

## 16-bit code generation

With `--target i8086-none` the compiler generates 16-bit real-mode code for
ordinary Mettle functions, not only for `asm` blocks.

```mettle
fn putchar(c: int16) -> int16 {
    asm {
        mov ax, {c}
        mov ah, 0x0e
        mov bx, 7
        int 0x10
    }
    return c
}

fn main() -> int16 {
    var i: int16 = 0
    while (i < 5) {
        putchar((int16)(65 + i))
        i = (int16)(i + 1)
    }
    return 0
}
```

Real mode is 16 bits wide, and the code generator says so:

- A value computed in a register is `int8`, `uint8`, `int16`, `uint16`, or a
  near pointer. There is no `int32`, no `int64`, and no floating point, and a
  declaration that asks for one is a compile error naming it.
- A struct or an array is a region of the frame rather than a value in a
  register, so both work: the frame sizes each local by its declared type, and
  the code reaches into it by address the way the 64-bit backend does.
- A range-`for` counter takes the target's word, so `for i in 0..n` walks an
  array without a cast.
- Arguments are pushed right to left and the caller cleans up; the result comes
  back in `AX`. Locals and parameters live in a `bp`-relative frame.
- Arithmetic, comparison, control flow, calls, loads and stores, address-of,
  `@interrupt` handlers, and `asm` blocks with `{}` bindings all work. Anything
  else is a compile error naming the construct.

The test suite compiles three images out of Mettle and then *runs* each in a
real-mode emulator, checking what it printed through the BIOS. One prints
letters from a counted loop; one computes through a struct, an array indexed by
a range-`for` counter, a pointer and a global, and prints a digit per answer;
one installs an `@interrupt` handler in the vector table, raises `int 0x40`
three times, and checks both the count the handler kept and that the
interrupted code got its registers back. Bytes that look right are not evidence
that real-mode code runs.

## A complete boot sector

```mettle
@naked fn _start() {
    asm {
        bits 16
        cli
        xor ax, ax
        mov ds, ax
        mov es, ax
        mov ss, ax
        mov sp, 0x7c00
        sti
        call main
        cli
    halt:
        hlt
        jmp halt
    }
}

fn putchar(c: int16) -> int16 {
    asm {
        mov ax, {c}
        mov ah, 0x0e
        mov bx, 7
        int 0x10
    }
    return c
}

fn main() -> int16 {
    var i: int16 = 0
    while (i < 5) {
        putchar((int16)(65 + i))
        i = (int16)(i + 1)
    }
    putchar(13)
    putchar(10)
    return 0
}
```

```bash
mettle boot.mettle --target i8086-none --image-base 0x7c00 --emit-flat boot.bin
```

512 bytes, signed, and it prints `ABCDE`.

## RISC-V

`riscv64-none` and `riscv32-none` take inline assembly, `volatile`, `@naked`
and `@interrupt` in RISC-V's own terms, and add boards. [RISC-V](riscv.md) is
the guide, with a first program, the instruction set and the calling
conventions.

### Inline assembly

An `asm` block in a RISC-V function holds RISC-V assembly, one statement per
line, with the bindings of [Operand bindings](#operand-bindings):

```mettle
asm {
    lw t0, {n}
    add t0, t0, t0
    sw t0, {total}
}
```

Write registers by ABI name (`a0`, `sp`) or as `x0` to `x31`, memory operands
as `offset(register)`, and CSRs by name (`mstatus`, `mtvec`) or number. The
assembler takes every instruction of the image's ISA, the compressed ones by
their own names, the standard pseudo-instructions, and directives such as
`.word`, `.balign` and `.option`. A `#` comment must not hold a quote or a
brace, so write such a comment with `//`.

Labels are local to the block, and a jump or `call` to any other name reaches
the Mettle function or global of that name. A binding is a memory operand:
`lw a0, {count}` loads a variable and `la a0, {buffer}` takes its address. The
assembler may use `t5` and `t6`, so keep no value in them across a store to a
global or a jump to a symbol. A block may change the caller-saved registers
and `ra`, and must give back `sp`, `s0` to `s11`, `gp` and `tp`.

A `@naked` RISC-V function has no prologue, no frame and no epilogue. Its body
is `asm` blocks only. It finds its arguments in `a0` to `a7`, leaves its
result in `a0` and returns by itself. Only globals can be bound.

### Boards and startup

A board is a Mettle module, `stdlib/std/board/<name>.mettle`, and `--board
<name>` compiles it into the image. These three exist:

```text
qemu-virt   QEMU virt, RV32 and RV64        image in RAM at 0x80000000
sbi         any machine with SBI firmware   image in RAM at 0x80200000
sifive-e    QEMU sifive_e, RV32             flash at 0x20400000, 16 KiB RAM
```

Build an image and run it on QEMU:

```bash
mettle app.mettle --target riscv32-none --board qemu-virt --emit-flat app.bin
qemu-system-riscv32 -M virt -bios none -nographic \
    -device loader,file=app.bin,addr=0x80000000,force-raw=on
```

Each board's `_start` jumps to `mettle_bare_start` in `std/rt/bare`, the
startup every board shares. It parks every hart but hart 0, sets `sp`, points
`mtvec` at a default trap handler, copies the initial data to RAM, clears the
zero-initialized data and calls `main`. `main`'s result goes to
`mettle_board_exit`. The default trap handler prints `trap` and the code from
`mcause` and stops the board with status 222. A program built without
`--board` has no startup code and starts at `main`.

`--isa` names the instruction set the image may use, such as `--isa
rv32imac_zba_zbb`. Without it the board's ISA applies, and without a board
`rv64imc` or `rv32imc`. [The instruction set](riscv.md#the-instruction-set)
lists the extensions.

A panic, a failed runtime check and a trap each print a report and stop the
board. `mettle_fault_hook(handler)` names a function that runs once, with
interrupts off, before the report of a panic or a failed check. Put there
what must not wait, such as turning a motor off.

### The board interface

A program built with `--board` calls the board's functions by name, with no
import and no declaration. A board that cannot provide one leaves it out, and
a program that calls it is refused by the function's name:

```text
mettle_board_putc(byte: uint8)
mettle_board_getc() -> int32
mettle_board_exit(status: int32)
mettle_board_time_us() -> int64
mettle_board_timer_at(us: int64)
mettle_board_timer_cancel()
mettle_board_timer_irq() -> int32
mettle_bare_put_bytes(chars: uint8*, n: int64)
mettle_bare_put_cstring(text: cstring)
```

`mettle_board_getc` returns the next byte received, or -1 when none waits.
`mettle_board_exit` never returns. `mettle_board_time_us` counts microseconds
from when the board's clock started, so only the difference between two
readings has a meaning. `mettle_board_timer_at` asks for an interrupt once the
clock reaches `us`. The interrupt stays pending until the program asks for a
later time or cancels, so a handler does one or the other every time.

On a board, `std/time` reads this clock, `std/random` seeds itself from it,
and `std/sync`'s locks spin. A board has no calendar, threads or `system`, and
a program that calls them is refused. `std/rt/bare` reads and writes the
machine CSRs with calls such as `mettle_csr_mcause()` and
`mettle_csr_write_mtvec(value)`, and inline assembly reaches the rest.

### Interrupts

The program's handler is one `@interrupt` function named `mettle_trap`, and
`mettle_board_trap_install()` points `mtvec` at it. An `@interrupt` function
takes no parameters, returns nothing, saves every register it changes and ends
with `mret`. Handlers do not nest. These calls control interrupts:

```text
mettle_board_trap_install()
mettle_board_irq_enable(source: int32)
mettle_board_irq_disable(source: int32)
mettle_board_irq_claim() -> int32
mettle_board_irq_complete(source: int32)
mettle_board_console_irq_enable()
mettle_board_console_irq_disable()
mettle_board_console_irq() -> int32
mettle_irq_enable()
mettle_irq_disable() -> int32
mettle_irq_restore(was_on: int32)
mettle_irq_wait()
mettle_irq_take()
```

In the handler, `mettle_board_irq_claim` gives the source, or -1 for an
exception, and `mettle_board_irq_complete` hands it back once it is dealt
with. Compare a claim with `mettle_board_timer_irq()` and
`mettle_board_console_irq()`, because each board numbers its sources its own
way. A console handler takes bytes until `mettle_board_getc` answers -1. `sbi`
has no console interrupt. `mettle_irq_take` waits with interrupts off for one
interrupt, runs its handler and returns.

```mettle
@interrupt fn mettle_trap() {
  var source: int32 = mettle_board_irq_claim();
  if (source == mettle_board_timer_irq()) {
    next_tick = next_tick + 10000;
    mettle_board_timer_at(next_tick);
  }
  mettle_board_irq_complete(source);
}

fn main() -> int32 {
  mettle_board_trap_install();
  next_tick = mettle_board_time_us() + 10000;
  mettle_board_timer_at(next_tick);
  mettle_irq_enable();
  ...
}
```

On `qemu-virt` and `sifive-e` a source can have its own handler, entered
straight from the hardware: `mettle_trap_timer`, `mettle_trap_software` and
`mettle_trap_external`. The program still needs `mettle_trap` for exceptions.

### Floating point

No board turns a floating-point unit on by default. `float32` and `float64`
then run on routines written in Mettle (`stdlib/std/rt/softfloat.mettle`), and
an image carries only the routines its program reaches. Results follow IEEE
754, round to nearest even, and match an x86-64 build with two exceptions,
where the answer is the one a RISC-V F or D unit gives. A NaN result is the
positive quiet NaN, and a conversion to an integer that cannot hold the value
saturates.

With `f` in the ISA (`--isa rv32imafc`) `float32` uses F instructions. With `d`
as well (`--isa rv32imafdc`, which `qemu-virt` takes) `float64` uses D
instructions. The results are the same bits. Floats pass in integer registers
unless `--abi` names a hard-float convention such as `ilp32f` or `lp64d`
([Floating point and ABIs](riscv.md#floating-point-and-abis)).

### More than one hart

On a machine that starts every hart at reset, such as QEMU's `virt` with
`-smp 4`, every hart but hart 0 parks before it touches memory, and hart 0
runs `main` on the board's one stack. A board whose description says `harts:
1` leaves the park out, for a small core that has no `mhartid`. These calls
start a parked hart:

```text
mettle_board_hart_id() -> int32
mettle_board_hart_count() -> int32
mettle_board_hart_start(hart: int32, entry: fn(int32) -> void, stack_top: uint8*) -> int32
```

`mettle_board_hart_count` returns 1 on every board but `qemu-virt` and `sbi`.
`mettle_board_hart_start` runs `entry(hart)` on the parked hart with `sp` at
`stack_top`, in memory the program owns. It returns 0 when the hart has
started, -1 for a hart that does not exist, hart 0 or a bad stack, and -2
while the hart still runs an earlier entry. When `entry` returns, the hart
parks again. The timer, the interrupt controller and console input serve hart
0 only. On `qemu-virt` the start needs the A extension (`--isa rv32imac`).

`volatile` does not order memory between harts. Use the atomics of `std/sync`,
built with A, or a `fence` in an asm block. Whatever a hart wrote before
`mettle_board_hart_start` is visible to the started hart.

### How deep the stack goes

The compiler works out the deepest a board image's stack can go, for `main`,
each interrupt handler and each started hart, and makes the stack that large.
The rest of the RAM goes to the heap. A bound larger than the board's
`stack_size` is a compile error:

```text
Error: RISC-V lowering failed: the stack needs 8048 bytes (main 8016 through main -> fill, an interrupt 32) and the board gives 6144
```

A recursion, a jump the compiler cannot follow or a handler that turns
interrupts back on has no bound. Such a program builds with the board's stack,
and `--stack-check` refuses it. `--stack-map FILE` writes the bound of each
context and its deepest path.

### A board on the SBI

`--board sbi` builds a payload for the SBI firmware that starts a Linux-class
RISC-V machine, such as OpenSBI. The program runs in supervisor mode:

```bash
mettle app.mettle --target riscv64-none --board sbi --emit-flat app.bin
qemu-system-riscv64 -M virt -bios default -kernel app.bin -nographic
```

The image is linked at `0x80200000` on RV64 and `0x80400000` on RV32.
`--emit-elf app.elf` writes it as ELF as well, and `--image-base` moves it for
a firmware that jumps elsewhere. `mettle_board_timebase_hz`,
`mettle_board_memory_base` and `mettle_board_memory_size` read the device
tree. The SBI reset carries only whether the program failed, so print a status
that must be seen.

### Your own board

A soft core or a chip with no board module needs a board file of your own.
Save this file as `my_board.mettle`, change the numbers, and give its path to
`--board` (`--board my_board.mettle`):

```mettle
import "std/board_desc";
import "std/boardkit";

const BOARD: BoardDesc = {
  name: "my-board",
  widths: [32, 64],
  load_base: 0x80000000,
  ram_base: 0x80000000,
  ram_size: 0x8000000,
  stack_size: 0x10000,
  isa: ["rv32imc", "rv64imc"]
};

export fn mettle_board_putc(c: uint8) {
  var uart: volatile uint8* = (volatile uint8*)0x10000000;
  *uart = c;
}

export fn mettle_board_exit(status: int32) {
  boardkit_park();
}

@naked export fn _start() {
  asm {
    j mettle_bare_start
  }
}
```

A board file can also define `mettle_board_getc` and `mettle_board_time_us`.
`boardkit_clint_time_us(base, hz)` reads a CLINT's timer, and `boardkit_park`
stops the hart in a `wfi` loop. A chip with very little RAM can add `harts: 1`
and `crash_report: "trap"` for a smaller image.

### The memory map

A board module declares its description as one literal of the struct in
`stdlib/std/board_desc.mettle`, and the compiler reads it before it lays out
the program. Every value must be a literal, and addresses and sizes are
multiples of 16:

```mettle
const BOARD: BoardDesc = {
  name: "my_board",
  widths: [32],
  load_base: 0x20000000,
  ram_base: 0x80000000,
  ram_size: 0x4000,
  isa: ["rv32imac"]
};
```

These are the fields:

```text
name  widths  load_base  ram_base  ram_size  stack_size
container  uf2_family  header  header_entry_word  header_stack_word
read_base  isa  isa_max  privilege  rv32_base  chip  core
harts  flash_size  crash_report  trap_align
```

`name` is the board's name in messages. `widths` lists the widths it runs,
`[32]`, `[64]` or `[32, 64]`, and both by default. `load_base` is where the
image's code and constants go, flash on a microcontroller and RAM on a machine
that loads the whole image. `ram_base` and `ram_size` give the writable
memory, and the stack takes `stack_size` bytes at its top, 4096 by default.

`container` is `"raw"` by default, or `"uf2"` for a boot ROM that takes UF2
files, and then `uf2_family` gives the family id each block carries.
`header` lists up to 16 words that come first in the image, such as a boot
ROM's magic number. `header_entry_word` and `header_stack_word` name the
header words the compiler fills with the address of `_start` and with the
top of the stack.

`read_base` is a second address where the same flash appears, for a chip that
fetches instructions at `load_base` and reads data at another address.
Constants and the initial values of globals are then read through
`read_base`.

`isa` is the instruction set the chip runs, one string per width, such as
`["rv32imac_zba_zbb"]`, and `rv32imc` and `rv64imc` by default. `isa_max`
is the most the chip can run, when `--isa` may name more than `isa`.
`privilege` is `"machine"` by default, or `"supervisor"` for a program that
runs under SBI firmware. `rv32_base` moves an RV32 image to that address
inside the RAM. `chip` names the chip, and an import of X then prefers
`X.<board>.mettle`, then `X.<chip>.mettle`, then `X.bare.mettle`, then
`X.riscv.mettle`, then `X.mettle`. `core` names the core whose timing
`--release` uses, `"generic"` or `"hazard3"`.

`harts: 1` gives a start-up that reads no `mhartid` and parks no other hart.
`flash_size` is the size of the flash. `crash_report` picks the report a
build without `--release` gets, `"full"`, `"addresses"` or `"trap"`; a board
with under 16 KiB of RAM or 64 KiB of flash gets `"addresses"` by default.
`trap_align: 256` is for a chip that takes traps only through a vectored
table on a 256-byte boundary. The crash report of a build without `--release`
then installs such a table.

When `load_base` lies in the RAM, as on `qemu-virt`, the image is one region.
When it does not, as on `sifive-e`, the initialized data follows the code in
the file and the startup copies it to RAM. Zero-initialized data stays out of
the file. The heap runs from the end of
that data to the bottom of the stack. `--image-base` overrides `load_base`.

The compiler defines these symbols, and an asm block names them like a
global:

```text
__mettle_data_load
__mettle_data_start   __mettle_data_end
__mettle_bss_start    __mettle_bss_end
__mettle_heap_start   __mettle_heap_end
__mettle_stack_top
```

### A board in a package

A package can carry a board at `board/<name>.mettle` under its root, and
`--board <name>` finds it through the `mettle.deps` files seen from the main
source file:

```text
hal=../hal/src
```

The stdlib's boards come first, so a package cannot replace `qemu-virt`,
`sifive-e` or `sbi`. Two packages with the same board are an error that names
both files. A board may name its chip with `chip: "my_chip"`, and `import "X"`
then takes `X.<board>.mettle`, `X.<chip>.mettle`, `X.bare.mettle` or
`X.riscv.mettle` when one exists ([On a board](modules.md#on-a-board)).

### What has run where

`qemu-virt` and `sbi` have run on QEMU's `virt` at both widths, and
`sifive-e` on `sifive_e`.
