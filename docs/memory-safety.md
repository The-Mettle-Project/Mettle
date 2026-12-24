# Memory safety

What the compiler proves about memory before your program runs, and what
`--safe` checks while it runs.

Two rules shape all of it. The compiler reports only what it can prove, so a
diagnostic here is a fact rather than a suspicion. And it never rejects a
program for want of an annotation: there is nothing to write, and nothing to
silence.

## Compile-time diagnostics

These run on every build. Each is reported once, at the line that does the
damage, with the line that set it up named in the message.

| Code | What it catches |
|------|-----------------|
| M0101 | Use after free |
| M0102 | Double free |
| M0103 | Returning the address of a stack local |
| M0104 | Storing a stack address in a global |
| M0105 | Access out of bounds |
| M0106 | A memory operation that overflows a stack array |
| M0107 | Memory leak |
| M0108 | Use after a pointer freed by a call |
| M0109 | Double free through a call |
| M0110 | A borrowed interior pointer outliving its scope |
| M0111 | A borrowed pointer invalidated by realloc |
| M0112 | A borrowed pointer invalidated by free |
| M0113 | Dereference of a null pointer |
| M0114 | Dereference of an unmapped constant address |
| M0117 | A loop that goes out of bounds |
| M0126 | Freeing memory that `malloc` did not return |
| M0127 | Reading a `malloc` block before anything wrote to it |
| M0140 | A fault that a run of `main` on some input reaches, found by `--explore` |
| M0128 | Two passes of a `@parallel` loop touching the same memory |
| M0129 | Reading a local before anything wrote to it |

`mettle explain M0101` prints the reasoning and the fix for any of them.

A bug that happens on every path to the line that does it is an error, and the
build stops. Use after free, double free, a null dereference, a pointer used
after its target died, a constant index past the end, and a `free` of memory
the allocator never handed out are all errors. A dereference of a small
constant address stays a warning, because freestanding code reads real
hardware there. A bug that
happens on only some paths is a warning, and so are leaks and a stack address
stored in a global, since a later line may still put either right.

A program that faults on purpose, to test a crash handler or a `--safe` check,
builds with `--allow-faults`. Each proof is then reported as a warning, and
the program compiles to the same code it would have without the analysis.

### Use after free and double free

```mettle
var p: int32* = malloc(16);
free(p);
free(p);
```

```text
error[M0102]: Double free of `p` (already freed at line 6)
```

Reading through the pointer instead gives:

```text
error[M0101]: Use of `p` after it was freed (freed at line 6); this is
use-after-free
```

Both fire when the freed pointer and the second use are provably the same
allocation on the same path. A free on one path followed by a use on the line
every path reaches is the same finding as a warning:

```mettle
if (flag > 0) { free(p); }
var v: int32 = p[0];
```

```text
warning[M0101]: `p` may already be freed here: a path to this line frees it at
line 5 and nothing reassigns it after
```

A loop that runs at least twice and frees a block on every pass, with nothing
giving the pointer a new block in between, frees it again on the second pass:

```mettle
for i in 0..3 {
  free(p);
}
```

```text
error[M0102]: `p` is freed on every pass of a loop that runs 3 times, and
nothing gives it a new block in between, so the second pass frees it again
```

### Freeing what the allocator did not hand out

`free` takes only the start of a block from `malloc`, `calloc` or `realloc`:

```mettle
var x: int32 = 5;
free(&x);
```

```text
error[M0126]: `free` releases only memory that `malloc`, `calloc` or `realloc`
returned, and `x` lives on the stack
```

The same error covers a stack array, a string literal, and a pointer into the
middle of a block, such as `p + 1`.

### Escaping stack addresses

Returning the address of a local, or of a field inside one, fails the build:

```mettle
fn leak() -> int32* {
  var p: P;
  return &p.x;
}
```

```text
error[M0103]: Returning the address of stack local `p`; the frame is destroyed
when this function returns, so the caller receives a dangling pointer
```

Storing one in a global is the same mistake with a longer fuse, and it draws
M0104.

M0103 also follows the address when it travels inside something else: a slice
of a stack array, a struct whose field holds a stack address, and a closure
that captured a pointer to a local.

```mettle
fn view() -> int32[] {
  var xs: int32[4] = [1, 2, 3, 4];
  return xs;
}
```

