# Heap allocation

How to put things on the heap and get them back off it. Mettle has no garbage
collector: memory you take, you return.

Every example here compiles and runs.

## Stack or heap

A `var` is on the stack. It costs nothing to allocate, it is zeroed for you,
and it dies at the closing brace of the block that declared it.

```mettle
var p: Point;
var buf: int32[4];
```

The heap is for the cases the stack cannot serve. There are three, and they
are the only three:

| Reach for the heap when | Because the stack cannot |
|-------------------------|--------------------------|
| The value must outlive the function | The frame is gone at `return` |
| The size is not known while compiling | An array size must be a constant |
| The value is large | The stack stops at 8 MB |

Everything else belongs on the stack. It is faster, it needs no null check,
and there is nothing to free.

### Outliving the function

Returning a struct by value copies it out, so the stack is fine:

```mettle
fn scaled_on_stack(k: int32) -> Point {
  var p: Point;
  p.x = 3 * k;
  p.y = 4 * k;
  return p;
}
```

Returning a *pointer* to a local is not, and the compiler stops you:

```mettle
fn broken() -> Point* {
  var p: Point;
  return &p;
}
```

```text
error[M0103]: Returning the address of stack local `p`; the frame is destroyed
when this function returns, so the caller receives a dangling pointer
```

When the caller genuinely needs a pointer, allocate one:

```mettle
fn scaled_on_heap(k: int32) -> Point* {
  var p: Point* = new Point;
  p->x = 3 * k;
  p->y = 4 * k;
  return p;
}
```

Now ownership moves to the caller, and the caller frees it. Prefer the
by-value form when the struct is small: it needs no allocation and no free.

### Sizes known while compiling

An array on the stack takes a constant size. A size computed at run time is
rejected:

```mettle
var xs: int32[n];
```

```text
error[E0003]: Undefined type 'int32[n]'
```

That is what `malloc(n * sizeof(int32))` is for.

### Large values

The stack ceiling is fixed and the compiler does not check it for you. A
768 KB array works; a 1 MB one compiles clean and dies on entry to the
function:

```text
exit=0xC00000FD    (STATUS_STACK_OVERFLOW)
```

There is no diagnostic for this. Anything approaching a megabyte belongs on
the heap, where the same 16 MB allocation succeeds and reports failure through
a null pointer you can test.

### Side by side

```mettle
var on_stack: Point;
var on_heap: Point* = new Point;
defer free(on_heap);

var fixed: int32[4];
var sized: int32* = malloc(4 * sizeof(int32));
if (sized == 0) { return 1; }
defer free(sized);
```

Both start zeroed. The left column ends itself; the right column is yours to
end. Reach `on_stack.x` with a dot and `on_heap->x` with an arrow, because one
is a value and the other is a pointer.

## The short answer

One value of a struct type:

```mettle
var n: Node* = new Node;
free(n);
```

Anything else, including arrays of any type:

```mettle
var xs: int32* = malloc(count * sizeof(int32));
free(xs);
```

`new` and `free` come from nowhere; `malloc` and its family come from
[`std/mem`](standard-library.md). Both release with `free`. There is no
`delete`.

## One struct

`new T` allocates one zeroed `T` and gives you a `T*`:

```mettle
import "std/io";
import "std/mem";

struct Node { value: int32; next: Node*; }

fn main() -> int32 {
  var n: Node* = new Node;
  n->value = 7;
  println("{n->value} next_is_null={n->next == 0}");
  free(n);
  return 0;
}
```

```text
7 next_is_null=true
```

