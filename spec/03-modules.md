# 3. Modules

```ebnf
import-declaration = "import" string-literal [ "as" name ] [ import-guard ] end
                   | "import" "{" name { "," name } "}" "from" string-literal [ import-guard ] end ;
import-guard = "if" name ;
```

A program is translated as a whole: the implementation starts at the entry
module, follows every `import`, and translates the resulting set of modules
together. There is no separate compilation of a module and no interface
file.

## 3.1 Import forms

`mod.import.plain` `import "path";` makes every public declaration of the
module at `path` (`mod.export.public`) visible at module scope in the
importing module.

```mettle file name=lib/shapes.mettle
export struct Point { x: int32; y: int32; }

export fn Point_sum(p: Point) -> int32 { return p.x + p.y; }

export fn twice(n: int32) -> int32 { return helper(n) * 2; }

export const LIMIT = 24;

export enum Status { Ready = 1, Done = 2 }

fn helper(n: int32) -> int32 { return n; }
```

```mettle run
import "std/io";
import "lib/shapes";

fn main() -> int32 {
  var p: Point = { x: 3, y: 4 };
  println("{p.sum()} {twice(5)} {LIMIT} {(int32)Status.Done}");
  return 0;
}
```

```text
7 10 24 2
```

`mod.import.private` A declaration that is not public is not visible to an
importer. It is still part of the program when a public declaration uses it.

```mettle reject E0003
import "lib/shapes";

fn main() -> int32 {
  return helper(1);
}
```

`mod.import.namespace` `import "path" as n;` binds `n` to the module. Its
public declarations are reached as `n.name` and are not added to module
scope. Variants of an exported enum are reached as `n.Variant`.

```mettle run
import "std/io";
import "lib/shapes" as shapes;

fn main() -> int32 {
  println("{shapes.twice(7)} {shapes.LIMIT}");
  return 0;
}
```

```text
14 24
```

```mettle reject E0003
import "lib/shapes" as shapes;

fn main() -> int32 {
  return twice(7);
}
```

`mod.import.path` Through a namespace, `n.E.V` names the variant `V` of an
exported enum `E`, a `match` case may be written `n.V` or `n.E.V`, and
`n.m.x` names the declaration `x` that the module bound to `n` reaches
through its own namespace `m`. A namespaced type is written wherever a type
may be, as the argument of `sizeof` included.

```mettle file name=lib/kinds.mettle
export enum Stage { Vertex, Fragment }

export enum Shape { Circle(float64), Square(int32), Empty }

export struct Buffer { size: int64; }

export fn stage() -> Stage { return Stage.Fragment; }
```

```mettle file name=lib/holder.mettle
import "lib/kinds" as kinds;

export fn first() -> kinds.Buffer {
  var b: kinds.Buffer = { size: 3 };
  return b;
}
```

```mettle run
import "std/io";
import "lib/kinds" as kinds;
import "lib/holder" as holder;

fn main() -> int32 {
  var b: holder.kinds.Buffer = holder.first();
  match (kinds.Shape.Square(4)) {
    case kinds.Shape.Square(w): { print("{w} "); }
    default: { }
  }
  println("{kinds.stage() == kinds.Stage.Fragment} {b.size} {sizeof(kinds.Buffer)}");
  return 0;
}
```

```text
4 true 3 8
```

`mod.import.identity` A module has one set of declarations however many
paths and forms reach it. A type named through two namespaces, or through a
namespace and a plain import, is one type, and inside the module its own
names mean the same under every import form.

```mettle file name=lib/handle.mettle
export struct Handle<T> { index: uint32; }
```

```mettle file name=lib/gfx.mettle
import "lib/handle" as handle;

export struct Buffer { size: int64; }

export enum Error { NoDriver, Backend }

export fn first() -> handle.Handle<Buffer> {
  var h: handle.Handle<Buffer> = { index: 1 };
  return h;
}

export fn code() -> Error { return Error.Backend; }
```