```text
error[M0103]: Returning a slice of stack array `xs`; the frame is destroyed
when this function returns, so the caller's slice points at dead storage
```

### Leaks

M0107 fires when an allocation never escapes the function, is never returned,
stored, or passed on, and is never freed. It stays quiet when ownership leaves
the function, because then the leak is somebody else's to prove.

An early `return` that leaves an allocation behind is a leak on that path, and
the warning points at the `return`:

```mettle
var p: int32* = malloc(64);
if (n < 0) { return -1; }
```

```text
warning[M0107]: `p` leaks on this return: it holds an allocation that is not
freed, returned, stored, or passed on before here
```

A return guarded by a test of the pointer itself, as in `if (p == 0) { return
-1; }`, is the failed-allocation path and is left alone.

The solver applies the same rule to a return inside a loop. The loop passes a
block on only if it stores, passes to a call or assigns to a global a value
made from a pointer to that block, so a loop that only counts entries in a
field of the block keeps its leak on an early return.

### Constant out-of-bounds

An index the compiler can fold is checked against the array's declared size:

```mettle
var a: int32[4];
a[7] = 1;
```

```text
error[E0003]: Array index 7 is out of bounds for 'int32[4]' (size 4)
```

M0117 covers the loop version, where the bound and the length are both known
and the bound is larger:

```mettle
var a: int64[8];
for i in 0..9 { a[i] = (int64)i; }
```

```text
error[M0117]: This loop runs `i` up to 8, but `a` has 8 elements (valid
indexes 0..7); the final iteration reads or writes past the end
```

The same three spellings are covered: `for i in 0..9`, `for i in 0..=8`, and
the `while` loop they desugar to. The check needs a constant start, a constant
bound, one `i = i + 1`, and no way out of the loop early, so anything it cannot
prove it leaves alone.

M0105 also checks a constant index against a block whose size `malloc` was
given as a constant, and against a slice taken from an array of known length.
The first catches the size passed in elements where `malloc` counts bytes:

```mettle
var p: int32* = malloc(4);
p[3] = 1;
```

```text
error[M0105]: Index 3 is past the end of the block `p` points to: 4 bytes hold
1 element of 4 bytes
```

### Indexes the solver decides

Every array, slice and string index, and every load or store whose object is
known, is also checked by the solver built into the compiler. The object is
known for locals, globals, string literals, and blocks from `malloc`, `calloc`
and `new`, and it stays known through pointer arithmetic, struct fields,
copies and calls. The index can be any expression of constants, parameters,
loop counters and values read from memory.

An access is an error when every path that reaches it goes out of bounds:

```mettle
fn get(i: int32) -> int32 {
  var a: int32[8];
  if (i >= 8) { return a[i]; }
  return 0;
}
```

```text
error[M0105]: Every path to this line goes out of bounds: it reaches index 8 of
`a`, which holds 8 elements
```

A call to `memcpy` or `memmove` is a write of its length at the destination and
a read of its length at the source, `memset` is a write and `memcmp` reads its
length from both blocks. These calls change only the block they write, so a
value held in a global survives them. The length can be any expression the
solver can follow, and a length that reaches a callee through a parameter is
checked at each call. A function that calls itself is summarized four times,
each pass reading the last and the first reading a summary that writes and
frees nothing, so a value it returns from three calls deep is known exactly.
When the last two passes disagree on what the function writes or frees, the
summary is dropped and its callers treat the call as unknown. A loop that
assigns a call's result on one pass keeps that value after the loop when the
callee writes nothing, whether the call is direct, through a function
pointer or a table of them that the loop sets, or recursive. A call that
writes a known value through an out parameter counts as a store. A guard
written `a && b` counts as one condition. An inner loop with a known small
trip count turns its guard into a condition on the outer loop's counter, and
the outer loop keeps a value that one of its passes sets. When nothing calls
`main`, an integer global declared in the same file holds its initializer, or
zero, when `main` begins:

```mettle
fn copy_into(n: int64) -> int32 {
  var dst: uint8[16];
  var src: uint8[64];
  memset(&src[0], 1, 64);
  memcpy(&dst[0], &src[0], n);
  return (int32)dst[0];
}
fn main() -> int32 { return copy_into(32); }
```

