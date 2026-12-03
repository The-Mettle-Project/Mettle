# Linker and build pipelines

Which linker runs for each `--build` combination, so a bug report lands in the
right subsystem.

## The pipelines

| Command | Codegen output | Link step | In-tree |
|---------|----------------|-----------|---------|
| `--build` on Linux | ELF `.o` | Internal ELF linker in `src/linker`, falling back to `ld` and then `gcc` | Yes |
| `--build` on Linux with `-l`, `--shared`, or `--export-dynamic` | ELF `.o` | Internal ELF linker only, no fallback | Yes |
| `--build` on Linux with `--link-arg` | ELF `.o` | `gcc -nostartfiles`, because the arguments need driver parsing | No |
| `--build --target riscv64-linux` or `riscv32-linux`, on any host | RISC-V ELF `.o` | Mettle's RISC-V linker, `src/linker/riscv_link.c`, with no fallback | Yes |
| `--build` with the hosted build on Linux (`make HOSTED=1`) | ELF `.o` | `cc` against glibc, `-l`, `-L` and `--link-arg` passed through | No |
| `--build --linker internal` on Windows | COFF `.obj` | Internal PE linker in `src/linker` | Yes |
| `--build --linker gcc` on Windows | COFF `.obj` | `gcc -nostartfiles` | No |
| `--build --linker msvc` on Windows | COFF `.obj` | `link.exe` | No |

`--linker` applies on Windows. On Linux, `--build` always goes through the ELF
object backend.

The Linux path merges the owned runtime objects and the program's own in
`src/linker`, entry `_start`, dead sections dropped. No libc, no C startup
files. It falls back to `ld` and then to the compiler driver, and goes straight
to the driver when `--link-arg` is present, because those arguments are written
for a driver.

