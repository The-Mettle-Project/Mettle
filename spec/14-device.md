# 14. Device code

```ebnf
kernel-declaration = "kernel" [ kernel-attributes ] declared-name "(" [ parameters ] ")"
                     { function-clause } function-body ;
kernel-attributes = "(" "block" "=" block-shape { "," kernel-option } ")" ;
block-shape = "(" number "," number "," number ")" | expression ;
kernel-option = "per" "=" ( "warp" | "thread" )
              | "needs" "=" name
              | "roles" "=" "(" role { "," role } ")" ;
role = name [ "[" number "]" ] ":" number ;
device-variable = ( "workgroup" | "private" ) "var" name ":" type end ;
barrier-statement = "barrier" "(" [ barrier-item { "," barrier-item } ] ")" end ;
barrier-item = "role" ":" name | "workgroup" | name ;
dispatch-statement = "dispatch" name "[" launch "]" "(" [ arguments ] ")" [ "on" expression ] end ;
launch = named-control { "," named-control } | expression "," expression ;
named-control = ( "grid_indirect" | "grid" | "block" | "shared" | "stream" | "work" ) ":" control-value ;
control-value = "(" expression "," expression "," expression ")" | expression ;
space-qualifiers = [ "global" | "shared" | "constant" | "local" ] [ "stream" ] [ "align" "(" number ")" ] ;
layout-suffix = "layout" name [ "(" number ")" ] ;
```

The chapter covers what every device target shares. Tensor operations,
transaction barriers, warp roles, pipelines, numerics contracts, inline PTX
and target profiles are specified in [gpu.md](../docs/gpu.md) and are outside
this edition.

## 14.1 Kernels and launches

`dev.kernel.entry` A `kernel` is an entry point for a device. It has no
result. Host code runs it with `dispatch` and cannot call it.

```mettle reject E0003
kernel fill(out: int32*, n: int32) {
  var i: int32 = block.x * block_dim.x + thread.x;
  if (i < n) { out[i] = i; }
}

fn main() -> int32 {
  var xs: int32[4];
  fill(&xs[0], 4);
  return 0;
}
```

`dev.launch.grid` `dispatch k[grid, block](args)` runs `grid` workgroups of
`block` work items each. `k[grid: (x, y, z), block: (x, y, z)]` gives both in
three dimensions, and the dimensions left out of the compact form are 1. Each
work item executes the kernel body once.

```mettle test
kernel fill(out: int32*, n: int32) {
  var i: int32 = block.x * block_dim.x + thread.x;
  if (i < n) { out[i] = i * 10; }
}

@test fn launches() -> int32 {
  var xs: int32[6];
  dispatch fill[3, 2](&xs[0], 6);
  for i in 0..6 { if (xs[i] != i * 10) { return 1; } }
  return 0;
}
```

> `mettle test` runs a launch in its interpreter, at most 65536 work items.
> That interpreter is what the examples of this chapter run on.

`dev.launch.check` A `dispatch` that names a kernel passes one argument per
parameter, each converting implicitly to the parameter's type, and any
constant grid or block dimension is positive.

```mettle reject E0003
extern kernel fill(out: int32*, n: int32);

fn main() -> int32 {
  var p: int32* = 0;
  dispatch fill[1, 1](p);
  return 0;
}
```

`dev.index.builtin` In device code `thread`, `block`, `block_dim` and
`grid_dim` have members `x`, `y` and `z` of type `int32`: the work item's
index in its workgroup, the workgroup's index in the grid, and the two
extents.

```mettle test
kernel record(out: int32*) {
  out[block.x * block_dim.x + thread.x] = block.x * 100 + thread.x * 10 + block_dim.x + grid_dim.x;
}

@test fn indices() -> int32 {
  var xs: int32[4];
  dispatch record[2, 2](&xs[0]);
  if (xs[0] != 4 || xs[1] != 14 || xs[2] != 104 || xs[3] != 114) { return 1; }
  return 0;
}
```

`dev.call.limit` A function reachable from a kernel does not recurse, call
through a function value, call an `extern`, or launch a kernel.

```mettle reject none flags=--emit-ptx
fn down(n: int32) -> int32 {
  if (n == 0) { return 0; }
  return down(n - 1);
}

kernel bad(out: int32*) {
  out[0] = down(3);
}
```

## 14.2 Memory

`dev.space.variable` `workgroup var` declares storage shared by the work
items of one workgroup, and `private var` storage of one work item. Both are
allowed only in a kernel, hold an array of a numeric scalar type with a
constant extent, and take no initializer. `workgroup var` may also have a
pointer type, which then denotes the workgroup memory that the launch sized
with `shared:`.

```mettle test
kernel staged(x: int32*, out: int32*) {
  workgroup var tile: int32[2];
  tile[thread.x] = x[block.x * 2 + thread.x];
  barrier(workgroup, acq_rel);
  out[block.x * 2 + thread.x] = tile[1 - thread.x];
}

@test fn swaps() -> int32 {
  var xs: int32[4] = [1, 2, 3, 4];
  var out: int32[4];
  dispatch staged[2, 2](&xs[0], &out[0]);
  if (out[0] != 2 || out[1] != 1 || out[2] != 4 || out[3] != 3) { return 1; }
  return 0;
}
```

```mettle reject E0003
fn main() -> int32 {
  workgroup var tile: int32[4];
  return 0;
}
```

`dev.space.pointer` A qualifier between the element type and the suffix
names the memory a pointer, slice or view refers to: `global`, `shared`
(workgroup), `constant` (read only) or `local` (private). A qualified pointer
converts implicitly to an unqualified one. The reverse needs a cast, and a
pointer into one space never converts to another.

```mettle reject E0004 flags=--emit-ptx
fn load(p: float32 global*) -> float32 { return p[0]; }

kernel bad(out: float32 global*) {
  workgroup var tile: float32[4];
  var t: float32 shared* = &tile[0];
  out[0] = load(t);
}
```

`dev.space.align` `align(N)` in a pointer type states that the address is a
multiple of `N`, a power of two up to 4096. A conversion to such a type is
ill-formed unless the implementation proves the alignment.

```mettle reject E0003 flags=--emit-ptx
kernel bad(x: float32 global*, out: float32 global*, i: int32) {
  var p: float32 global align(16)* = (float32 global align(16)*)(x + i);
  out[0] = p[0];
}
```

`dev.order.race` Two work items that access one location, at least one of
them writing, without a barrier between the accesses and other than by atomic
operations, have a data race (`beh.undefined.race`).

## 14.3 Barriers

`dev.barrier.meet` `barrier(regions, order)` blocks a work item until every
live work item of its workgroup reaches the same statement. It then orders
earlier accesses to the named regions (`workgroup`, `global`) before later
ones, as `acquire`, `release`, `acq_rel` or `seq_cst`. The defaults are
`workgroup` and `seq_cst`.

`dev.barrier.uniform` A barrier under a condition that differs between work
items of one workgroup is ill-formed.

```mettle reject none flags=--emit-ptx
kernel bad(out: int32*) {
  if (thread.x == 0) { barrier(workgroup, acq_rel); }
  out[thread.x] = 1;
}
```

## 14.4 Layouts

`dev.layout.type` `layout name` after an extent list is part of a view's
type and gives the order of its elements. A view of one layout does not
convert to a type that names another.