The memory arrives zeroed, which is why `n->next` is already a null pointer.
`new int32[8]` returns an `int32[]` slice of eight zeroed elements, and
`alloc<int32>(8)` from `std/mem` is the same allocation as a function, for
generic code. Both align the block for the type, and both use the allocator its
[layout](metaprogramming.md#asking-a-type-for-its-layout) names. For a raw
pointer, use `malloc`, which aligns to 16 bytes.

## An array

Ask for the element count times the element size. `sizeof(T)` gives you the
second half:

```mettle
import "std/io";
import "std/mem";

fn main() -> int32 {
  var count: int64 = 8;
  var xs: int32* = malloc(count * sizeof(int32));
  if (xs == 0) { return 1; }
  defer free(xs);

  for i in 0..8 { xs[i] = i * i; }
  println("{xs[7]}");
  return 0;
}
```

```text
49
```

The pointer is typed, so `xs[i]` steps by the element size and needs no cast in
either direction. Sizes are `int64`; see [Sizes](#sizes) for the one cast that
is needed.

## A zeroed array

`calloc(count, size)` allocates and zeros in one step, which is what you want
for an array of structs you are about to fill in part:

```mettle
import "std/io";
import "std/mem";

struct Point { x: int32; y: int32; }

fn main() -> int32 {
  var n: int64 = 4;
  var pts: Point* = calloc(n, sizeof(Point));
  if (pts == 0) { return 1; }
  defer free(pts);

  for i in 0..4 { pts[i].x = i; pts[i].y = i * 10; }
  println("{pts[3].x},{pts[3].y} first_was_zero={pts[0].x == 0}");
  return 0;
}
```

```text
3,30 first_was_zero=true
```

`malloc` does not zero. `calloc` and `new` do.

## Growing one

`realloc` resizes, and may move the block. Assign its result to a new variable
first, because on failure it returns 0 and leaves the original alive: writing
`xs = realloc(xs, ...)` would lose the only pointer you had to it.

```mettle
import "std/io";
import "std/mem";

fn main() -> int32 {
  var cap: int64 = 2;
  var xs: int32* = malloc(cap * sizeof(int32));
  if (xs == 0) { return 1; }
  xs[0] = 1;
  xs[1] = 2;

  cap = cap * 4;
  var grown: int32* = realloc(xs, cap * sizeof(int32));
  if (grown == 0) { free(xs); return 1; }
  xs = grown;
  defer free(xs);

  for i in 2..8 { xs[i] = i; }
  println("{xs[0]} {xs[7]}");
  return 0;
}
```

```text
1 7
```

After a successful `realloc` the old pointer is stale. Any pointer you took
into the old block, `&xs[4]` for instance, is stale too, and using one is
reported as [M0111](memory-safety.md). Re-derive them from the new base.

## Releasing it

`defer free(p)` is the reliable form: it runs on every path out of the scope,
including an early `return` and a `break`.

```mettle
var xs: int32* = malloc(n * sizeof(int32));
if (xs == 0) { return 1; }
defer free(xs);
```

Put the `defer` immediately after the null check, so every path below it is
covered and none above it needs to be.

Free a buffer with the API that made it. A `malloc`, a `calloc`, a `realloc`,
or a `new` pairs with `free`. A `mem_alloc(h, ...)` pairs with
`mem_free(h, ...)`. An arena allocation is released with the whole arena. Do
not free stack storage, and do not free the same pointer twice.

## Structures that link

A list, a tree, or a graph is `new` per node and a walk to release them. Take
the next pointer before freeing the node holding it:

```mettle
import "std/io";
import "std/mem";

struct Node { value: int32; next: Node*; }

fn main() -> int32 {
  var head: Node* = 0;
  for i in 0..4 {
    var n: Node* = new Node;
    n->value = i;
    n->next = head;
    head = n;
  }

  var walk: Node* = head;
  while (walk != 0) {
    print("{walk->value} ");
    walk = walk->next;
  }
  println("");

  while (head != 0) {
    var next: Node* = head->next;
    free(head);
    head = next;
  }
  return 0;
}
```

```text
3 2 1 0
```

A null pointer is the integer `0`, so `head = 0` starts an empty list and
`walk != 0` ends the traversal.

## Strings

Concatenation allocates, and the result is an ordinary `string`:

```mettle
var greeting: string = "hello, " + name;
```

A `string` is a view, and the compiler frees one only while a single function
can follow it. Text kept in a struct or a collection goes in a
[`String`](standard-library.md#stdstring) from `std/string`, which frees its
bytes when it is dropped.

Building text piece by piece is better served by
[`std/strbuf`](standard-library.md) over an arena, which grows one buffer
instead of allocating per join.

Handing a string to C needs a nul-terminated copy, and `cstr` takes the
allocator to make it from, so the free is yours:

```mettle
var c: cstring = cstr(greeting, &malloc);
defer free(c);
```

[C interoperability](c-interop.md) covers that boundary.

## Sizes

Sizes are `int64`. Literals, `sizeof(T)`, arithmetic over them, and every
integer type up to `uint32` pass with no cast, because those widen. `uint64`
needs one, since the conversion can change the value and Mettle
[narrows loudly](types.md). Every length is an `int64`: a string's, a slice's
and an array's, so a length goes straight into a size:

```mettle
var copy: rawptr = malloc(s.length + 1);
```

## Failure is a null pointer

Every allocator returns `0` when it cannot satisfy the request. Test before
you use the result:

```mettle
var buf: rawptr = malloc(1024);
if (buf == 0) { return 1; }
```

The compiler reports a dereference of a pointer it can prove is null, as
[M0113](memory-safety.md), but it cannot prove anything about a value that
depends on how much memory the machine had. That check is yours.

## Choosing an allocator

Four surfaces, in the order you should reach for them.

| Use | When |
|-----|------|
| `new T` | One struct, and you want it zeroed |
| `new T[n]` / `alloc<T>(n)` | A zeroed slice whose length travels with it |
| `malloc` / `calloc` / `realloc` / `free` | Arrays, and anything whose lifetime you manage individually |
| [`std/arena`](standard-library.md) | Many allocations with one common end |
| [`std/alloc`](standard-library.md) | You need a separate heap, or its statistics |

### An arena

An arena bump-allocates and releases everything at once, which suits work with
one clear end: a request, a frame, a parse. Nothing is freed individually.

```mettle
import "std/io";
import "std/arena";

struct Point { x: int32; y: int32; }

fn main() -> int32 {
  var a: Arena* = arena_init(4096);
  defer arena_free(a);

  var pts: Point* = arena_alloc(a, 64 * sizeof(Point));
  if (pts == 0) { return 1; }
  for i in 0..64 { pts[i].x = i; }

  var mark: ArenaSave = arena_save(a);
  var scratch: uint8* = arena_alloc(a, 1024);
  if (scratch == 0) { return 1; }
  arena_restore(a, mark);

  println("{pts[63].x}");
  return 0;
}
```

```text
63
```

`arena_save` and `arena_restore` roll back to a point, which is how a
temporary working set costs nothing to release. `arena_reset` empties the
arena and keeps its chunks for reuse; `arena_free` returns everything.

### A heap of your own

`std/alloc` is Mettle's own thread-safe allocator, written in Mettle. Reach
for it when one heap for the whole program is the wrong shape, or when you
want the counters:

```mettle
import "std/io";
import "std/alloc";

fn main() -> int32 {
  var h: MemHeap* = mem_heap_create();
  if (h == 0) { return 1; }
  defer mem_heap_destroy(h);

  var buf: rawptr = mem_alloc(h, 4096);
  if (buf == 0) { return 1; }
  mem_free(h, buf);

  println("heap ok");
  return 0;
}
```

The `mx_` names, `mx_alloc` and friends, are the same allocator over one
shared default heap, for when you want it without carrying a handle.

## Where the memory comes from

On Windows the runtime reserves one range of address space and commits pages
from it. On Linux it maps anonymous memory, because a Linux build links no
libc. The same allocator runs on both.

A request up to 4 KiB is rounded up to a power of two, from 16 bytes. From
there to 128 KiB it is rounded up to whole 4 KiB pages. Blocks of one size
share a span: one page for blocks smaller than a page, one block for anything
a page or larger. Blocks up to 4 KiB pass through a small cache, one per
thread on Linux and one per group of threads on Windows, so most calls touch
no shared lock. A request over 128 KiB gets its own pages from the system and
gives them back on `free`.

When every block in a span is free, the span goes idle, and idle spans are
reused first. A span idle for 10 seconds goes back to the system, through
`MADV_DONTNEED` on Linux and a decommit on Windows. A program's footprint
follows what it used in the last few seconds and falls after a burst.

```mermaid
stateDiagram-v2
  [*] --> InUse: first block handed out
  InUse --> Idle: last block freed
  Idle --> InUse: reused
  Idle --> Returned: idle for 10 s, or malloc_trim
  Returned --> InUse: reused, pages fault back in
```

`METTLE_HEAP_DECAY_MS` sets the idle time in milliseconds, and 0 returns a
span as soon as it goes idle. `malloc_trim(0)` from `std/mem` returns every
idle span at once and gives 1 when it released any.

`--native-heap` routes `new` and the `malloc` family through
[`std/alloc`](standard-library.md) in place of the runtime's own path.

## What the compiler checks

Freeing twice, using a pointer after it is freed, leaking an allocation that
never escapes its function, and using a pointer into a block that was freed or
moved are all reported while compiling. [Memory safety](memory-safety.md)
lists the codes; [Borrow checker](borrow-checker.md) covers the derived-pointer
cases.

Add [`--safe`](memory-safety.md) for bounds checks at run time on the accesses
the compiler could not settle statically.

## Blocks left at exit

`--leaks` records every block the program takes and prints the ones still
allocated when it ends, grouped by the line that took them, largest first:

```mettle
import "std/io";
import "std/mem";
import "std/collections";

fn build_list(n: int32) -> List<int64> {
  var l: List<int64> = list_init<int64>();
  for i in 0..n {
    list_push<int64>(&l, (int64)i);
  }
  return l;
}

fn main() -> int32 {
  var l: List<int64> = build_list(20);
  forget(l);
  var xs: int32* = calloc(4, 4);
  var grown: int32* = realloc(xs, 4096);
  if (grown == 0) { return 1; }
  return 0;
}
```

```text
$ mettle run --leaks leak.mettle
leaks: 2 blocks still allocated at exit, 4352 bytes
  4096 bytes in 1 block from realloc at leak.mettle:17 in main
  256 bytes in 1 block from new at std/collections.mettle:32 in list_reserve<int64>, called from leak.mettle:8 in build_list
```

A block taken inside the standard library also names the line of your code
that called into it. A block that `realloc` moved is reported once, at the
`realloc`. A program that frees everything prints
`leaks: none, every block was freed`.

The report covers `new`, `malloc`, `calloc`, `realloc` and the strings that
interpolation and `+` build, from your code and the standard library. It runs
when `main` returns and when the program calls `exit`. It goes to stderr and
leaves the exit code alone. A block held in a global counts, since it is still
allocated. Memory that C code allocates on its own is not recorded.

```mermaid
flowchart LR
  A[new, malloc, calloc, realloc, built string] -->|address, size, line| T[leak table]
  F[free, string drop] -->|address| T
  T -->|main returns or exit| R[report by line]
```

The compiler inserts the records into the IR before it optimizes, so
inlining moves nothing and the report reads the same under `-O` and
`--release`. Each call from your code also records its line, which is how a
block taken inside `list_reserve` knows it came from `build_list`. That costs a
call per call, so `--leaks` is a debugging build. The table itself is
[`std/rt/leaks`](../stdlib/std/rt/leaks.mettle), written in Mettle.

## Closures

A capturing closure allocates an environment where the lambda is written, and
it lives as long as the closure value. [Declarations](declarations.md) covers
capture.

## See also

- [Memory safety](memory-safety.md)
- [Standard library](standard-library.md)
- [C interoperability](c-interop.md)