```text
error[M0105]: This call to `copy_into` goes out of bounds: it reaches 32 bytes
at offset 0 of `dst`, which holds 16 bytes
```

Inside a loop it is an error when the loop goes out of bounds on every run
that enters it. The compiler counts the passes of a loop whose counter moves
by a fixed step and whose test compares that counter with a value the loop
does not change, so the last pass of `for i in 0..=n` is known for any `n`:

```mettle
fn fill(n: int64) {
  var p: int32* = malloc(n * 4);
  for i in 0..=n { p[i] = 1; }
  free(p);
}
```

```text
error[M0117]: This loop goes out of bounds: it reaches 4 bytes at offset 8 of
the block it points into, which holds 8 bytes
```

The example value in the message comes from the smallest case the solver
finds: here `n` is 2.

A call is an error when it hands a function an object too small for what that
function does with it. Each function is checked once, and its callers reuse a
summary of the accesses it makes through its parameters:

```mettle
fn set(p: int32*) { p[9] = 1; }

fn main() -> int32 {
  var a: int32[4];
  set(&a[0]);
  return a[0];
}
```

```text
error[M0105]: This call to `set` goes out of bounds: it reaches 4 bytes at
offset 36 of `a`, which holds 16 bytes
```

The summary also carries accesses to a block the function allocates itself
when the block's size depends only on the parameters. A count whose size
product wraps is reported at the call that passes it:

```mettle
fn make_filled(n: int32) -> int32* {
  var p = (int32*)malloc(n * 4);
  p[n - 1] = 7;
  return p;
}

fn main() -> int32 {
  var p = make_filled(1073741825);
  return p[0];
}
```

```text
error[M0105]: This call to `make_filled` goes out of bounds: it reaches 4
bytes at offset 4294967296 of the block it points into, which holds 4 bytes
```

An index that the tests before it bound by the length itself, so that the
index can equal the length, draws a warning:

```mettle
if (i >= 0 && i <= 8) { return a[i]; }
```

```text
warning[M0105]: The tests before this line let it reach index 8 of `a`, which
holds 8 elements
```

An index that one branch sets to a value past the end draws a warning when
every input that takes that branch faults. The branch can test anything, a call
result included; the index on it has to come from the program's own values:

```mettle
var idx: int64 = 0;
if (rand() % 2 == 0) { idx = 9; }
return a[idx];
```

```text
warning[M0105]: A path to this line goes out of bounds on every input that
takes it: it reaches index 9 of `a`, which holds 8 elements
```

A variable a counted loop assigns on some passes keeps that value after the
loop. When the loop's bounds fix how many passes it runs, the compiler decides
whether any pass assigned it, so `if (i == 7) { p = 10; }` inside `for i in
0..10` leaves `p` at 10 for every line after the loop. The same holds for a
store to a struct field, an array element, a field reached through a pointer
or a global, when it is the only write to that object in the loop, and for a
store that a `continue` on the other passes skips. The condition has to depend
on the pass alone: a test against a parameter leaves the value unknown.

A block a loop frees through a field that nothing in the loop writes is the
block the field held before the loop, whichever pass frees it. A loop that
writes a block through such a field at offsets it can name leaves the other
bytes of the block unwritten.

The bounds checks that a debug build inserts do not count as tests. An index
the code never tested, or a product of two unknowns such as `row * width +
column`, is left to `--safe`.

### Frees on paths that never meet

A free on one branch and a use on another branch whose test excludes the first
are not reported. The compiler records the conditions of the `if` and loop
tests that led to each free, and drops the warning when the conditions at the
use cannot hold together with them:

```mettle
if (x > 3) { free(p); }
if (x <= 3) { use(p[0]); free(p); }
```

A variable assigned between the two tests, or one whose address is taken,
breaks the connection, and the warning stays.

### Frees, nulls, leaks and stack addresses the solver decides

The solver that decides indexes also tracks, for every object it knows, whether
the object has been freed, whether anything has written to it, whether this
function allocated it, and whether a pointer to it left the function. It
follows pointers through struct fields, arrays of pointers, globals, copies of
structs, methods and calls, so a block freed through `b.p` is the block read
through a copy of `b`:

