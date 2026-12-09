# 11. Effects

```ebnf
effect-declaration = "effect" name ";" ;
effect-clause = ( "with" | "forbids" | "requires" | "provides" ) effect-names ;
type-effect-clause = ( "with" | "requires" ) effect-names ;
effect-names = effect-name { "," effect-name ! ":" } ;
effect-name = "asm" | type-name ;
function-clause = deadline | where-bounds | effect-clause
                | "reference" name | "explain" name string-literal ;
```

## 11.1 Performed effects

`eff.perform.infer` A function performs the effects in its `with` clause and
the effects of the functions it calls. The built-in effects are `alloc`,
performed by `new`, the allocator functions and string concatenation; `asm`,
performed by an `asm` block; and `syscall`, performed by the `syscall`
built-in.

```mettle
effect Render;

fn draw() with Render { }
fn frame() { draw(); }

fn main() -> int32 {
  frame();
  return 0;
}
```

`eff.forbid.reach` A function that `forbids E` is ill-formed if it performs
`E`.

```mettle reject F0001
effect Render;

fn draw() with Render { }
fn frame() { draw(); }
fn mix() forbids Render { frame(); }

fn main() -> int32 {
  mix();
  return 0;
}
```

```mettle reject F0001
struct Node { n: int32; }

fn quiet() -> int32 forbids alloc {
  var n: Node* = new Node;
  return n->n;
}

fn main() -> int32 {
  return quiet();
}
```

`eff.extern.trust` An `extern` function performs the effects in its `with`
clause, and nothing under `with none`. Without a clause it is taken to
perform `alloc`. The implementation trusts the clause.

```mettle
extern fn abs(n: int32) -> int32 with none;

fn quiet(n: int32) -> int32 forbids alloc { return abs(n); }

fn main() -> int32 {
  return quiet(0);
}
```

> `--explain` lists each `extern` whose clause was trusted, and
> `--check-effects` re-checks the claim at run time.

## 11.2 Required effects

`eff.require.provide` A function needs the effects in its `requires` clause
and those its callees need, less those it `provides`. Every path from an
entry point to a function that needs `E` passes through a function that
provides `E`; otherwise the program is ill-formed. Entry points are `main`,
`@test`, `@interrupt` and `@naked` functions, kernels, and the exported
functions of a shared library.

```mettle
effect MainThread;

fn touch() requires MainThread { }
fn tick() { touch(); }
fn loop() provides MainThread { tick(); }

fn main() -> int32 {
  loop();
  return 0;
}
```

```mettle reject F0002
effect MainThread;

fn touch() requires MainThread { }
fn tick() { touch(); }

fn main() -> int32 {
  tick();
  return 0;
}
```

`eff.share.order` Two functions that write one global, where each needs an
effect some function provides and the two sets of needed effects are
disjoint, make the program ill-formed.

```mettle reject F0006
effect Sim;
effect Render;

var frame: int32 = 0;

fn tick() requires Sim { frame = frame + 1; }
fn draw() requires Render { frame = 0; }
fn sim_thread() provides Sim { tick(); }
fn render_thread() provides Render { draw(); }

fn main() -> int32 {
  sim_thread();
  render_thread();
  return 0;
}
```

## 11.3 Function types

`eff.type.closed` A function type with a `with` clause is closed: a call
through it performs only those effects. A function converts to a closed type
only if it performs nothing outside the clause. `with none` is the empty set.
A type with no `with` clause is open, and a value of open type does not
convert to a closed one.

```mettle
effect Sim;

fn step() with Sim { }
fn run(job: fn() -> void with Sim) { job(); }

fn main() -> int32 {
  run(&step);
  return 0;
}
```

```mettle reject F0003
effect Sim;
effect Render;

fn paint() with Render { }
fn run(job: fn() -> void with Sim) { job(); }

fn main() -> int32 {
  run(&paint);
  return 0;
}
```

`eff.type.open` A call through a value of open type reaches functions the
implementation does not name. A `forbids` clause on the calling function, and
a closed type the calling function is handed to, are checked when the call
runs under `--check-effects` and `mettle test`, and the build is not refused
for the call.

```mettle run
import "std/io";

effect Render;

fn plus_one(x: int32) -> int32 { return x + 1; }

fn apply(f: fn(int32) -> int32, x: int32) -> int32 forbids Render {
  return f(x);
}

fn main() -> int32 {
  println("{apply(&plus_one, 1)}");
  return 0;
}
```

```text
2
```

`eff.lambda.clause` A lambda takes `with`, `forbids`, `requires` and
`provides` clauses after its return type, with the meaning they have on a
function.

```mettle run
import "std/io";

effect Sim;

fn tick() requires Sim { println("tick"); }

fn run(job: Fn() -> void requires Sim) provides Sim { job(); }

fn main() -> int32 {
  run(fn() -> void requires Sim { tick(); });
  return 0;
}
```

```text
tick
```

`eff.type.no-body` `forbids` and `provides` describe a body and do not
appear in a function type.

```mettle reject E0002
effect Sim;

fn run(job: fn() -> void forbids Sim) { job(); }

fn main() -> int32 {
  return 0;
}
```
