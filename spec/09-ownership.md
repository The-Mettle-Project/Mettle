# 9. Ownership

## 9.1 Owning types

`own.type.drop` A type owns a resource when it is a struct with a `drop`
method, a struct with a field of owning type, an array of owning elements, or
a tagged enum with an owning payload. Pointers, slices, views and function
types own nothing.

```mettle run
import "std/io";

struct File {
  fd: int32;
  method drop() { println("close {this.fd}"); }
}

struct Pair { left: File; right: File; }

fn main() -> int32 {
  println("{typeof(File).owns} {typeof(Pair).owns} {typeof(File*).owns}");
  return 0;
}
```

```text
1 1 0
```

`own.drop.method` A destructor is `method drop()` in the struct, or
`fn T_drop__ptr(self: T*)`. It returns nothing. Unlike other in-body methods
(`decl.struct.method`), `method drop()` receives its value through a pointer.
A by-value `T_drop` is ill-formed.

```mettle reject O0011
struct File { fd: int32; }

fn File_drop(f: File) { f.fd = 0; }

fn main() -> int32 {
  var f: File = { fd: 1 };
  return f.fd - 1;
}
```

## 9.2 Drops

`own.drop.scope` A local of owning type is dropped when control leaves its
scope by any path, unless it has moved. Locals of one scope drop in reverse
order of declaration, interleaved with that scope's `defer` statements as if
each drop were a `defer` after the declaration. The scope of a local declared
in a `for` header is the loop, so it is dropped once, when the loop ends.

```mettle run
import "std/io";

struct Tag {
  n: int32;
  method drop() { println("drop {this.n}"); }
}

fn work(early: bool) {
  var a: Tag = { n: 1 };
  defer println("deferred");
  var b: Tag = { n: 2 };
  if (early) { return; }
  println("body {a.n} {b.n}");
}

fn main() -> int32 {
  work(false);
  work(true);
  return 0;
}
```

```text
body 1 2
drop 2
deferred
drop 1
drop 2
deferred
drop 1
```

`own.drop.assign` Assigning to a live owning variable computes the new
value, drops the old one, then stores. An assignment to an owning place
reached through a pointer or an index drops the value there first, unless the
statement before it is `drop` or `forget` of the same place.

```mettle run
import "std/io";

struct Tag {
  n: int32;
  method drop() { println("drop {this.n}"); }
}

fn make(n: int32) -> Tag {
  println("make {n}");
  var t: Tag = { n: n };
  return t;
}

fn main() -> int32 {
  var t: Tag = make(1);
  t = make(2);
  println("end");
  return 0;
}
```

```text
make 1
make 2
drop 1
end
drop 2
```

`own.drop.fields` Dropping a struct runs its own `drop`, then drops its
owning fields from last to first. An array drops its elements from last to
first, and an enum drops the payload of the variant it holds.

```mettle run
import "std/io";

struct Tag {
  n: int32;
  method drop() { println("drop {this.n}"); }
}

struct Pair { left: Tag; right: Tag; }

fn main() -> int32 {
  var p: Pair = { left: { n: 1 }, right: { n: 2 } };
  println("{p.left.n + p.right.n}");
  return 0;
}
```

```text
3
drop 2
drop 1
```

`own.drop.zero` A local declared without an initializer holds the zero value
and is dropped like any other. A destructor therefore has to accept the zero
value.

```mettle run
import "std/io";

struct Tag {
  n: int32;
  method drop() { println("drop {this.n}"); }
}

fn main() -> int32 {
  var t: Tag;
  println("live");
  return 0;
}
```

```text
live
drop 0
```

`own.drop.temporary` An owning value that no variable receives is dropped at
the end of the statement that produced it.

```mettle run
import "std/io";

struct Tag {
  n: int32;
  method drop() { println("drop {this.n}"); }
}

fn make(n: int32) -> Tag {
  var t: Tag = { n: n };
  return t;
}

fn main() -> int32 {
  make(1);
  println("{make(2).n}");
  println("end");
  return 0;
}
```

