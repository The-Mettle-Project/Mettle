# Modules and imports

A module is a source file. The compiler starts from one entry file, walks its
imports, and lowers the whole graph into one program. You do not compile
imported files separately.

## Importing

```mettle
import "std/io";
import "lib/helper";
```

A plain import adds the module's public declarations to the current file's
global scope. `import` appends `.mettle` when the path has no extension.

### Namespaced

```mettle
import "lib/helper" as h;
```

```mettle
println("{h.thrice(14)}");
```

The alias is a compile-time namespace and reaches public members only. A
public function's private helper is still compiled, under an internal name,
and `h.secret()` does not resolve.

Exported enum variants are namespace members too, so `status.NotFound` works
after `import "http_status" as status`. The enum's own name reaches them as
well, as `status.Code.NotFound`, and a `match` arm may name either form:

```mettle
import "lib/open" as open;

match (open.make(3)) {
  case open.Square(w): { println("square {w}"); }
  case open.Shape.Circle(r): { println("circle {r}"); }
  default: { println("other"); }
}
```

An alias reaches through a module's own aliases, so `gfx.handle.Handle` names
the `Handle` that `lib/gfx` imported as `handle`. A type name with a path works
everywhere a type does, `sizeof(gfx.Buffer)` included.

### One module, one set of declarations

However a module is reached, its declarations exist once. A struct imported as
`handle.Handle` in one file and as `Handle` in another is one type, and a
function that a library returns through its own alias takes the same type the
importer names:

```mettle
import "lib/gfx" as gfx;
import "lib/handle" as handle;

var h: handle.Handle<gfx.Buffer> = gfx.first();
```

Inside a module, its own names mean what they say whichever form its importer
picks: `Error.Backend` and the bare `Backend` both resolve in a library that
`main` imports as `errors`.

A module's private functions stay callable as methods from inside it. When
`lib/stack` exports `Stack` and `Stack_push__ptr`, and `push` calls the
private `s->bump()`, a file that imports only `Stack` and `Stack_push__ptr`
still compiles. A file that calls a method its imports do not give it gets:

```text
error[E0003]: 'Counter.bump' exists in 'lib/plain.mettle', and this file does
not import it; export it there, and name it in a selective import
```

### Selective

```mettle
import { twice } from "lib/helper";
```

Exactly the named top-level declarations enter the global scope. The names
must be declarations; import an enum and its variants come with it.

Selecting a name the module does not export is an error, and the message
carries the import chain. The resolver still pulls in whatever the selection
depends on, functions it calls, globals it reads, types in its signature, and
gives those internal names.

### Platform guards

```mettle
import "std/net" if windows;
import "std/net_posix" if posix;
```

The guard is `windows`, `linux`, `macos`, or `posix`, which means Linux or
macOS. An import for another platform is dropped before the path is resolved,
so that file need not exist on this machine. Guards work on all three import
forms.

Four more guards pick a CPU: `x86_64`, `aarch64`, `riscv64` and `riscv32`.
They are for data that differs by architecture, such as Linux system call
numbers. The RISC-V guards also hold on a board:

```mettle
import "std/linux_sys_x86_64" if x86_64;
import "std/linux_sys_aarch64" if aarch64;
```

A `std/` import without an extension picks the platform's file when one
exists: `std/io.linux.mettle` on Linux, and on macOS `std/io.macos.mettle`
first, then the Linux file. With the Metal GPU provider (the default on
macOS, or `--gpu-provider=metal`), `std/gpu` resolves to
`std/gpu.metal.mettle`.

### Embedding a file

`import_str` reads a file at compile time and embeds its bytes as a `string`:

```mettle
var page: string = import_str "lib/data.txt";
```

It may appear anywhere a string literal may. The value has `.chars` and
`.length`, and the bytes are nul-terminated so they can cross to C.
`import_str` uses the path exactly as written and adds no extension.

The path may be any text the compiler already knows, so a table can name the files:

```mettle
const SHADERS: string = "shaders";
const LIT: string = import_str "{SHADERS}/lit.glsl";

comptime for s in SOURCES.rows {
  const ident("SRC_", s.name): string = import_str s.path;
}
```

Parentheses take a longer expression: `import_str (SHADERS + "/lit.glsl")`.

## Exporting

`export` marks a declaration as part of the module's public surface:

```mettle
export fn twice(x: int32) -> int32 { return x * 2; }
export var answer: int32 = 42;
export const MAX_CARGO = 24;
export struct Point { x: int32; y: int32; }
export enum Dir { Up = 1, Down = 2 }
export extern fn puts(msg: cstring) -> int32 = "puts";
```