```mettle
struct Box { p: int32*; }
fn close_box(b: Box*) { free(b.p); }

fn main() -> int32 {
  var b: Box;
  b.p = malloc(16);
  close_box(&b);
  return b.p[0];
}
```

```text
error[M0101]: This reads memory freed at line 7
```

Each function is checked once. Its callers reuse a summary of which memory it
frees and which memory it reads or writes, named by a path from a parameter or
a global such as "the pointer at offset 0 of the first argument", with the
condition under which it does so. A call to a function that reads a pointer
and then frees it, like most `close` functions, is a read followed by a free.
A function that returns a block it just allocated, such as a wrapper around
`malloc`, hands each caller a block of its own.

The summary also records the pointers a function leaves behind when it
returns: a parameter stored into memory the caller reaches, and the address of
one of the function's own locals stored there or returned inside a struct or a
slice. A store only counts when every return leaves the same pointer in the
same place. The caller then knows that `h.p` holds the pointer it passed, so a
block freed through a later call is the block read through `h.p`, and a read
through a pointer to the callee's dead frame is an error:

```mettle
fn leave_local(out: int32**) {
  var x: int32 = 5;
  *out = &x;
}

fn main() -> int32 {
  var p: int32*;
  leave_local(&p);
  return *p;
}
```

```text
error[M0110]: This reads `x`, a local of `leave_local` that died when
`leave_local` returned at line 1
```

A function that returns a block it allocated, or null, hands its caller a
block of known size. The size comes from the callee's own `malloc` or `calloc`
in terms of its parameters, so `make_ints(10)` built on `malloc(n * 4)` gives
the caller a 40 byte block whose accesses, frees and leaks are checked like
any other. When the callee returns null on a path it can name, such as
`if (n > 1000)`, the caller's pointer is null exactly on that path, and the
block counts as allocated only on the others.

A block from `malloc` that nothing has tested for null draws M0113 when a
callee writes or reads it, as long as the callee does not test it first, and
a function that returns such a block, or returns null when it chooses to,
passes the same duty to its caller. A function that leaves a value in memory
its caller passed, as in `fn set_index(out: int64*) { *out = 10; }`, hands
that value back when every return leaves the same one, so `buf[at]` after
`set_index(&at)` is checked against 10.

The value can depend on what the field held when the call began. A function
that reads a field of memory its caller passed before writing any memory
names that value, so `retain` leaves `refs + 1` and `release` frees when
`refs - 1` is 0, and the caller substitutes the count it holds: the last
release is a certain free and every earlier one frees nothing. A free that
follows a loop in the callee keeps the part of its condition that names the
caller's values, so a release after a loop still frees nothing while a
second reference is held.

`realloc` hands back a new block, and frees the old one on the path where the
result is not null. A pointer into the old block read after the call is
reported, and the old block stays usable on the branch that tests the result
for null, which is how C code keeps it when memory runs out. A copy of a
struct or a slice copies the pointers inside it, so a slice of a local array
returned inside a struct is the same dead local.

A loop that frees a block on one pass and reads it on the next is reported at
the read:

```text
warning[M0101]: This reads memory that a previous pass of the loop can free at
line 11
```

A pointer taken before a loop into memory the loop frees, such as a pointer to
an element of a list that the loop grows until it reallocates, is reported
where it is read after the loop.

Each loop body is checked a second time, starting from the state a pass leaves
at the jump back to the top. A block that one pass frees and hands to the next
pass through a variable or a struct field is reported where the next pass uses
it:

```mettle
for i in 0..n {
  t = t + b.p[0];
  free(b.p);
  var q: int32* = malloc(16);
  if (i == 1) { free(q); }
  b.p = q;
}
```

```text
warning[M0101]: This reads memory that a previous pass of the loop can free at
line 5
```

A call to a function that writes only named globals forgets only those
globals. The fields of a local whose address it receives stay known, so a block
freed through one field after the call is the block read through another.

A function whose every write through a parameter is a store at an offset the
summary can name tells its callers which bytes it wrote. A caller that hands it
a fresh block still knows which bytes nothing wrote, and a function that only
reads through a parameter has its reads checked against the bytes the caller
wrote. A loop that writes a block only at offsets it can name leaves the other
bytes unwritten for the lines after it.

