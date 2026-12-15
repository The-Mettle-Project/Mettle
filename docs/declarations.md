# Declarations

What you can declare in a Mettle file: functions, variables, constants,
structs, enums, methods, closures, and declarations the compiler generates for
you.

## Functions

```mettle
fn add(a: int32, b: int32) -> int32 {
  return a + b;
}
```

The last expression, with no `;`, is also the return value, and a body of one
expression can follow `=`:

```mettle
fn add(a: int32, b: int32) -> int32 { a + b }
fn square(x: int32) -> int32 = x * x;
```

[Control flow](control-flow.md#functions) has the rules. A string literal alone
after `=` stays a link name, so write `{ "text" }` for a function that returns
one.

Parameters carry types. The return type follows `->`. A function that returns
nothing leaves the arrow off:

```mettle
fn greet(name: string) {
  println("hello {name}");
}
```

Every program has `fn main() -> int32`. Its return value is the process exit
code.

Parameters pass by value, including structs. To let a function write to the
caller's value, pass a pointer.

## Variables

`var` declares a local or a global. A global always writes its type, and so does
a local with no initializer. A local may leave its type off where the initializer
says it:

```mettle
var count: int64 = 0;
var scratch: uint8[256];
var total = (int64)0;
var node = new Node;
```

[Types](types.md#leaving-the-type-off) lists which initializers state a type.

Every `var` is mutable. A local with no initializer starts zeroed, and so does
an array or struct declared without one. Reading a scalar that nothing has
assigned yet is an error, since it is usually a mistake. Taking its address is
fine, so `var x: int64; set(&x);` works, and the callee sees zero. When no call
that takes the address writes through it, reading the scalar by name afterwards
is the same error. Reading a field or element of an array or struct that
nothing wrote, after the program wrote other parts of it, draws a warning.

A local you declare and never read draws a warning. A leading underscore says
you meant it.

## Constants

`const` at file scope holds a compile-time value:

```mettle
const MAX = 100;
const NAME: string = "mettle";
```

A global `const` holding a numeric or string literal may leave its type off,
and it takes the literal's type. A local `const` follows the same rule as a
local `var`. A float is a constant like any other:

```mettle
const DS_PI = 3.14159265358979;
const HALF: float32 = 0.5;
```

`export const` puts a constant on the module's public surface, where an
importer can use it wherever a constant goes, including an array size:

```mettle
export const MAX_CARGO = 24;
```

A typed integer constant also sizes a struct field, in either order:

```mettle
struct Hold { cargo: int64[HOLD_SLOTS]; }
const HOLD_SLOTS: int64 = 24;
```

A `const` may hold an aggregate, which is how you write a table:

```mettle
struct Range { lo: int32; hi: int32; }

const BOUNDS: Range[2] = [ { lo: 1, hi: 9 }, { lo: 2, hi: 8 } ];
```

## Globals

A `var` at file scope lives for the whole run and starts zeroed unless you
give it a value:

```mettle
var counter: int64 = 0;
var table: int32[4];

fn bump() {
  counter = counter + 1;
}
```

An initializer may run any code in the program. The compiler runs every such
initializer while compiling, in the order the globals are declared, and the
program starts from the values they left. Memory an initializer allocates
becomes part of the program's image, so a global can hold a list, a table or
a closure built by ordinary functions:

```mettle
fn build_list(n: int64) -> Node* { ... }

var LIST: Node* = build_list(5);
const PRIMES: int64[] = sieve(100);
const LIMIT: int64 = PRIMES.length * 2;
var THIRD: int32* = &table[2];
```

An initializer may read files with `std/file` or `fopen`, so a parser can run over a
data file and leave its tables in the image. A relative path starts at the folder
of the file that declares the global. Writing, moving or removing a file is an
error, and so is opening a socket.

A computed numeric `const` is a constant like any other, so `LIMIT` can size
an array. An initializer gives its own global a value and nothing else: one
that writes another global, or calls something outside the program, is an
error that names what it did:

```text
error[E0003]: the initializer of global 'A' could not be computed while
compiling: it writes 'counter'; an initializer gives its own global a value
and changes nothing else
```

## Structs

Fields are separated by semicolons:

```mettle
struct Point {
  x: int32;
  y: int32;
}
```

Build one with a field-named literal, or declare it blank and assign:

```mettle
var a: Point = { x: 3, y: 4 };
var b: Point;
b.x = 3;
```

An element may be anything the field could be assigned, so a value computed
where the literal is written needs no separate statement:

```mettle
fn make(width: int32, height: int32) -> Point {
  var p: Point = { x: width * 2, y: height + offset() };
  return p;
}
```

The same holds in a `const` or a module-scope `var`, where the elements are
computed while compiling ([Globals](#globals)).

## Gathered parameters

A last parameter written `T[..]` takes whatever the call passes after the fixed
ones. Inside the function it is an ordinary `T[]`:

```mettle
fn sum(xs: int32[..]) -> int32 {
  var total: int32 = 0;
  for x in xs { total = total + x; }
  return total;
}
```

`sum(1, 2, 3)` gathers three, `sum(5)` gathers one, and `sum()` gathers none
and reads as an empty slice. Only the last parameter may gather, because
anything after it would have nothing left to take.

One argument that is already the whole run is passed through rather than
wrapped: a `T[]` or a `T[N]` where the gather goes is what the callee receives.
That is how one variadic call forwards to another:

```mettle
fn forward(xs: int32[..]) -> int32 {
  return sum(xs);
}
```

## Methods

A method is a plain function whose name is the type, an underscore, and the
method name. The receiver is the first parameter.

```mettle
struct Point { x: int32; y: int32; }

fn Point_sum(p: Point) -> int32 {
  return p.x + p.y;
}
```

Call it through a value with `.`:

```mettle
var p: Point = { x: 3, y: 4 };
println("{p.sum()}");
```

To let a method write to the receiver, take a pointer and end the name with
`__ptr`. That form is called through a pointer with `->`:

```mettle
fn Point_scale__ptr(p: Point*, k: int32) {
  p->x = p->x * k;
  p->y = p->y * k;
}
```

```mettle
var q: Point* = &p;
q->scale(2);
```

A variable, field or element calls it with `.` as well, and the compiler takes
its address: `p.scale(2)` is `(&p)->scale(2)`. A temporary has no address, so
calling a pointer method on one is an error that says to store it first.

A `method` written inside the struct gets the receiver as `this`. When its
body writes to `this`, assigns a field, or takes `&this`, it takes the
receiver by pointer, so the write reaches the caller's value:

```mettle
struct Counter {
  n: int32;
  method bump() { this.n = this.n + 1; }
  method get() -> int32 { return this.n; }
}
```

```mettle
var c: Counter;
c.bump();
c.bump();
println("{c.get()}");
```

That prints 2. `bump` is `Counter_bump__ptr`, and `mettle expand` shows the
call as `Counter_bump__ptr(&(c))`. A method that only reads `this` takes a
copy.

A function that takes a struct by value and writes a field of it that nothing
reads afterwards gets warning `M0130`, since the write changes only the
function's copy. Take a pointer to change the caller's value.

A generic struct takes generic methods the same way. `fn Box_get<T>(b: Box<T>)
-> T` is called as `b.get()` on any `Box`, and `fn Box_set__ptr<T>(b: Box<T>*,
v: T)` as `p->set(v)`; the type argument comes from the receiver. A method may
add type parameters of its own, which the call names after the method or the
arguments settle: `b.size<int64>()`, `d.write(values)`.

An enum and a declared type take methods too, so `mode.flipped()` calls
`Mode_flipped(mode)`. A method named for an operator gives that operator a
meaning; [Expressions](expressions.md#operators-on-your-own-types) has the
list. The name after `.` may be a keyword, so `CommandList_dispatch` is called
as `list.dispatch(0)`.

A method named `drop` is the type's destructor. It takes the pointer form,
`fn T_drop__ptr(self: T*)` or `method drop()` inside the struct, and a type
that has one owns a resource: its values are dropped when their scope ends
unless they moved. [Ownership](ownership.md) has the rules.

Naming the wrong form gets a diagnostic that says which function it looked
for:

```text
error[E0003]: Undefined method 'Point.scale' (expected function 'Point_scale')
```

## Enums

A plain enum names integer values:

```mettle
enum Color { Red = 1, Green = 2, Blue = 3 }
```

A tagged enum gives variants a payload of one value or several:

```mettle
enum Shape {
  Circle(float64),
  Rect(int32, int32),
  Empty
}
```

[Types](types.md) covers how each behaves and how to read one back.

## Closures and lambdas

A lambda is written `fn(params) -> R { ... }` and may appear anywhere a value
may. What it can capture depends on the type you store it in.

`fn(...) -> R` is a plain function pointer. It captures nothing:

```mettle
var dbl: fn(int32) -> int32 = fn(x: int32) -> int32 { return x * 2; };
```

`Fn(...) -> R` is a closure. It captures the locals it names, by value, into a
heap environment allocated where the lambda is written. The environment is
dropped with the closure, under the rule in
[Ownership](ownership.md#closures):

```mettle
fn apply(f: Fn(int32) -> int32, v: int32) -> int32 {
  return f(v);
}
```

```mettle
var k: int32 = 10;
var add: Fn(int32) -> int32 = fn(x: int32) -> int32 { return x + k; };
println("{apply(add, 5)}");
```

Capture is by value, so the closure keeps the value `k` held when the lambda
was written. A later assignment to `k` does not reach it.

A lambda inside a lambda reaches only that lambda's own names.

A named function reaches a closure through its address. `&twice` is accepted
wherever a `Fn` of the same signature is expected: a declaration, an argument,
a return, and an assignment to a variable, a struct field, an array element,
or a field reached through a pointer.

```mettle
struct Holder { step: Fn(int64) -> int64; }
```

```mettle
var g: Fn(int64) -> int64 = &twice;
var h: Holder;
h.step = &twice;
h.step = fn(x: int64) -> int64 { return x + 1; };
```

A plain function value is adapted the same way wherever it comes from: a
local, a global, a field, an array element or a call that returns one.

```mettle
var plain: fn(int64) -> int64 = &twice;
var wrapped: Fn(int64) -> int64 = plain;
```

A lambda may sit inside a literal, and in a local one it captures as it would
anywhere else:

```mettle
struct Handler { name: string; run: Fn(int32) -> int32; }
var k: int32 = 10;
var h: Handler = { name: "add", run: fn(x: int32) -> int32 { return x + k; } };
```

## Decorators

A decorator sits before a declaration and asks the compiler for something.

| Decorator | Effect |
|-----------|--------|
| `@inline` | Inline this callee past the size budget |
| `@noinline` | Never inline this callee |
| `@pure` | A contract: the build fails if the function writes anything |
| `@noreturn` | Calls to this function never come back, so an arm that ends in one needs no value; the only decorator an `extern` takes |
| `@simd` | Report whether this loop vectorized |
| `@unroll(n)` | Copy the body n times per trip, n from 2 to 64; when n covers the trip count the loop is unrolled fully |
| `@unroll` | Unroll this loop fully, with the counter a constant in each copy; the build fails if the compiler cannot |
| `@parallel` | Run this loop's iterations across the machine's cores |
| `@test` | A compile-time test, run by `mettle test` |
| `@rule` | A property the program requires of itself, checked on every build; see [Rules](rules.md) |
| `@naked` | No prologue, no frame, no epilogue; the body is `asm` only |
| `@explicit` | The compiler inserts no drops here; each one missing is an error `--fix` can write, see [Ownership](ownership.md) |
| `@interrupt` | Entered by the CPU; the compiler emits the save/restore and the interrupt return |
| `@align(N)` | The function's address, or a global variable's, is a multiple of `N` bytes ([Bare metal](bare-metal.md#align)) |

```mettle
@inline fn hot(x: int32) -> int32 { return x * 3; }
@noinline fn cold(x: int32) -> int32 { return x - 1; }
@pure fn square(x: int32) -> int32 { return x * x; }
```

`@pure` buys no optimization. Purity is inferred by a whole-program fixpoint,
and the loop-invariant call hoist reads only what that pass proved, so a
function whose body writes nothing has its call hoisted whether or not anyone
wrote `@pure` on it. What the decorator does is make the claim checkable: write
it down and the build fails with `F0004` the day the body starts writing. A
program compiles to the same instructions with the decorator and without it.

`@simd`, `@inline!`, `@pure`, `@noalloc` and a bare `@unroll` are contracts. The
build fails when the compiler cannot deliver what they ask, and the message
names the site that defeated it. Vectorization and unrolling contracts are only
checked when optimization is on:

```text
note: 1 `@simd` loop present but not verified; vectorization contracts are
only checked with -O/--release
```

A bare `@unroll` needs a counter that starts at a constant, steps by a constant
and stops at a constant, with nothing in the body writing it. A `break`, an
early `return` and a bounds check that traps stay in each copy. The message
says what stood in the way:

```text
rows.mettle:3:11: error: '@unroll' cannot fully unroll this loop: its trip
count is not known while compiling
```

`@parallel` goes on a `for` or `while` loop, the `for i in lo..hi` form included.
The compiler finds the counter, moves the body into a function of its own, lifts
everything the body only reads into a context beside it, and replaces the loop
with one call to the parallel runtime, which hands each thread a slice of the
counter's range.

```mettle
@parallel while (row < height) {
  var y: int32 = row * width;
  var x: int32 = 0;
  while (x < width) {
    out[y + x] = shade[y + x] * gain + bias;
    x += 1;
  }
  row += 1;
}
```

An accumulator is allowed, and expected. A local combined into itself with
`+`, `^`, `|`, `&` or `*` and read nowhere else in the body becomes one private
accumulator per thread, seeded with that operator's identity and folded back
into yours after the threads join. Integer accumulators only: floating addition
is not associative, so a threaded sum would not match the serial one.

```mettle
@parallel for i in 0..n {
  var v: int64 = rows[i] * weight + offset;
  total = total + v;
  seen = seen ^ (uint64)v;
}
```

It is a contract, and the build fails with the reason and the name when the
compiler cannot deliver it: a value that carries from one iteration to the next
in any other shape, a `return` or a `break` out of the loop, a counter that steps
by anything but one, a call in the body, or work the outliner will not move. A
value written in the loop and read after it is refused too, the counter and the
accumulators excepted: the counter is left at its bound, as the serial loop
leaves it. Reads of the surrounding scope are free; writes must land in memory
the loop reaches through a pointer.

The message names the callee when a call is what stopped it, which is how a
loop that looks call-free is refused under `--safe`: the bounds checks are
calls into the safety runtime, so the two flags do not yet combine.

Two passes writing the same bytes is a race. The compiler compares the addresses
two different passes reach, where an address is built from the loop counter,
inner loop counters and values the loop does not change, and reports M0128 when
they can meet: an error when every two passes meet, a warning when some do. An
address computed from data the loop reads, such as an index loaded from a
table, is not checked, and the decorator stays your promise there.

Threads cost something to hand work to, so the runtime runs the whole range on
the calling thread when it is short. `METTLE_PARALLEL_THREADS` caps the thread
count at run time. Like the vectorization contracts, the outliner runs only with
optimization on:

```text
note: 1 `@parallel` loop left running on one thread; the outliner only runs
with -O/--release
```

`@rule` is the open end of the contract set. A `@rule fn` takes the checked
program as data and returns a verdict with a location, and a failing verdict
stops the build the way `@noalloc` does. [Rules](rules.md) covers it.

Two clauses sit on the signature line beside the effect clauses, both
contextual keywords. `reference NAME` says this function computes what `NAME`
computes, and every build runs both on generated inputs and refuses the build
when they disagree; [Translation validation](translation-validation.md) covers
it. `explain RNNNN "text"` gives a `@rule` its own diagnostic code and its own
explanation; [Rules](rules.md) covers it.

```mettle
fn abs_fast(x: int32) -> int32 reference abs_slow { ... }
@rule fn no_recursion(p: Program) -> Verdict explain R1001 "..." { ... }
```

`textof(x)` joins the `sizeof` / `typeof` / `fieldof` / `layoutof` family: it
answers a constant's text, so a name or a tag can be built while compiling.
[Control flow](control-flow.md) covers it beside `comptime for`.

A function may also declare what its longest path is allowed to cost:
`fn tick() where cycles < 400`. It reads the same way a declared type's
predicate does, and the compiler proves it or refuses the build.
[Types](types.md) covers deadlines beside the rest of `where`.

`@naked` and `@interrupt` are for code the operating system is not running.
[Bare metal](bare-metal.md) covers both, along with inline assembly.

[Compilation](compilation.md) covers the flags, and
[`--explain`](compilation.md) reports what each decision came to.

## Rewrite rules

A `rewrite` declaration gives the optimizer an identity: an expression to
look for, the expression to put in its place, and an optional `where` that
narrows it to the arguments on which it holds.

```mettle
rewrite twice_plus(a: int64) -> int64 {
    from a + a;
    to a * 2;
}
```

The compiler runs both sides on generated inputs before it uses the rule, and
a rule whose sides disagree is a compile error naming the input. Every
function the rule changes is checked the same way. [Rewrite
rules](rewrite-rules.md) covers what a rule can say and how the report
accounts for it.

## Imports and visibility

`import "std/io";` brings a module's exported names into the file.
`export` on a declaration makes it visible to importers:

```mettle
export fn add_two(a: int32, b: int32) -> int32 {
  return a + b;
}
```

Without `export`, a declaration is private to its file.
[Modules](modules.md) covers path resolution and search order.

## extern

`extern` declares something the linker will supply. The declaration is a
promise, not a check: nothing verifies at compile time that the symbol
exists, and a name nothing provides fails at the link instead.
[C interoperability](c-interop.md) covers what can satisfy one.

Without a link name, the Mettle name *is* the symbol:

```mettle
extern fn strlen(s: cstring) -> int64;
```

With `= "symbol"`, the two differ, which is how a C name that collides with
something of yours gets a different spelling on this side:

```mettle
extern fn c_strlen(s: cstring) -> int64 = "strlen";
```

A name may carry only one link name. Declaring it twice against the same
symbol is fine; against two different ones is an error:

```text
error[E0003]: Function 'c_print' redeclared with conflicting link name
```

`export extern fn` re-exports the binding, so a module can hand a symbol on to
whatever imports it. That is how `std/process` offers `rand` and `srand`:

```mettle
export extern fn rand() -> int32 = "rand";
```

### extern var

A global the linker supplies. It takes the same optional link name:

```mettle
extern var g_counter: int32;
extern var g_flag: int32 = "c_side_flag";
```

Two rules, both because the definition lives on the other side:

- The type must be written out. There is nothing here to infer it from.

  ```text
  error[E0002]: Extern variable declarations require an explicit type
  ```

- It cannot have an initializer. Whoever defines it initializes it.

  ```text
  error[E0002]: Extern variable declarations cannot have an initializer
  ```

[C interoperability](c-interop.md) covers the calling convention, the types
that cross the boundary, and which names resolve.

## defer and errdefer

`defer` runs a statement when the enclosing scope ends, on every path out,
including `break`, `continue`, and a `return` from inside a `switch`. Deferred
statements run in reverse order of declaration.

```mettle
fn work(n: int32) -> int32 {
  defer println("leaving work");
  if (n < 0) { return 0; }
  return n;
}
```

A `defer` inside a loop body runs at the end of each iteration.

A deferred call evaluates its arguments, the function value it calls through,
and its method receiver where the `defer` is written. A receiver such as
`items[i]` stays that element even if `i` changes later, and the method sees
the element as it is when the scope ends. `defer drop(x);` is the exception:
it drops whatever `x` holds when the scope ends, and nothing if `x` has moved
by then. The compiler writes `defer drop(x);` after each local that owns a
resource; see [Ownership](ownership.md).

`errdefer` runs only when the function returns an error: an `Err` arm of a
[`Result`](types.md), a nonzero integer, or a null pointer, as
[Control flow](control-flow.md) lists. An `errdefer` inside a block runs only
for an error return from inside that block. Use it to undo work a failed call
leaves behind:

```mettle
fn step(n: int32) -> Result<int32, string> {
  errdefer println("rolling back");
  defer println("always");
  if (n < 0) { return Err("negative"); }
  return Ok(n);
}
```

Calling `step(1)` prints `always`. Calling `step(-1)` prints `always` then
`rolling back`.

## Generated declarations

`comptime for` at file scope generates declarations, one set per iteration.
Each generated name must come from the loop binding, and `ident(...)` joins
compile-time strings into one:

```mettle
struct Pair { a: int32; b: int32; }

comptime for f in typeof(Pair).fields {
  const ident("OFFSET_", f.name): int64 = f.offset;

  fn ident("end_of_", f.name)(base: int64) -> int64 {
    return base + f.offset;
  }
}
```

That declares `OFFSET_a`, `OFFSET_b`, `end_of_a`, and `end_of_b`.

A `const` array is a table, and `.rows` generates from it. The columns are read
by name, so the declaration and what it is built from sit next to each other:

```mettle
struct Op { name: string; code: int32; }

const OPS: Op[2] = [ { name: "add", code: 1 }, { name: "mul", code: 2 } ];

comptime for op in OPS.rows {
  fn ident("code_of_", op.name)() -> int32 { return op.code; }
}
```

A body whose declaration name does not come from the binding generates the
same name every iteration, and the compiler rejects it rather than dropping
half the output.

The binding is a compile-time value. It cannot leak into a run-time one, so
assigning `f` itself to an `int64` is an error.

## See also

- [Types](types.md)
- [Control flow](control-flow.md)
- [Modules](modules.md)