A module that uses `export` anywhere keeps everything else private. A module
with no `export` at all is entirely public, which is what makes a small
single-file helper work with no ceremony.

Each declaration needs its own `export`, methods included. Exporting a struct
does not export the functions that give it methods:

```mettle
export struct Point { x: int32; y: int32; }
export fn Point_sum(p: Point) -> int32 { return p.x + p.y; }
```

Without the second `export`, an importer holding a `Point` gets:

```text
error[E0003]: Undefined method 'Point.sum' (expected function 'Point_sum')
```

`export` covers declarations in the current file. A forward declaration whose
definition lives elsewhere cannot be exported; both halves belong in one
module.

The `private` keyword is unrelated to visibility. It selects per-work-item
storage inside a [GPU kernel](gpu.md).

## Re-exporting

There is no `export import`. Re-export falls out of resolution: a module with
no `export` of its own passes on both its declarations and the public
declarations it imported. `std/prelude` works that way, which is why importing
it brings the common modules with it.

## Path resolution

For `import` and `import_str` alike, the resolver tries, in order:

1. The path as an absolute path.
2. `std/` under the stdlib root.
3. Package roots named in `mettle.deps` files, found by walking up from the
   importing file.
4. Relative to the importing file.
5. The `-I` directories, in the order given.
6. The path as written, relative to the working directory.
7. For a one-component import, the module named after it in the package root of
   the same name, so `import "mylib";` can load `mylib/mylib.mettle`.

`std/` resolves against the stdlib bundled next to the compiler, then against
`./stdlib`. `--stdlib <dir>` overrides the root. On Linux, a `std/` import
with no extension prefers a `<name>.linux.mettle` sibling when one exists,
which is how `std/io` and `std/net` reach their platform halves. On RISC-V
Linux the order is `<name>.riscv64.mettle` or `<name>.riscv32.mettle`, then
`<name>.nolibc.mettle`, then `<name>.riscv.mettle`.

### On a board

On a bare-metal target built with `--board`, an import with no extension that
resolves to `DIR/X.mettle` takes the first of these files that exists:

```text
DIR/X.<board>.mettle
DIR/X.<chip>.mettle
DIR/X.bare.mettle
DIR/X.riscv.mettle
DIR/X.mettle
```

`<board>` is the board's name, or the board file's name without `.mettle`,
and `<chip>` is the board's `chip` field. A `-` in either is written `_`, so
`--board qemu-virt` looks for `X.qemu_virt.mettle`. `std/` imports resolve
against the compiler's own stdlib first, so a package named `std` cannot
replace them.

`mettle.deps` maps a package name to a directory:

```text
mylib=./packages/mylib
vendor_json=C:/deps/json
```

With that file in or above the importing file's directory,
`import "mylib/widget";` resolves to `./packages/mylib/widget.mettle`. A file
named `mylib.mettle` beside the importer takes `import "mylib";` first; with no
such file it loads `./packages/mylib/mylib.mettle`. A relative root is read
relative to the `mettle.deps` file holding it. [`mettle pkg`](packages.md) writes
these lines for packages from the registry.

## Duplicate and circular imports

The resolver tracks canonical paths as it walks.

- A second plain import of a resolved module is skipped.
- A circular import is reported and the repeat traversal is skipped.
- A namespaced or selective import is not treated as a duplicate of a plain
  one, because each form exposes a different surface. The declarations behind
  both are still the same declarations.

Two declarations of one name in the program are an error, and the message
names both places:

```text
error[E0003]: Duplicate declaration of 'Buffer'
note: 'Buffer' is also declared here
```

A variant does not take a name from anything else. A plain import of
`enum ShaderStage { Vertex, Fragment }` leaves `struct Vertex` free in the
importer, and the variant is still `ShaderStage.Vertex`. When two enums share
a bare variant name and neither is qualified, the error names both enums.

Diagnostics carry the chain:

```text
Circular import of 'cycle_a' (import chain: main.mettle -> cycle_b -> cycle_a)
Could not resolve imported file 'lib/math' (import chain: main.mettle -> util.mettle)
```

## Options

| Option | Effect |
|--------|--------|
| `-I <dir>` | Add an import search directory. Repeatable. |
| `--stdlib <dir>` | Set the stdlib root. |
| `--prelude` | Auto-import `std/prelude`, so `println` and friends need no import. |
| `-i <file>` | Name the entry file. A positional path works too. |

```bash
mettle -I tests/lib -I vendor main.mettle -o output.obj
```

## See also

- [Standard library](standard-library.md)
- [Compilation](compilation.md)
- [Declarations](declarations.md)