A loop that writes `t[i].kind` for every `i` writes the `kind` field of each
element and nothing else, so a later read of `t[2].value` reads the block
before anything wrote it. The same holds when the loop sits in a callee: the
summary records that each pass writes one field at a fixed stride, and the
caller marks that field of every element written. The stride has to be a
constant, and a power of two when the index is narrower than 64 bits.

A function that frees a pointer it was passed tells its callers the offset it
frees at, so `release(p + 1)` is reported where it is called. A function that
returns the address of a global hands that global to its callers, so freeing
the result of `fn cell() -> int32* { return &g; }` is reported.

A `string` built at run time, by interpolation or concatenation, owns its
bytes, and dropping the string frees them. A view of those bytes, taken with
`str_slice` or any function whose result points into its argument, still
points at them after the drop:

```mettle
var v: string = "";
if (n > 3) {
  var t = "hello {n}";
  v = str_slice(t, 0, 3);
}
return (int32)v[0];
```

```text
error[M0101]: This reads memory freed at line 9
```

A function that returns such a view, or a pointer to a block it freed, is
reported at the return:

```text
error[M0101]: This returns memory freed at line 5
```

A dereference of a `malloc` or `calloc` result that no test against null
reaches is a warning, because both return null when memory runs out:

```text
warning[M0113]: This writes memory from `malloc` at line 20 before testing the
pointer for null, and `malloc` returns null when memory runs out
```

| Code | Reported when |
|------|---------------|
| M0101, M0108 | a read or write reaches freed memory, directly or inside a call |
| M0102, M0109 | a free reaches memory already freed, directly or inside a call |
| M0126 | `free` gets a local, a global, a string literal or a pointer into the middle of a block, directly or inside a call |
| M0113 | a dereference reaches a pointer that the code tested against null, that holds a literal null on some path, that comes from a function returning null on some path, or that comes from `malloc` or `calloc` with no test against null |
| M0127 | every path reads a `malloc` block before any write to it |
| M0129 | every path writes part of a local array or struct and then reads a part it never wrote, or reads a scalar directly after its address went only to calls that never write through it |
| M0107 | every path drops the last pointer to a block this function allocated, at a return, at the end of a loop pass, at the return of `main`, or where the global holding it is overwritten |
| M0103, M0104 | a return hands back a local's address, or leaves it in memory the caller can reach |
| M0128 | two passes of a `@parallel` loop reach the same bytes and at least one writes them |

The rule for errors is the one above: every path to the line is an error, some
paths are a warning. Leaks, unwritten reads and addresses left behind are
warnings, except a scalar whose address went to calls that never write
through it: reading that scalar by name is an error, as reading any scalar
nothing assigned is. A local array or struct starts zeroed, so reading one
nothing has touched reads its zero value and draws nothing. Once the program
writes part of it, reading a part it never wrote draws M0129 as a warning. A
read that only feeds a store back to the same place, such as
`counts[c] += 1`, counts up from the zero on purpose and draws nothing, and so
does a copy of the whole value. A null report needs a reason in the program to
think the pointer is
null, so a parameter nobody tested is never reported. `main` reports a block
it still holds at its return when nothing else reaches it, as a leak checker
does at exit. A block stored in a global stays reachable and is not reported
until the global is overwritten with no call in between that could have
copied it elsewhere.

### Faults found by running the program

The solver reports a fault when every input that takes some path reaches it.
A length read from a file, a line with one field too many or a width and
height whose product wraps go wrong only for some files, so the solver stays
quiet on them. When `main` takes `argc` and `argv`, `mettle check` also
executes it symbolically in the compiler's interpreter, with `argv[1]` naming
a file whose bytes are symbols.

