# Memory bugs the clang analyzer misses

Five small programs, each written twice: once in Mettle and once in C, line
for line. Each holds one memory bug. `mettle check` reports all five. The
clang 23.1.7 static analyzer reports none of them with its default checkers,
with every alpha memory checker turned on, or with loop unrolling, loop
widening, deep mode and a node budget of ten million.

```powershell
.\examples\vs_clang\compare.ps1
```

```text
clang version 23.1.7 (https://github.com/llvm/llvm-project 6532c21545b74e8dbc62183785d397da73e2442e)

== grow
mettle  warning[M0101]: This reads memory that a path to this line frees at line 27
clang   default nothing
clang   alpha   nothing
clang   deep    nothing

== handoff
mettle  warning[M0101]: `next` may already be freed here: a path to this line frees it at line 17 and nothing reassigns it after
mettle  warning[M0101]: This reads memory that a previous pass of the loop can free at line 17
clang   default nothing
clang   alpha   nothing
clang   deep    nothing

== clear
mettle  error[M0105]: This call to `clear` goes out of bounds: it reaches 4 bytes at offset 128 of `samples`, which holds 128 bytes
clang   default nothing
clang   alpha   nothing
clang   deep    nothing

== window
mettle  error[M0117]: This loop goes out of bounds: it reaches 4 bytes at offset 4 of the block it points into, which holds 4 bytes
clang   default nothing
clang   alpha   nothing
clang   deep    nothing

== race
mettle  warning[M0128]: Two passes of this @parallel loop can touch the same bytes of `level`: one writes here while the other reads them
clang   default nothing
clang   alpha   nothing
clang   deep    nothing
```

`compare.ps1` takes `-Mettle` and `-Clang` to point at other builds. The
`alpha` run adds `alpha.core`, `alpha.unix`, `alpha.security` and
`optin.portability` to the default checkers. The `deep` run adds
`unroll-loops`, `widen-loops`, `mode=deep`, `max-nodes=10000000`,
`max-inlinable-size=1000`, `ipa-always-inline-size=50` and
`aggressive-binary-operation-simplification` on top of that.

Built with `mettle --safe --allow-faults --build`, the four sequential
programs stop at run time on the line the compiler named:

```text
grow     Fatal error: use of memory after it was freed: 4 bytes at offset 4 of a 128 byte allocation (line 29)
handoff  Fatal error: use of memory after it was freed: 4 bytes at offset 0 of a 64 byte allocation (line 12)
clear    Fatal error: memory access outside its allocation: 4 bytes at offset 128 of a 128 byte allocation (line 2)
window   Fatal error: memory access outside its allocation: 4 bytes at offset 400 of a 400 byte allocation (line 6)
```

## A pointer held across a vector that grows

[`grow.mettle`](grow.mettle) keeps a track list with room for 16 entries,
takes `lead = &t.data[0]`, then adds 40 more. The seventeenth `add` calls
`realloc`, which frees the block `lead` points into, and the read of
`lead.range_m` after the loop is a use after free.

Mettle reads the summary of `add`: on the path where `len == cap` it frees
`t.data` and stores the new block there. A pointer taken before a loop into
memory a call inside the loop can free is checked where it is read after the
loop.

## A block freed on one pass and read on the next

[`handoff.mettle`](handoff.mettle) swaps a frame's sample buffer on every pass.
On pass 6 a stray `free(next)` releases the new buffer before it is stored in
`f.samples`, and pass 7 reads it.

Mettle checks every loop body twice: once from the state at entry, and once
from the state a pass leaves at the jump back to the top, so a block one pass
frees and hands to the next through a struct field is reported at the read.
By default clang walks a loop body at most four times on one path, and pass 7
is the eighth.

## An inclusive loop in a callee

[`clear.mettle`](clear.mettle) zeroes `0..=n`, which is `n + 1` elements, and
`main` passes a 32 element array with `n = 32`. The error is reported at the
call, with the access inside `clear` named in a note.

Mettle checks `clear` once and stores a summary of what it writes through `p`,
with the last pass of `0..=n` expressed in `n`. The caller puts its own
`samples` and `32` into that summary and asks the solver whether the extent
holds.

## An inclusive loop over a block sized by a parameter

[`window.mettle`](window.mettle) allocates `n * 4` bytes and writes `0..=n`.
The bug holds for every `n`, so Mettle reports it inside `window` without
looking at the caller. The solver gives each loop counter the value
`entry + pass * step` and finds the smallest failing case, `n = 1`, which is
the 4 bytes at offset 4 of a 4 byte block in the message.

## Two passes of a parallel loop on the same bytes

[`race.mettle`](race.mettle) runs a running sum under `@parallel`: pass `i`
writes `level[i + 1]` and pass `i + 1` reads it. Mettle makes two copies of the
pass with counters `k1` and `k2`, asks for `k1 != k2` with overlapping bytes and
a write on one side. [`race.c`](race.c) is the same
loop under `#pragma omp parallel for`; the clang analyzer has no checker for
data races.

## What clang does catch

Variations dropped from this directory because clang 23.1.7 finds them too:
a loop with a constant bound that frees on pass 7 and reads on pass 8, and a
ring buffer written at `i % 17` in a 16 slot array, both found in the `deep`
run; a `malloc(n * 4)` whose size wraps, found by the `alpha` run; and a free
seven calls deep followed by a read, and a pointer to a stack array returned
inside a struct, both found by the default checkers.