The RISC-V Linux path links the program's object and any objects named with
`--link-arg` into a static executable. It runs no outside tool. See
[RISC-V Linux](compilation.md#risc-v-linux).

A link that names a shared library, emits one, or exports its symbols has no
fallback: `ld` and `gcc` would produce an image whose runtime this compiler
does not own, so the internal linker's failure is reported instead. See
[Shared libraries](shared-libraries.md).

The internal ELF linker links x86-64 and AArch64 objects, and the image
carries the machine its objects were built for. An AArch64 image loads at
0x400000 with its segments on 64 KB boundaries, which runs under 4 KB, 16 KB
and 64 KB kernel pages, and asks for `/lib/ld-linux-aarch64.so.1` when it
links a shared library. The linker applies the relocations a compiler emits
for the default code model: calls and branches, page and page offset pairs for
`adrp`, absolute and PC-relative data, and the `movz`/`movk` groups. A GOT load
becomes an address add, because every symbol the program reaches resolves
inside the image or to a PLT stub or copy. Thread-locals take the local-exec
form, and an initial-exec sequence is rewritten to it. The TLS block sits past
the 16-byte thread control block, rounded up to the block's alignment, which
is where glibc and the owned runtime both put it. A PLT entry is `adrp`, `ldr`,
`br` through its GOT slot, bound at load (`DF_BIND_NOW`).

An executable that `cc` links, hosted or through the `--link-arg` fallback,
exports none of its own symbols: the link passes a version script of
`{ local: *; };` unless `--export-dynamic` or `--shared` asks for exports. The
system linker otherwise exports any definition a linked library also names,
and the library binds to it in place of the C library's: a program's helper
named `dup` received `libcuda`'s file descriptor in `cuCtxCreate`, and the
default runtime's `pthread_self` gave `libcuda` a thread id where it expected
a `pthread_t`. The internal linker never exports a program symbol, so both
paths now behave alike.

## Triage

A bug that appears only under `--linker internal` points at `src/linker` and
the COFF output of the binary emitter. Internal linking correct and `gcc` or
`msvc` wrong points at command-line parity, startup, or default libraries in
`src/main.c`, which is cheaper to check than relocations.

Capture, for a report:

1. The full compiler and linker output, both streams.
2. The `.obj` or `.o` the compiler produced, from the same flags.
3. The exact `mettle` arguments, and the `gcc` or `link.exe` command line when
   one of those ran.

`objdump -x` or `llvm-readobj` over the object and the final image helps when
symbols or relocations are in question.

## Runtime symbols are overridable defaults

The bundled runtime objects put their symbols in the same flat namespace as
your program. `freestanding.o` alone defines around 330 C names, so any program
or stdlib module defining `strlen`, `exp`, or `malloc` would collide.

The internal linker treats a runtime object's definitions as defaults. A
definition from a program object replaces one from a runtime object, in either
arrival order. Two program definitions of one name remain an error, as do two
runtime definitions. `main.c` and `mtlc_api.c` mark which inputs are runtime
defaults.

Overriding does not reroute the runtime's own calls. A relocation whose own
object also defines the symbol binds locally, before the global table is
consulted, so `freestanding.o` keeps calling its own `strlen` when the program
supplies another.

The internal linker applies this rule itself. The hosted Linux build and the
macOS build carry it to the system linker: `tools/runtime_defaults.sh` (with
`objcopy`) on Linux and `tools/macho_weaken.c` on macOS make every definition
in the bundled `freestanding.o` and `freestanding_shared.o` weak, and leave
their undefined references strong. Without it, a program importing `std/math` or
`std/io`, which export `sqrt`, `abs`, `printf` and others under their C names,
fails under `cc` with "multiple definition". Under `--linker gcc` on Windows
the system linker still sees two strong definitions and rejects the link,
which is why new standard library names avoid the C ones: `std/conv` exports
`cstr_len`.

## Relocations to the internal linker

The object backend records relocations in `binary_emitter_map_relocation_kind`
in [binary_emitter.c](../src/codegen/binary_emitter.c). The internal linker
applies them in `link_apply_relocations` in
[relocation.c](../src/linker/relocation.c).

| Kind | AMD64 COFF type | Width |
|------|-----------------|-------|
| `BINARY_RELOCATION_REL32` (default) | `COFF_RELOC_AMD64_REL32` | 4 |
| `BINARY_RELOCATION_ADDR64` | `COFF_RELOC_AMD64_ADDR64` | 8 |
| `BINARY_RELOCATION_ADDR32NB` | `COFF_RELOC_AMD64_ADDR32NB` | 4 |
| `BINARY_RELOCATION_SECTION_REL32` | `COFF_RELOC_AMD64_SECREL` | 4 |

A COFF relocation type the linker does not support fails with a named error
from `link_apply_relocations`.

## ELF relocations

The ELF writer in [elf_emitter.c](../src/codegen/elf_emitter.c) maps the same
kinds to ELF x86-64 types and leaves resolution to `ld`.

| Kind | ELF x86-64 type | Implicit addend |
|------|-----------------|-----------------|
| `BINARY_RELOCATION_REL32` (default) | `R_X86_64_PC32` | -4 |
| `BINARY_RELOCATION_ADDR64` | `R_X86_64_64` | 0 |

The `-4` addend reproduces the field-end bias COFF `REL32` applies implicitly.
`ADDR32NB` and `SECTION_REL32` are COFF debug-table relocations with no ELF
counterpart, and the writer rejects them.

An AArch64 object maps its kinds to AArch64 types, each with an explicit
addend. The internal linker and `ld` both resolve them.

| Kind | ELF AArch64 type |
|------|------------------|
| `BINARY_RELOCATION_ARM64_CALL26` | `R_AARCH64_CALL26` |
| `BINARY_RELOCATION_ARM64_JUMP26` | `R_AARCH64_JUMP26` |
| `BINARY_RELOCATION_ARM64_ADR_PREL_PG_HI21` | `R_AARCH64_ADR_PREL_PG_HI21` |
| `BINARY_RELOCATION_ARM64_ADD_ABS_LO12_NC` | `R_AARCH64_ADD_ABS_LO12_NC` |
| `BINARY_RELOCATION_ARM64_LDST8_ABS_LO12_NC` to `LDST128` | `R_AARCH64_LDST8_ABS_LO12_NC` to `R_AARCH64_LDST128_ABS_LO12_NC` |
| `BINARY_RELOCATION_ADDR64` | `R_AARCH64_ABS64` |

## See also

- [Runtime model](runtime-model.md)
- [Compilation](compilation.md)
- [C interoperability](c-interop.md)