```text
drop 1
2
drop 2
end
```

## 9.3 Moves

`own.move.sites` Passing an owning value by value, returning it, storing it
in a variable, field, literal or payload, and giving it to `drop` or `forget`
move it. The source is not dropped, and using it before it is assigned again
is ill-formed.

```mettle run
import "std/io";

struct Tag {
  n: int32;
  method drop() { println("drop {this.n}"); }
}

fn keep(t: Tag) { println("keep {t.n}"); }

fn main() -> int32 {
  var t: Tag = { n: 1 };
  keep(t);
  println("after");
  t = { n: 2 };
  return 0;
}
```

```text
keep 1
drop 1
after
drop 2
```

```mettle reject O0001
struct Tag {
  n: int32;
  method drop() { this.n = 0; }
}

fn keep(t: Tag) -> int32 { return t.n; }

fn main() -> int32 {
  var t: Tag = { n: 1 };
  var a: int32 = keep(t);
  return a + t.n;
}
```

`own.move.gathered` An argument collected into a gathered `T[..]` parameter
is lent for the call: the parameter is a slice, and a slice owns nothing. A
local passed there stays with the caller, and a value no variable holds is
dropped when the statement ends.

```mettle run
import "std/io";

struct Tag {
  n: int32;
  method drop() { println("drop {this.n}"); }
}

fn make(n: int32) -> Tag {
  var t: Tag = { n: n };
  return t;
}

fn sum(tags: Tag[..]) -> int32 {
  var total: int32 = 0;
  for (var i: int64 = 0; i < tags.length; i = i + 1) { total = total + tags[i].n; }
  return total;
}

fn main() -> int32 {
  var a: Tag = make(1);
  println("sum {sum(a, make(2))}");
  println("a still holds {a.n}");
  return 0;
}
```

```text
sum 3
drop 2
a still holds 1
drop 1
```

`own.move.conditional` A value moved on some paths is dropped at scope exit
on exactly the paths where it did not move.

```mettle run
import "std/io";

struct Tag {
  n: int32;
  method drop() { println("drop {this.n}"); }
}

fn keep(t: Tag) { println("keep {t.n}"); }

fn work(move: bool) {
  var t: Tag = { n: 5 };
  if (move) { keep(t); }
  println("end");
}

fn main() -> int32 {
  work(true);
  work(false);
  return 0;
}
```

```text
keep 5
drop 5
end
end
drop 5
```

> `mettle` keeps a live bit in the frame for such a value and names it in
> `mettle expand`.

`own.move.partial` A field may move out of a struct that has no `drop`
method. Moving one out of a struct with a `drop` method is ill-formed.

```mettle reject O0003
struct Tag {
  n: int32;
  method drop() { this.n = 0; }
}

struct Holder {
  tag: Tag;
  method drop() { this.tag.n = 0; }
}

fn keep(t: Tag) -> int32 { return t.n; }

fn main() -> int32 {
  var h: Holder = { tag: { n: 1 } };
  return keep(h.tag) - 1;
}
```

`own.move.indirect` Moving out of memory reached through a pointer or an
index, and moving out of a global, are ill-formed.

```mettle reject O0009
struct Tag {
  n: int32;
  method drop() { this.n = 0; }
}

fn keep(t: Tag) -> int32 { return t.n; }

fn take(p: Tag*) -> int32 { return keep(*p); }

fn main() -> int32 {
  var t: Tag = { n: 1 };
  return take(&t) - 1;
}
```

## 9.4 drop and forget

`own.drop.builtin` `drop(x)` runs the destructor of `x` and marks `x` moved.
`forget(x)` marks `x` moved and runs nothing. Neither name can be declared
as a function, and a destructor is not called by name.

```mettle run
import "std/io";

struct Tag {
  n: int32;
  method drop() { println("drop {this.n}"); }
}

fn main() -> int32 {
  var a: Tag = { n: 1 };
  var b: Tag = { n: 2 };
  drop(a);
  forget(b);
  println("end");
  return 0;
}
```

