# RISC-V

Mettle compiles ordinary programs for RISC-V Linux, and it also builds images
for boards. It needs no assembler, linker, C library or vendor SDK. There are
four targets:

```text
riscv64-linux   an ELF executable, a shared library or an object
riscv32-linux   an ELF executable, a shared library or an object
riscv64-none    a flat image for a board
riscv32-none    a flat image for a board
```

## A first program

```mettle
import "std/io";

fn main() -> int32 {
  var total: int64 = 0;
  for i in 0..10 { total = total + i * i; }
  println("sum of squares below 10: {total}");
  return 0;
}
```

For Linux, build an executable and run it under `qemu-riscv64`:

```bash
mettle --build --release hello.mettle --target riscv64-linux -o hello
qemu-riscv64 ./hello
```

```text
Built executable 'hello'
sum of squares below 10: 285
```

It is 1,312 bytes, static, and calls the kernel directly. `--release` turns
the optimizer on and the checks off.
[Checked and unchecked builds](#checked-and-unchecked-builds) lists the other
flags.

`mettle run` builds and runs it in one step. For a Linux target it starts the
program under `qemu-riscv64` or `qemu-riscv32`, the first it finds in
`~/.local/opt/qemu-user/bin` and then on `PATH`, and it stops with an error
that names the emulator when there is none:

```bash
mettle run --target riscv64-linux hello.mettle
```

It refuses `riscv64-none` and `riscv32-none`; for those, build a flat image
and boot it.

For a board, name the board with `--board` and ask for a flat image.
[Boards](#boards) lists the boards:

```bash
mettle --release hello.mettle --target riscv64-none --board qemu-virt --emit-flat hello.bin
qemu-system-riscv64 -M virt -bios none -display none -serial stdio -kernel hello.bin
```

```text
Wrote flat image 'hello.bin' at 0x80000000
sum of squares below 10: 285
```

The image is 544 bytes and holds the program, the startup code, the console
driver and the number formatting. Only what a program reaches is in its
image. The same program for `riscv32-none` is 584 bytes.

When `main` returns, the board stops the machine and QEMU exits with the
status `main` returned. A program that never returns, or waits for input,
keeps QEMU running. With `-serial stdio`, as above, Ctrl-C ends QEMU. With
`-nographic` in its place, Ctrl-C goes to the program as a byte on its
console, and Ctrl-A then X ends QEMU. A program waiting for a key keeps
waiting when its input ends.

The 32-bit targets take the same commands with `riscv32-linux`,
`qemu-riscv32`, `riscv32-none` and `qemu-system-riscv32`.

## Linux programs

`--build` makes a static executable that calls the kernel directly.
`main(argc, argv)` gets the arguments, and its result is the exit status.
`std/io`, `std/file`, `std/linux`, threads, `std/sync`, `std/time`,
`std/random`, sockets and `std/parallel` work at both widths, and `@parallel`
loops run on threads under `-O` or `--release`.

## The C library on Linux

A Linux program, and a program that `mettle translate` wrote, can call the C
formatted functions by name at both widths and every `--abi`: `printf`,
`fprintf`, `sprintf`, `snprintf`, `scanf`, `fscanf`, `sscanf` and their `v`
forms. They are written in Mettle in the runtime and take the conversions
that Mettle's own C library takes on the other targets. Output knows the
flags, the width, the precision, `*`, the sizes `hh`, `h`, `l`, `ll`, `j`,
`z`, `t` and `L`, and `d i u o x X c s p n f F e E g G`. A floating value
prints with every digit exact, rounded half to even. On RV32 `l`, `z` and
`t` read 4 bytes and `ll` and `j` read 8, where the RISC-V psABI puts them.
[Floating point and ABIs](#floating-point-and-abis) explains `--abi`.

The runtime also has `setjmp` and `longjmp`, which save the floating-point
registers when the instruction set has F or D, `strtod`, `atof`, `ungetc`,
the wide functions `wcslen` through `wcsstr` and `wmemcpy` through `wmemchr`,
`stdin()`, `stdout()` and `stderr()` from `std/c`, `strtol`, `strtoul`,
`strtoll`, `strtoull`, `strrchr`, `strncpy`, `fgetc` and `getc`, with `errno`
kept per thread.

[C objects and archives](#c-objects-and-archives) explains `--link-arg`.
A C object linked with `--link-arg` gets the same functions by their C names,
the C math functions `sin` through `fmaf`, the string, memory, stream and
heap functions the runtime has, and the POSIX thread and socket calls. Under
a hardware floating-point `--abi` the math functions take their arguments in
the float registers, as C passes them. A function the object defines itself
wins. On RV32 `malloc`, `memcmp`, `strncmp`, `fread`, `fseek`, `vsnprintf`,
`snprintf` and the `wcsn` and `wmem` functions take a 32-bit size, as C
passes it. The POSIX thread and socket calls whose runtime version takes a
64-bit integer are not given to a C object on RV32, and the link names them.
An object inside an archive gets none of these.

## C objects and archives

Calls follow the RISC-V psABI. `--link-arg` takes an object or a static
archive that gcc or clang built for the same width and calling convention:

```bash
riscv64-unknown-elf-gcc -march=rv64imac -mabi=lp64 -O2 -c util.c -o util.o
mettle --build main.mettle --target riscv64-linux --link-arg util.o -o app
```

The linker takes code built without `-fpic` and C thread-local variables in
the local-exec and initial-exec models. `-l name` finds `libname.a` in the
directories `-L` names, and `libname.so` when there is no archive. The linker
refuses `libgcc.a` and every C library, so put RV32's 64-bit division helpers
and the software floating point helpers of a soft-float `--abi` in an object
of your own when the C code calls them. A refused link names the object, the
symbol and the reason.

The start code sets `gp` to `__global_pointer$`, which the linker puts 2 KiB
past the start of `.data`. For a C object built with `-mrelax`, a static
executable without `--pie` reaches data and zeroed data within 2 KiB of `gp`
in one instruction: the linker drops the `lui` or `auipc` of the pair and
rewrites its `addi`, load or store to use `gp`. It also shortens a call to
`jal`, or to a 16-bit jump under the C extension, where the target is near.
[Position independent executables](#position-independent-executables) covers
`--pie`.

## C variadic functions

An `extern fn` that ends in `..` takes C variadic arguments on all four
targets and at every `--abi`, by name or through a function type that ends in
`..`. The extra arguments go in the integer registers and then on the stack,
as the psABI puts them. On RV32 a `float64` or `int64` takes two registers
and starts at an even one. Under a hardware floating-point `--abi`, a variadic
function with a float in its fixed part or result is called by name only, and
the build refuses a pointer to one.

`std/c` reads the slots of a Mettle `name: ..` parameter on every target, and
`va_native` hands them to C on RV64. An RV32 `va_list` packs 4-byte and 8-byte
slots by type, and the slots do not record types, so the link refuses
`va_native` on RV32 and says why. On `riscv32-linux` the formatted calls of
`std/c`, `printf`, `fprintf`, `sprintf`, `snprintf`, `scanf`, `fscanf` and
`sscanf`, and `assert_fail` pass the slots to the runtime's formatter, which
takes one 8-byte slot for each argument and reads 4 or 8 bytes of it as the
format says. On an RV32 board they stay refused, because the board's C
library reads a psABI `va_list`.

## Linking Mettle into a C project

`--emit-obj`, `--emit-lib` and `--emit-header` write an object, an archive
and a C header for a gcc or clang project, on any of the four targets. The
object holds the file's `export fn` and `export var` symbols and needs
nothing from outside. Each function and each variable has a section of its
own, `.text.name`, `.rodata.name`, `.data.name` or `.bss.name`, so a link
with `--gc-sections` drops the ones the program does not reach. A call
between two of them is a relocation, `R_RISCV_JAL` within 512 KiB and
`R_RISCV_CALL_PLT` past that. For a hard-float project, give its `--isa`
and `--abi`, which [The instruction set](#the-instruction-set) and
[Floating point and ABIs](#floating-point-and-abis) explain:

```bash
mettle lib.mettle --target riscv32-none --emit-lib lib.a --emit-header lib.h -o lib.o
```

## Shared libraries

`--build --shared` makes a shared library, and `-l` naming a shared library
makes a program that the system's `ld.so` loads:

```bash
mettle --build --shared lib.mettle --target riscv64-linux -o libacme.so
mettle --build app.mettle --target riscv64-linux -L. -lacme -o app
```

The library is `ET_DYN` with `DT_SONAME` (the file name, or `--soname`),
`.dynsym`, `.hash`, `.gnu.hash` and `PT_DYNAMIC`. It publishes the global
functions and variables of its objects, and the compiler's own `mettle_`
tables stay private. It holds no runtime: a function the library calls and
does not define, the runtime's included, is imported through a PLT and a GOT
slot with `R_RISCV_JUMP_SLOT`, and a C object built with `-fPIC` reaches an
imported variable through a GOT slot. `DT_SYMBOLIC` and `DF_BIND_NOW` are
set, so a name the library defines binds inside it, and the loader binds
every slot before the library runs. A variable the library publishes is
protected, so `ld.lld` refuses to give a C program a copy of it that the
library would not see. An address in data becomes an
`R_RISCV_RELATIVE` relocation, or an `R_RISCV_64` or `R_RISCV_32` against
the symbol when the library imports it.

The program stays `ET_EXEC` at its usual base, with `PT_INTERP`, `DT_NEEDED`
for each library a symbol comes from, and a PLT for the functions it calls.
`PT_INTERP` names `/lib/ld-linux-riscv64-lp64d.so.1`,
`/lib/ld-linux-riscv64-lp64.so.1`, `/lib/ld-linux-riscv32-ilp32d.so.1` or
`/lib/ld-linux-riscv32-ilp32.so.1` for the `--abi`, and `--dynamic-linker`
names another. `--rpath dir` records `DT_RUNPATH`. The program publishes
every symbol a library it names imports, so a Mettle library binds to the
program's runtime and there is one heap. `--export-dynamic` publishes all of
the program's globals.

A library built with `-l` names the libraries it imports from in
`DT_NEEDED`, so a library can call a second library.

The build refuses, by name, what it cannot do right, and says what to do
instead. Mettle code reaches a variable at a fixed place, so a library
cannot import a variable from Mettle code, and a program cannot read a
library's variable, which would need a copy relocation: call a function
that reads or writes it. A program cannot take the address of a library's
function; have the library return the pointer. The program owns its start,
its heap over `brk` and the thread pointer, so a library that needs
`libc.so` is refused. A library holds no thread-local storage, so link that
object into the program. `.init_array` and `.fini_array` are refused
because nothing runs them; export an init function and call it from `main`.
`--pie` does not combine with a shared library.

`tools/test-riscv-shared.py` checks the files by structure: every exported
name is found through both hash tables the way `ld.so` looks it up, every
call into the PLT reaches the jump slot of the function it names, and the
imports, exports, slots, relocations and calls equal what `ld.lld` links
from the same objects. `ld.lld` also links a C program against a Mettle
library.

The same tool runs the programs with a small loader written in Mettle,
`tests/riscv/linux/shared/loader.mettle`. It is built with `--pie` and put
at the `PT_INTERP` path under a prefix that `qemu-riscv64 -L` or
`qemu-riscv32 -L` reads. It maps each `DT_NEEDED` library, looks names up
through `.gnu.hash` or `.hash`, applies `R_RISCV_RELATIVE`, `R_RISCV_64`,
`R_RISCV_32` and `R_RISCV_JUMP_SLOT`, refuses any other relocation, and
jumps to the program's entry. At rv64 lp64, rv64 lp64d and rv32 ilp32 five
programs run through it with each hash table: a library with a C object
that calls back into the program, a library function called 200,000 times
through the PLT, function pointers made in a library, compared and called
in the program, library data reached through the GOT of a C object, floats
passed both ways, and a library that calls a second library. Each prints
what the same sources print linked statically, on RISC-V and on x86-64.

When glibc's `ld.so` for the ABI is in `$METTLE_RISCV_GLIBC`, or in
`/usr/riscv64-linux-gnu` where `gcc-riscv64-linux-gnu` installs it, the tool
runs the five programs under that `ld.so` too, and each prints the same.
Debian and Ubuntu ship RISC-V glibc for rv64 lp64d only, so the rv64 lp64
and rv32 ilp32 programs run under the test loader alone.

## Position independent executables

`--pie` builds a Linux executable that runs wherever the kernel loads it. A C
object in it must be built with `-fPIE`:

```bash
mettle --build app.mettle --target riscv64-linux --pie -o app
```

## The instruction set

The default set on Linux is `rv64imac` or `rv32imac`. On a board it is the
board's own, or `rv64imc` or `rv32imc` without a board. `--isa` names
another, and the compiler never emits an instruction the set lacks:

```bash
mettle --release app.mettle --target riscv32-none --board qemu-virt --isa rv32imac_zba_zbb_zbs --emit-flat app.bin
```

Ordinary code uses `m`, `zmmul`, `a`, `f`, `d`, `c` and its parts, `zcmp`,
`zba`, `zbb`, `zbs`, `zbkb`, `zicond`, `zfh`, `zfinx`, `zdinx` and `v`. Asm
blocks also take the crypto, carry-less, half-precision, supervisor and cache
instructions. The compiler refuses `zfa`, `zacas`, `zabha`, `ztso`, `q`, `h`,
`p`, vendor `x` names, D without F and Linux with `e`. Without `m`,
multiply and divide call routines on RV32 and RV64 alike, with the results
the instructions give for division by zero and overflow. Without `a`, a
board's atomics hold on one hart only.

## Floating point and ABIs

Without `f`, floats are computed by routines written in Mettle. With `f`, and
`d` for `float64`, the floating-point unit does the work with the same bits.
`zfinx` and `zdinx` use the integer registers. The C math functions come from
`std/rt/libm`, written in Mettle. On 3000 inputs each, `sqrt`, `fabs`,
`floor`, `ceil`, `trunc`, `round`, `exp2`, `log`, `fmod`, `copysign`, `fmin`
and `fmax` give the same bits as glibc. `cbrt` differs by up to 3 units in
the last place and `tanh` by up to 2. The other functions and every `float32`
form differ by at most 1.

`std/fenv` reads, tests and clears the five floating-point exception flags
and gets and sets the rounding mode. It gives the same results with
hardware F and D and with software floats. A module beside the main file
can import it. When a module from a package or an import directory imports
it, import it in the main file too.

`--abi` picks the calling convention for code that C can reach:

```text
ilp32, lp64     floats in integer registers (the default)
ilp32f, lp64f   float32 in fa0 to fa7
ilp32d, lp64d   float32 and float64 in fa0 to fa7
ilp32e, lp64e   integer registers, with the E base
```

Calls between Mettle functions in an image can use the float registers whatever
`--abi` says. With `f` a `float32` argument or result can travel in `fa0` to
`fa7`, and with `d` a `float64` can too, on RV32 as on RV64. The compiler
counts the moves between integer and float registers each way and picks the
float registers for an argument or result only where they save both cycles and
bytes. A struct argument or result stays in integer registers or memory,
including a struct of one or two floats. Calls through a function pointer or a closure
decide once for every function type, so a pointer of one type calls each
function of that type the same way. An exported function, an interrupt handler
and every function of an object file keep the convention `--abi` names. Calls
through pointers keep it too when a pointer of a type with floats crosses to C,
an exported function or a C function names such a type, or the program makes
such a pointer from an integer. A function pointer with floats that C or
assembly code builds and Mettle calls is not supported.
`METTLE_RISCV_INT_FLOAT_ARGS=1` turns the float registers off between Mettle
functions.

## Size or speed

`--objective` picks what `--release` optimizes for: `balanced`, the default,
`size` or `speed`. `--core generic` or `--core hazard3` picks the timing
model. `--pgo-gen` and `--pgo-use` work as on x86-64
([Profile-guided optimization](pgo.md)).

`--profile-runtime`, `--profile-blocks` and `--profile-runtime-ops` work as on
x86-64 on Linux. On a board the program prints the profile on the board's
console at exit. A board has no clock the runtime reads, so its profile
counts calls, blocks and operations and gives no times.

## Vectors

`v` and the `zve*` subsets in `--isa` let `--release` vectorize maps, copies,
fills, sums, dot products and searches on the board targets. One image runs
on any VLEN, and float results equal the scalar ones. A loop in another shape
runs as scalar code, and `@simd!` fails and names the shape.

## Debugging

`--emit-elf <file>` beside `--emit-flat` writes an ELF file of the same
image, and `-g` adds DWARF. Start QEMU stopped, connect `gdb-multiarch` to
port 1234, and set breakpoints by file and line. A build with `-g` and
without `-O` or `--release` prints every local. An optimized build prints an
integer, pointer or floating point local or parameter wherever a register or
a stack slot holds its value, a 64-bit one on RV32 wherever both halves are
known, a struct local while a call that takes its address runs, and
`<optimized out>` elsewhere. A call the optimizer inlined shows as a frame of
its own in `bt`, with the inlined function's locals:

```bash
mettle -g tests/riscv/debug/chain.mettle --target riscv32-none --board qemu-virt --emit-flat chain.bin --emit-elf chain.elf
qemu-system-riscv32 -M virt -bios none -display none -serial stdio -monitor none -kernel chain.elf -s -S
gdb-multiarch chain.elf -ex 'target remote :1234'
```

## Explain

`mettle explain` reports what the optimizer did with each loop and call.
`--annotate-asm` prints each source line with its instructions and their
cycles ([Explain](explain.md#risc-v)):

```bash
mettle explain hello.mettle --target riscv32-none --board qemu-virt
mettle hello.mettle --target riscv32-none --board qemu-virt --emit-flat a.bin --annotate-asm
```

## Checked and unchecked builds

A build without `--release` checks pointers for null and indexes against the
length of a fixed-size array or slice:

```text
no flag, -O0       optimizer off   checks on
-O                 optimizer on    checks on
--release          optimizer on    checks off
--release --safe   optimizer on    checks on
```

A failed check prints `Fatal error:` and the cause, and stops with status 1.
An integer division or remainder by zero stops the program in every build:
on Linux it prints `Fatal error: integer divide by zero` to standard error and
exits with status 136, as x86-64 does, and on a board it fails like a check,
or stops at an `ebreak` in a `--release` image. The most negative value
divided by -1 gives itself with remainder 0.
`--safe` also catches a use after free, a second `free` and an access outside
a heap block, at 32 bytes per allocation. It does not cover stack and global
arrays or a program that starts a thread. The build prints a note that says so.

## When a program dies

A build without `--release` prints the file, line and calls where a panic, a
failed check, a board trap or a Linux fault happened:

```text
panic: too deep
  --> deep.mettle:3 in level3
Stack trace:
  #0 level3 at deep.mettle:3 (0x0000000080000870)
  #1 level2 at deep.mettle:9 (0x000000008000087E)
```

A Linux program that faults exits with 128 plus the signal number. A stack
overflow on Linux gives no report. `--release -s` keeps the report and
`--no-crash-report` drops it. It adds about 1.5 KB to an image.

## Smaller reports

`--crash-report=addresses` makes a board print one line of hex words, and
`mettle --decode-crash IMAGE` turns that line into the full report.
`--crash-report=trap` makes a failed check execute `ebreak`, and the board
stops with status 64 plus the kind of check.

```bash
echo '! 268 101 27c 28e 8e' | mettle --decode-crash null.bin
```

## Boards

A board is a Mettle module under `stdlib/std/board/` with the startup code,
the console, the clock, the way to stop and the chip's memory map.
`--board <name>` compiles it in:

```text
qemu-virt   QEMU virt, both widths
sifive-e    SiFive E31 as QEMU models it
sbi         a machine whose firmware implements the SBI, in supervisor mode
```

A board module also declares a board description, a literal of the struct in
`stdlib/std/board_desc.mettle`. Its fields set the memory map and the image
format. `header` lists the words that come first in the image, as a boot ROM
asks, and `container` set to `"uf2"` writes UF2 when the file name ends in
`.uf2`. Any board writes Intel HEX for a name that ends in `.hex`.

`print` and `println` from `std/io` write to the board's console. Strings,
`std/mem` and `new` work, and the heap is the RAM the image and the stack
leave free. `qemu-virt` and `sbi` can start a second hart, and `sifive-e`
runs one. [Bare metal](bare-metal.md#risc-v) covers the board functions,
interrupts, more than one hart and how to write a board.

An image built with `--image-base` and no board has no way to stop. A call to
`exit` stops the build with an error that asks for a board. An `abort`, which
the runtime's string builders reach when `malloc` returns null, runs `ebreak`.

## What has run where

QEMU's `virt` machine has run every board test, the language's test suite and
Linux executables at both widths, and QEMU's `sifive_e` the board tests.

## Stack depth

`--stack-map <file>` writes how deep the stack can go in `main`, each
interrupt handler and each hart, and sizes the board's stack to fit.
`--stack-check` refuses an image with no bound
([How deep the stack goes](bare-metal.md#how-deep-the-stack-goes)). On Linux
the file gives the depth of the main thread from `_start` and a line for each
function the program passes to `CreateThread`, `pthread_create` or a
`@parallel` loop, with the depth of a thread that starts there. Where the
size of that thread's stack is known, the line shows it, and a thread that
can need more stops the build.

## How it compares

Each number is a geometric mean, over the programs of a set, of the bytes or
the cycles of Mettle's `--release` build divided by those of one C build.
Below 1.00 Mettle is smaller or faster:

```
Programs                    Against     RV32 size  RV32 time  RV64 size  RV64 time
Embench-IoT, 13             gcc -O2          0.77       0.89       0.76       0.89
Embench-IoT, 13             clang -O2        0.87       0.95       0.89       0.95
CoreMark, 3 kernels         gcc -O2          0.80       0.98       0.73       0.90
CoreMark, 3 kernels         clang -O2        0.82       0.93       0.77       0.85
```

<sub>Measured against gcc 14.2.0 (riscv64-unknown-elf) and clang 20.1.8, both freestanding and linked by ld.lld. Size is the code and data of the program and of the library routines it links, on both sides. Time is cycles counted by a simulator of a generic core, and no board ran these programs. Every image returns what the x86-64 build returns.</sub>

On CoreMark Mettle takes fewer cycles than gcc -O2 on RV32 and on RV64.
The state machine takes 1.00 times the cycles of gcc -O2 on RV32 and 0.99
times on RV64. The list kernel takes 0.96 and 0.96, and the matrix
kernel 0.98 and 0.76.

The other three sets are the project's own programs. The optimizer was tuned
on the first, the second was studied after the optimizer was written, and the
optimizer has not been tuned on the third:

```
Programs                    Against     RV32 size  RV32 time  RV64 size  RV64 time
Tuned on, 16                gcc -O2          0.54       0.81       0.71       0.86
Held out, then studied, 8   gcc -O2          0.81       0.64       0.85       0.79
Not tuned on, 8             gcc -O2          0.86       0.91       0.79       0.89
```

Over Embench-IoT on RV32, `--objective size` is 0.70 times the bytes of
gcc -Os, and `--objective speed` takes 0.80 times the cycles of gcc -O2.

## What doesn't work yet

These flags do not apply to a RISC-V target, and the build stops with an
error that says why:

```text
--debug-hooks  --tracy  --linker gcc  --linker msvc  --native-heap
--check-deadlines  --check-tasks
on a board:  --shared  --export-dynamic  -l
```

`--debug-hooks` talks to the debug adapter through the host runtime. Debug a
RISC-V program with `-g` and gdb. `--tracy` links the Tracy client, a C++
library. Mettle's own linker links every RISC-V program. `--native-heap`
swaps the allocator for `std/alloc`, and every RISC-V allocation goes through
the runtime's own heap. A flat image has no loader for a shared library.
The RISC-V runtime has no deadline counter and no check for a stack pointer
handed to a task, so `--check-deadlines` and `--check-tasks` stop the build.
`--report-deadlines` prints the proven cost of each path.

A `@rule` over the `Machine` stops the build, because the RISC-V backend gives
rules no frame, spill or loop record to read. Rules over the program, its types
and its borrows run as they do on x86-64.

A `@parallel` loop on a board runs on one thread. Only the test loader has
run a shared library or a dynamic program built for rv64 lp64 or rv32 ilp32.
Mettle has no thread-local variables on any target. C objects linked into a
Linux program can have them.

## Where to read more

[Bare metal](bare-metal.md#risc-v) covers inline assembly, `@naked`,
`@interrupt`, startup, the board interface and more than one hart.
[Compilation](compilation.md) lists every option.