Each run carries every value computed from the input as a bit-vector term over
the input's bytes. Each branch on such a value adds a condition to the run's
path. Each load, store, `memcpy`, `memmove`, `memset` or `memcmp` whose
offset, length or block size comes from the input asks the SMT solver whether
the same path can reach that line out of bounds. The file's length is a symbol
too, so the answer can be a longer or shorter file, padded by repeating its
own bytes. When the full path rules it out, the solver asks again keeping only
the latest test of each loop branch: an earlier loop exit pins a width the
fault needs to change. Each answer, and each path with one branch turned the
other way, gives a new file that runs in turn; the solver keeps every byte the
turned branch does not need. A branch on one or two bytes is decided by
evaluating the path's terms for each value of those bytes, constants from the
terms first, and the result is kept for the next run with the same terms and
the same other bytes; only wider branches and bounds queries go to the SAT
solver. The search starts from a few short files and from each one-byte
constant the program compares against, repeated 4, 16 and 64 times on a line.
It goes depth first, turning the branches tried least so far first, and also
runs each file one byte shorter, one byte longer and repeated twice, which
reaches the second record of a parser. No file runs twice. Each run gets
100,000 interpreter steps; files the solver built to reach a fault share eight
million more. The search stops after six million interpreter steps in all, 250
expanded files, 300 SAT branch solves or 200,000 SAT conflicts on bounds
queries, so the same program gets the same answer on any machine; a ten second
limit only guards against a runaway. A 32-bit magic number, or a width and
height whose product wraps to a small block, take the solver: random changes
almost never hit them.

`mettle check --explore` runs the same search and then three more seconds
of random changes: it keeps the files that reach code no earlier run
reached, and changes them byte by byte, using the constants the program
compares against.

```text
error[M0140]: This line writes 8 bytes at offset 32 of a local or global
object, which holds 32 bytes when `main` runs on the input `,,,,`
```

A report means a run on that input faulted on that line, and the input is
shrunk to the shortest one that still does. Runs that branch on a value the
interpreter could not compute, such as the result of a C function it does not
model, are dropped. While exploring, the interpreter reads files but refuses
every write, removal, rename and system call, `exit` and `abort` end the run,
and an allocation over 16 MiB returns null.

## Bounds checks in release builds