```mettle run
import "std/io";
import "lib/gfx" as gfx;
import "lib/gfx";
import "lib/handle" as handle;

fn main() -> int32 {
  var h: handle.Handle<gfx.Buffer> = gfx.first();
  var b: Buffer = { size: 2 };
  var c: gfx.Buffer = b;
  println("{h.index} {c.size} {(int32)gfx.code()}");
  return 0;
}
```

```text
1 2 1
```

`mod.import.selective` `import { a, b } from "path";` adds exactly the named
public declarations to module scope. Naming a declaration the module does not
export is ill-formed.

```mettle run
import "std/io";
import { twice } from "lib/shapes";

fn main() -> int32 {
  println("{twice(2)}");
  return 0;
}
```

```text
4
```

```mettle reject E0003
import { helper } from "lib/shapes";

fn main() -> int32 {
  return helper(1);
}
```

```mettle reject E0003
import { twice } from "lib/shapes";

fn main() -> int32 {
  return twice(LIMIT);
}
```

`mod.import.method` A method call inside a module finds the module's own
methods, public or not, whatever its importer named. A call from another
module finds a method the importing module can see.

```mettle file name=lib/stack.mettle
export struct Stack { items: int32[8]; count: int32; }

fn Stack_bump__ptr(s: Stack*) { s->count = s->count + 1; }

export fn Stack_push__ptr(s: Stack*, v: int32) {
  s->items[s->count] = v;
  s->bump();
}
```

```mettle run
import "std/io";
import { Stack, Stack_push__ptr } from "lib/stack";

fn main() -> int32 {
  var s: Stack;
  s.push(4);
  println("{s.count}");
  return 0;
}
```

```text
1
```

```mettle reject E0003
import "lib/stack";

fn main() -> int32 {
  var s: Stack;
  s.bump();
  return s.count;
}
```

`mod.import.guard` `if g` after an import restricts it to targets that
satisfy the guard `g`. The guards are `windows`, `linux`, `macos`, `posix`
(Linux or macOS), `x86_64` and `aarch64`. An import whose guard fails is
discarded before its path is resolved, so the file need not exist. Any other
guard name is ill-formed.

```mettle run os=windows
import "std/io";
import "lib/absent_on_windows" if linux;
import "lib/shapes" if windows;

fn main() -> int32 {
  println("{twice(1)}");
  return 0;
}
```

```text
2
```

```mettle reject E0002
import "lib/shapes" if amiga;

fn main() -> int32 {
  return 0;
}
```

> Guards are the only conditional compilation in the language. There is no
> `#if` over declarations; platform-specific code lives in a module of its
> own behind a guarded import, as `std/io` does with `std/io.linux.mettle`.

`mod.import.cycle` An import that closes a cycle, naming a module whose own
imports are still being followed, is skipped. The program stays well-formed
and the implementation warns.

```mettle file name=lib/ping.mettle
import "lib/pong";

export fn ping() -> int32 { return pong(); }
```

```mettle file name=lib/pong.mettle
import "lib/ping";

export fn pong() -> int32 { return 1; }
```

```mettle warn E0006
import "lib/ping";

fn main() -> int32 {
  return ping() - 1;
}
```

> Because the whole program is one translation, `pong` does not need the
> skipped import to be called from `ping`. What the skip costs is visibility
> in the other direction: `lib/pong.mettle` cannot name a declaration of
> `lib/ping.mettle`. `tests/test_import_circular.mettle` expects success.

`mod.import.missing` An import whose path resolves to no file is ill-formed.

```mettle reject E0006
import "lib/does_not_exist";

fn main() -> int32 {
  return 0;
}
```

`mod.import.repeat` Importing one module twice in the plain form has the
effect of importing it once.

```mettle run
import "std/io";
import "lib/shapes";
import "lib/shapes";

fn main() -> int32 {
  println("{twice(3)}");
  return 0;
}
```