```text
drop 1
end
```

```mettle reject O0012
fn forget(n: int32) { }

fn main() -> int32 {
  return 0;
}
```

`own.drop.defer` `defer drop(x)` drops the value `x` holds when the scope
ends, and nothing if `x` has moved by then. It is the one deferred call whose
argument is not evaluated at the `defer` statement (`stmt.defer.arguments`).

```mettle run
import "std/io";

struct Tag {
  n: int32;
  method drop() { println("drop {this.n}"); }
}

@explicit fn work() {
  var t: Tag = { n: 1 };
  defer drop(t);
  t.n = 7;
  println("live");
}

fn main() -> int32 {
  work();
  return 0;
}
```

```text
live
drop 7
```

## 9.5 Strings

`own.string.local` A local `string` owns its bytes when the function built
them, by interpolation, `+`, or a call that returns a fresh string, and the
value has no second holder: it is not returned, stored in an aggregate or
through a pointer, captured, copied to a variable that outlives its last use,
or passed to a function that keeps it. An owned string is freed at scope exit
and before an assignment replaces it. A string that is not owned is not freed
by the implementation.

```mettle run
import "std/io";

fn main() -> int32 {
  var line: string = "a{1}";
  for i in 0..3 { line = line + "!"; }
  println(line);
  return 0;
}
```

```text
a1!!!
```

> The second half of the rule leaks. A string built and then stored in a
> struct lives until the program frees `s.chars` or exits.

`own.string.foreign` `drop` of a string local the function did not build is
ill-formed.

```mettle reject O0015
fn main() -> int32 {
  var s: string = "literal";
  drop(s);
  return 0;
}
```

## 9.6 Closures

`own.closure.environment` A closure value of an `Fn` type owns its
environment when the function built it, by a lambda that captures, by a
function value adapted to a closure type, or by a call that returns a fresh
closure, and the value has no second holder, under the conditions of
`own.string.local`. An owned environment is dropped at scope exit, before an
assignment replaces it, and at the end of the statement for a closure no
variable receives. Dropping an environment drops what the closure captured.

```mettle run
import "std/io";

struct Lamp {
  id: int32;
  method drop() { println("lamp {this.id} off"); }
}

fn main() -> int32 {
  {
    var lamp: Lamp = { id: 1 };
    var show: Fn() -> void = fn() -> void { println("lamp {lamp.id} on"); };
    show();
  }
  println("done");
  return 0;
}
```

```text
lamp 1 on
lamp 1 off
done
```

`own.closure.capture` A lambda that captures a local of owning type moves the
local into the closure, so a later use of the local is a use after a move.

```mettle reject O0001
struct Lamp {
  id: int32;
  method drop() { }
}

fn main() -> int32 {
  var lamp: Lamp = { id: 1 };
  var show: Fn() -> int32 = fn() -> int32 { return lamp.id; };
  return show() + lamp.id;
}
```

`own.closure.escape` A closure that holds a value of owning type, stored
where no owned environment receives it, is ill-formed: in a field, a global,
an aggregate, or an argument the callee keeps.

```mettle reject O0013
struct Lamp {
  id: int32;
  method drop() { }
}

struct Panel { press: Fn() -> int32; }

fn main() -> int32 {
  var lamp: Lamp = { id: 1 };
  var panel: Panel;
  panel.press = fn() -> int32 { return lamp.id; };
  return panel.press();
}
```

## 9.7 Explicit functions

`own.explicit.insert` In a function marked `@explicit` the implementation
inserts no drops. A value that would have been dropped and is not is
ill-formed, with the same exceptions for moves. The program has the same
observable behaviour with and without the decorator.

```mettle reject O0020
struct Tag {
  n: int32;
  method drop() { this.n = 0; }
}

@explicit fn work() -> int32 {
  var t: Tag = { n: 1 };
  return t.n;
}

fn main() -> int32 {
  return work() - 1;
}
```