A release build keeps a check on every array, slice and string index that the
solver cannot prove inside its bounds. An index that goes out of bounds stops
the program with `Fatal error: array index out of bounds` or
`Fatal error: Slice index out of bounds`. On x86-64 the report then names the
function and walks the stack, as it does for
[a fault](compilation.md#when-a-program-faults):

```text
Fatal error: Slice index out of bounds
  --> table.mettle:3:11 in pick
Stack trace:
  #0 pick at table.mettle:3:11 (0x000000014000440B)
  #1 main at table.mettle:7:1 (0x000000014000444A)
Lines above are where each function is declared; rebuild with -s for the exact statement.
```

With `-s` the report names the statement, the index and the length.
`--no-crash-report` leaves the first line alone. `--no-bounds-checks` drops the
checks the solver could not prove.

A release build also checks a pointer for null where the access lies past the
first 4096 bytes at a known offset, a field deep in a large struct or a large
constant index. A nearer access faults on the empty first page, and the crash
handler names it a null pointer.

The solver asks the same question at each index as for the diagnostics above:
can any path reach this line with the index outside the extent. When the
answer is no and the proof checker accepts the solver's refutation, the
release build drops that check. The proof does not lean on
the check itself or on any other check. A check inside a function also goes
when every direct call to the function proves the index inside its bounds and
nothing takes the function's address, exports it or names it from assembly.
Debug builds keep every check.

A counted loop that still holds a check runs in two versions. Before the loop,
one test asks whether the counter starts at zero or above and the loop bound
fits both the counter's type and every extent the loop indexes by that
counter. When it does, a copy of the loop without those checks runs, and the
vectorizers and the other loop rewrites take that copy as they would take a
loop with no checks. When it does not, the original loop runs with every check
and traps at the same index it always would. The counter must step by one, the
bound and the extents must not change inside the loop, and no pointer to the
slice that holds an extent may leave the function.

```bash
METTLE_BOUNDS_PROOFS=1 mettle --release program.mettle
```

prints how many indexes the build has, how many the solver proved, why the
rest stayed checked, and how many loops run in two versions.
`METTLE_BOUNDS_PROOFS=2` lists each unproven index with its reason. Over the
67 benchmarks the checked builds run with a geometric mean of 0.3% faster than
`--no-bounds-checks`, which is inside the noise. `btree_index` pays 6.5%: its
binary search indexes a node's key array by the node's `count` field, and
nothing in the program bounds `count` by the array's length.

## Runtime checks with `--safe`

```bash
mettle --safe --release --build program.mettle
```

`--safe` keeps bounds checks in release builds. Each tracked allocation has an
identity that includes a generation. The compiler carries that identity beside
values, leaving source syntax, native pointer width, struct layout and calling
conventions intact. Checks use the original allocation's bounds and lifetime.
Reusing an address does not make a stale identity valid again.

On a RISC-V target `--safe` also keeps the null and bounds checks under
`--release`. See [RISC-V](riscv.md#checked-and-unchecked-builds).

The compiler carries identities through scalar copies, pointer arithmetic,
integer conversions, fields, byte copy loops, `memcpy`, `memmove`, compiled
calls, recursion and function pointers. Aggregate arguments and results carry
byte metadata through a separate call frame. Return metadata is saved before
stack records are retired. Static pointer initializers and string literals
receive metadata too.

A floating value carries no identity. Loading one reads no metadata, and
storing one leaves the identity of the bytes it overwrites in place.

Known allocator calls register new regions and retire freed regions. Taking a
known allocator's address selects a checked wrapper with the same signature.
The checks reject double free, interior free and free of stack or global memory.
Successful `realloc` creates a new identity even if the address stays the same.
A failed resize with a nonzero size keeps the old identity live. A zero size
retires it, matching the owned allocators.

Checks reject null access, an unknown identity, a dead identity and an access
outside the original allocation. Exact bounds also apply when two live objects
share a registry granule. Metadata allocation failure and unsupported address
ranges stop the program rather than silently skipping protection. A failed
check reports the access and exits with status 1.

### What survives, and what it costs

A check that cannot fail is deleted. So is a check on bytes that an earlier
check in the same straight run of code already validated for the same origin,
when nothing between the two can free memory. What is left is resolved into
one of four shapes, cheapest first.

- A comparison against an extent the program already states.
- One check in front of a loop, covering the whole range the loop walks.
  The counted span saturates rather than wrapping, so a trip count that
  cannot be bounded reaches the check as an oversized range and not as an
  empty one. The failure still names the first element that left the
  allocation, not the offset the loop started from.
- One resolution in front of a loop the analysis cannot settle, and a
  comparison at each access against what it resolved. A resolution comes
  back empty when the origin names nothing live, and that case is sent to
  the full check: reading it as a limit would let every access in the loop
  through, which is where an escape costs the most.
- One record in front of a loop that reloads its pointer on every pass and
  frees nothing. The record holds an identity, the start of its allocation
  and the last offset an access of that size may take. Each access compares
  the pointer's identity and address against the record. A mismatch runs the
  full check and refills the record.

A pointer loaded from a fixed address inside a loop reads its identity
straight from the metadata word for that address, which is found once in
front of the loop.

Everything else asks the runtime which allocation the pointer came from.
`--explain` reports the split for a build, and names the reason each
survivor survived.

The `main` a program declares takes its arguments from the process rather
than from a compiled caller, so no call frame carries their origins. The
argument vector and each of its strings are described at entry instead,
which is what makes indexing either one a checked access.

## Foreign memory

An unknown C pointer has no bounds or lifetime that the compiler can verify.
Dereferencing it under `--safe` traps. A caller that knows the foreign owner's
contract can describe a borrowed region through `std/mem`:

```mettle
memory_region(pointer, byte_count);
// Use pointer while the foreign owner keeps these bytes live.
memory_region_end(pointer);
```

`memory_region` asserts that the whole range exists and stays live. It does not
validate the foreign allocation. `memory_region_end` retires the record and
leaves the actual release to its owner. Keep the original address for ending
the region. Describe the region before making aliases that need its identity.
Declaring the exact same live range keeps its identity. A different range gets
its own record. Replacing a record at the same start address retires its old
identity, so use this API for foreign memory whose contract you control. A
pointer with no identity whose address lies inside a described region is
checked against that region, whichever module described it.

This API is a trust boundary. A false extent or a foreign owner that frees the
memory too soon can defeat the checks. Foreign code and assembly still control
their own memory operations. Rebuild Mettle dependencies with `--safe` to carry
identities through their calls; an unchecked library does not supply metadata.

## Scope and remaining limits

These checks do not yet establish complete memory safety for every program.

| Case | Current limit |
|------|---------------|
| Raw pointer indexes | Debug and release builds check array, slice and string indexes. An index through a raw pointer, such as `p[i]` on a block from `malloc`, is reported only when the solver can decide it, and is checked at run time only under `--safe`. A use after free or a dangling read the solver cannot decide is the same: no report and no run-time check outside `--safe`. |
| Concurrent access and free | Registry writes take a lock. Reads take none and retry on a record that changed under them. Nothing holds the allocation live between the check and the machine access. The program must synchronize its accesses and lifetimes. |
| Concurrent value and metadata writes | The machine store and its metadata update are separate operations. Data races can make them disagree. |
| Foreign code, assembly and callbacks | Their accesses and lifetime changes need a trusted contract. A function entered from unchecked code, a thread entry point for one, resolves each pointer argument by address: one inside a live tracked allocation gets that allocation's identity, and any other has none. |
| Foreign pointer reconstruction | C can transform or copy a pointer without supplying its origin. A later checked dereference rejects the unknown result. |
| Allocation size arithmetic | Arithmetic still follows the core language. A size expression can wrap before it reaches the allocator. Checks use the resulting allocation extent, so an access past a wrapped size is reported in the function and at calls that pass the count. A wrapped size nothing indexes past is not reported. |
| Pointers a loop reassigns | The second check of a loop body sees what one pass hands to the next. A value that passes through two or more variables over several passes before it goes wrong, such as a pointer moved from `cur` to `prev` to `prev2`, is left to `--safe`. |
| Other targets | The regression matrix covers native Windows and Linux on x64. It does not establish equivalent coverage for other backends. |

### What it costs

The compiler still removes checks it can prove unnecessary. What is left is not
cheap. Carrying an origin beside a value means a metadata read for every load
that could be part of a pointer, and a byte loaded from the heap qualifies:
reassembling a pointer one byte at a time is a thing programs do, and the
checks would be defeated by refusing to follow it.

Measured on this repository's example kernels, each reporting its own inner
loop rather than process time, pinned to one core and taken as the best of
fifteen interleaved runs, `--release --safe` against `--release`:

| Kernel | Plain | Checked | Ratio |
|--------|------:|--------:|------:|
| aos_sum | 112.1 ms | 110.0 ms | 1.0x |
| heapsort | 14.5 ms | 179.4 ms | 12x |
| base64_encode | 20.1 ms | 897.3 ms | 45x |

Read a ratio only where both sides do the same work. A benchmark that repeats
an invariant computation is folded to one pass in an unchecked build, and the
checks stop that fold, so the figure that comes out compares one pass against
several hundred. `crc32`, `dot_product`, `binary_search` and `sort_insertion`
all report unchecked times too fast to be doing the work, and their ratios
say nothing about what a check costs.

Where the two sides do agree, the cost is the per-access checks the resolution
could not remove plus, on anything that walks bytes, the metadata read that
keeps a pointer's origin when a program reassembles one out of them. The
analysis that removes those reads proves an allocation carries no origins only
when it can see every write into it, so a buffer filled from something it
cannot follow keeps them all.

Treat `--safe` as a mode for testing and for programs where the guarantee is
worth the factor, not as a release default. Earlier timing claims for the
address registry alone do not measure this implementation.

## Tests

Run the focused compiler matrix from the repository root:

```bash
python tests/run_safety_identity.py --compiler bin/mettle.exe
```

On Linux, pass the Linux compiler path. The matrix checks valid results and the
expected trap messages in debug and release builds with both allocators.

```bash
python tests/run_safety_optimizer.py --compiler bin/mettle.exe
```

This one holds the resolution to what it resolved before. It checks that the
two vectorized fixtures still vectorize under `--safe --release`, that the
targeted regressions still trap, and that every source in a fixed corpus
reports the same diagnostic, character for character, that it reported when the
corpus was recorded. A resolution that quietly stops proving what it used to
prove costs speed; one that quietly stops checking what it used to check looks
identical from outside, which is what the corpus is for.

`tests/safety_runtime_test.c` separately checks registry bounds, generations,
metadata copies, allocation failure, call frames and the counted-span helper.
The Windows harness also checks thread isolation and concurrent registry
replacement. Both runners are cases in `tests/run_tests.ps1`, so a full suite
run covers them.

## See also

- [Borrow checker](borrow-checker.md)
- [Heap allocation](heap-allocation.md)
- [Diagnostics](diagnostics.md)