```text
6
```

## 3.2 Exports

`mod.export.public` In a module that contains at least one `export`, the
public declarations are those marked `export`. In a module with no `export`,
every module-scope declaration is public, including the public declarations
of the modules it imports.

```mettle file name=lib/open.mettle
import "lib/shapes";

fn open_helper(n: int32) -> int32 { return twice(n) + 1; }
```

```mettle run
import "std/io";
import "lib/open";

fn main() -> int32 {
  println("{open_helper(1)} {twice(1)}");
  return 0;
}
```

```text
3 2
```

> The second half of the rule is how `std/prelude` re-exports `std/io` and
> the rest: it has no `export` of its own. There is no `export import`. The
> cost is a cliff: adding the first `export` to a module makes every other
> declaration in it private, which breaks importers that relied on them.

`mod.export.each` `export` applies to one declaration. Exporting a struct
does not export the functions that are its methods (`decl.struct.method`).

```mettle file name=lib/half.mettle
export struct Meter { value: int32; }

fn Meter_double(m: Meter) -> int32 { return m.value * 2; }
```

```mettle reject E0003
import "lib/half";

fn main() -> int32 {
  var m: Meter = { value: 2 };
  return m.double();
}
```

`mod.export.forms` `export` precedes `fn`, `var`, `const`, `struct`, `enum`,
`type`, `trait`, `effect` and `extern` declarations. Decorators come before
`export`: `@inline export fn`. The other order is a syntax error.

```mettle file name=lib/forms.mettle
export var counter: int32 = 5;
export const NAME: string = "forms";
@inline export fn bump() -> int32 {
  counter = counter + 1;
  return counter;
}
```

```mettle run
import "std/io";
import "lib/forms";

fn main() -> int32 {
  println("{bump()} {counter} {NAME}");
  return 0;
}
```

```text
6 6 forms
```

> An exported `var` is one object shared by every importer, as the example
> shows: `bump` and `main` see the same `counter`.

## 3.3 Path resolution

`mod.path.search` `import` appends `.mettle` to a path with no extension;
`import_str` (`mod.embed.string`) uses its path as written. How a path maps
to a file is otherwise implementation-defined. `mettle` tries, in order: the path as an absolute path; `std/...` under the
standard library root; package roots listed in `mettle.deps` files found by
walking up from the importing file; the directory of the importing file;
each `-I` directory; the working directory; and for a one-component path
`name`, the file `name/name.mettle` in a package root called `name`
([modules.md](../docs/modules.md), "Path resolution").

```mettle file name=sub/inner.mettle
import "leaf";

export fn inner() -> int32 { return leaf() + 1; }
```

```mettle file name=sub/leaf.mettle
export fn leaf() -> int32 { return 40; }
```

```mettle run
import "std/io";
import "sub/inner";

fn main() -> int32 {
  println("{inner()}");
  return 0;
}
```

```text
41
```

> `sub/inner.mettle` imports `"leaf"`, which resolves beside it and not
> beside the entry module. For `std/` imports without an extension `mettle`
> substitutes a platform file when one exists: `std/io.linux.mettle` on
> Linux, and on macOS `std/io.macos.mettle` before the Linux file.

## 3.4 Embedding a file

`mod.embed.string` `import_str path` is an expression of type `string`
whose bytes are the contents of the file at `path`, read during translation.
`path` is a constant expression of type `string`; any other is ill-formed.
A zero byte follows the last byte, as for a string literal
(`type.string.literal`). The contents are not scanned for escapes or
interpolations.

```mettle file name=data/note.txt
braces {stay} and \n stays
```

```mettle run
import "std/io";

fn main() -> int32 {
  var note: string = import_str "data/note.txt";
  print(note);
  println("{note.length}");
  return 0;
}
```

```text
braces {stay} and \n stays
27
```
