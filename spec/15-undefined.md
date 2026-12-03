# 15. Undefined behaviour

The list is complete for this edition. Signed overflow, shifts by any count,
reading a zeroed local, integer division by zero and out-of-range casts are
not on it: chapters 5 and 6 define them or make them faults.

## 15.1 Memory

`beh.undefined.bounds` Reading or writing through a pointer, array, slice or
view outside the object it refers to, except where `expr.place.slice-bound`
makes the access a fault.

```mettle reject E0003
fn main() -> int32 {
  var xs: int32[3] = [1, 2, 3];
  return xs[5];
}
```

> Undefined behaviour the implementation can see is usually rejected, as
> here. `mettle --safe` turns the rest of this section into faults at run
> time ([memory-safety.md](../docs/memory-safety.md)).

`beh.undefined.lifetime` Accessing storage after it was freed, after the
local that occupied it went out of scope, or before it was allocated; and
freeing storage twice or storage the allocator did not return.

```mettle reject M0101
import "std/mem";

fn main() -> int32 {
  var p: int32* = malloc(16);
  if (p == 0) { return 1; }
  p[0] = 1;
  free(p);
  return p[0];
}
```

```mettle fault flags=--allow-faults,--safe warns=M0101
import "std/mem";

fn main() -> int32 {
  var p: int32* = malloc(16);
  if (p == 0) { return 1; }
  p[0] = 1;
  free(p);
  return p[0];
}
```

```text
freed
```

`beh.undefined.null` Reading or writing through the null pointer. A hosted
implementation may make it a fault.

> On Windows and Linux the first page is unmapped, so `mettle` programs fault
> on small offsets from null and no check is emitted under `--release`.

`beh.undefined.align` Reading or writing through a pointer that is not
aligned for its type, on a target whose instructions require alignment.

`beh.undefined.const` Writing to the bytes of a string literal or to a
`const`, through a pointer.

## 15.2 Concurrency

`beh.undefined.race` Two threads, or two iterations of a `@parallel` loop, or
two work items (`dev.order.race`), that access one location without
synchronization, at least one writing.

## 15.3 Foreign code

`beh.undefined.extern` Calling an `extern` whose definition has different
parameter or result types, a different calling convention, or an effect its
`with` clause denies.

`beh.undefined.asm` An `asm` block that breaks `ffi.asm.block`: it fails to
restore a preserved register or the stack, or writes memory the program does
not own.

`beh.undefined.noreturn` Returning from a function marked `@noreturn`.

> `mettle` 0.18.0 accepts `@noreturn fn stop() { }` and does not diagnose the
> return.
