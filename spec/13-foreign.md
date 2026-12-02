# 13. Foreign interface and machine access

```ebnf
extern-declaration = "extern" ( extern-function | extern-variable | extern-kernel ) ;
extern-function = "fn" name "(" [ parameters ] ")" [ ( "->" | ":" ) type ]
                  { effect-clause } [ "=" string-literal ] { effect-clause } end ;
extern-variable = "var" name ":" type [ "=" string-literal ] end ;
extern-kernel = "kernel" [ kernel-attributes ] name "(" [ parameters ] ")" end ;
asm-block = "asm" "{" ? target assembly text, to the matching } ? "}" ;
```

## 13.1 extern

`ffi.extern.function` `extern fn` declares a function defined outside the
program, with the calling convention of the target platform. Its symbol is
its name, or the string after `=`. It has no body.

```mettle run
import "std/io";

extern fn c_strlen(s: cstring) -> int64 = "strlen";

fn main() -> int32 {
  println("{c_strlen("four")}");
  return 0;
}
```

```text
4
```

```mettle reject E0002
extern fn f() -> int32 { return 1; }

fn main() -> int32 {
  return f();
}
```

`ffi.extern.link` Two `extern` declarations of one name with different
symbols are ill-formed. An `extern` whose symbol no linked object provides
fails at link time, which is not a static error.

```mettle reject E0003
extern fn c_print(s: cstring) -> int32 = "puts";
extern fn c_print(s: cstring) -> int32 = "printf";

fn main() -> int32 {
  return 0;
}
```

> `mettle` links no C runtime. The symbols available by default are its own
> runtime's plus the platform's system libraries
> ([c-interop.md](../docs/c-interop.md)). `sqrtf` resolves and `sqrt` does
> not.

`ffi.extern.variable` `extern var` declares a variable defined outside the
program. It has a type and no initializer.

```mettle reject E0002
extern var counter: int32 = 5;

fn main() -> int32 {
  return counter;
}
```

```mettle reject E0002
extern var counter;

fn main() -> int32 {
  return 0;
}
```

`ffi.extern.mismatch` A declaration whose parameter or result types differ
from the definition's is undefined behaviour when called
(`beh.undefined.extern`).

`ffi.extern.variadic` `..` after the last parameter of an `extern fn`
declares a C variadic function. A variadic argument narrower than 32 bits
becomes `int32`, and a `float32` becomes `float64`.

```mettle run
import "std/io";

extern fn c_printf(format: cstring, ..) -> int32 = "printf";

fn main() -> int32 {
  var small: int8 = -4;
  var f: float32 = 1.5;
  c_printf("%d %.2f %s\n", small, f, "end");
  return 0;
}
```

```text
-4 1.50 end
```

`ffi.variadic.define` A Mettle function may take `name: ..` as its last
parameter. Inside it `name` is a `uint64[]` with one slot per argument.

```mettle run
import "std/io";

fn count(first: int32, rest: ..) -> int64 { return rest.length; }

fn main() -> int32 {
  println("{count(1, 2, 3.0, "four")}");
  return 0;
}
```

```text
3
```

## 13.2 Crossing types

`ffi.type.string` A string literal converts implicitly to `cstring`. A
run-time `string` is not terminated and converts by copying.

```mettle run
import "std/io";
import "std/mem";

extern fn c_strlen(s: cstring) -> int64 = "strlen";

fn main() -> int32 {
  var word: string = "ab{12}";
  var copy: cstring = cstr(word, &malloc);
  println("{c_strlen(copy)} {c_strlen("xyz")}");
  free(copy);
  return 0;
}
```

```text
4 3
```

`ffi.type.struct` A struct passed or returned by value across the boundary
follows the target platform's C ABI for a C struct with the same fields. Its
layout is that of `type.struct.layout`.

`ffi.export.symbol` `export fn` makes a function callable from outside under
its own name with the platform calling convention.

```mettle run
import "std/io";

export fn add_two(a: int32, b: int32) -> int32 { return a + b; }

fn main() -> int32 {
  println("{add_two(20, 22)}");
  return 0;
}
```

```text
42
```

## 13.3 syscall

`ffi.syscall.call` `syscall(n, args...)` executes the target's system call
instruction with number `n` and gives the kernel's result as an `int64`. An
argument is an integer, `bool`, `char` or pointer. The number of arguments
is limited by the target: 6 on Linux, 15 on Windows.

```mettle run os=linux
var message: string = "hi\n";

fn main() -> int32 {
  syscall(1, 1, message.chars, 3);
  return 0;
}
```

```text
hi
```

```mettle reject E0003
fn main() -> int32 {
  var n: int64 = syscall(1, 2.5);
  return (int32)n;
}
```

## 13.4 asm

`ffi.asm.block` An `asm` block inserts target instructions. `{name}` inside
it denotes the storage of a variable. The block may read and write the
variables it names, any memory reachable by address, and any register the
calling convention does not preserve; it must restore the preserved ones.

```mettle run
import "std/io";

fn answer() -> int64 {
  var a: int64 = 40;
  asm {
    mov rax, {a}
    add rax, 2
    mov {a}, rax
  }
  return a;
}

fn main() -> int32 {
  println("{answer()}");
  return 0;
}
```

```text
42
```

```mettle reject none
fn main() -> int32 {
  asm {
    frobnicate rax
  }
  return 0;
}
```

> The example assumes an x86-64 target. `mettle` assembles Intel syntax for
> x86 and GNU syntax for AArch64, and PTX text in device code
> ([bare-metal.md](../docs/bare-metal.md)).

`ffi.asm.barrier` An implementation does not move a memory access across an
`asm` block or assume the value of a variable the block names.

`ffi.naked.body` The body of a `@naked` function consists of `asm` blocks
only. The implementation adds no prologue or epilogue.

```mettle reject none
@naked fn bad() -> int32 {
  return 1;
}

fn main() -> int32 {
  return bad();
}
```
