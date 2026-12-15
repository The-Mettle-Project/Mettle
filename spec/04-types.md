# 4. Types

```ebnf
type = "volatile" type
     | "(" type ")" { "*" } { array-suffix }
     | function-type
     | type-name [ type-arguments ] [ space-qualifiers ] { "*" } { array-suffix } ;
type-name = type-word { "." type-word } ;
type-word = name | "float32" | "float64" | "int8" | "int16" | "int32" | "int64"
          | "string" | "uint8" | "uint16" | "uint32" | "uint64" ;
type-arguments = "<" type-argument { "," type-argument } ">" ;
type-argument = type | [ "-" ] number ;
array-suffix = "[" ".." "]"
             | "[" "]"
             | "[" "," { "," } "]" [ layout-suffix ]
             | "[" extent { "," extent } "]" [ layout-suffix ] ;
extent = number | name ;
function-type = ( "fn" | "Fn" ) "(" [ type { "," type } ] [ "," ".." ] ")"
                "->" type { type-effect-clause } ;
name = word ;
```

Chapter 14 defines `space-qualifiers` and `layout-suffix`. Chapter 11 defines
`type-effect-clause`.

`type.suffix.order` Suffixes apply from left to right. `int32*[4]` is an
array of four pointers, and `int32[3][4]` is three arrays of four. Parentheses
group a type so that a suffix applies to all of it.

```mettle run
import "std/io";

fn main() -> int32 {
  println("{sizeof(int32*[4])} {sizeof(int32[3][4])} {sizeof((int32[4])*)}");
  return 0;
}
```

```text
32 48 8
```

## 4.1 Size and alignment

The size of a type is the number of bytes one value of it holds. The
alignment of a type is a power of two, and the address of every value of the
type is a multiple of it.

`type.size.sizeof` `sizeof(T)` is the size of the type `T` in bytes. It is
a constant of type `int64`. Its operand is a type.

```mettle run
import "std/io";

struct Point { x: int32; y: int32; }

fn main() -> int32 {
  var bytes: int64 = sizeof(Point);
  println("{bytes}");
  return 0;
}
```

```text
8
```

```mettle reject E0003
fn main() -> int32 {
  var n: int32 = 1;
  return (int32)sizeof(n);
}
```

`type.size.scalar` The sizes of the scalar types are fixed. `int8`, `uint8`,
`bool` and `char` are 1 byte. `int16` and `uint16` are 2. `int32`, `uint32` and
`float32` are 4. `int64`, `uint64` and `float64` are 8. The alignment of each
equals its size.

```mettle run
import "std/io";

fn main() -> int32 {
  println("{sizeof(int8)} {sizeof(uint8)} {sizeof(bool)} {sizeof(char)}");
  println("{sizeof(int16)} {sizeof(uint16)}");
  println("{sizeof(int32)} {sizeof(uint32)} {sizeof(float32)}");
  println("{sizeof(int64)} {sizeof(uint64)} {sizeof(float64)}");
  return 0;
}
```

```text
1 1 1 1
2 2
4 4 4
8 8 8
```

`type.size.address` Pointers, `rawptr`, `cstring`, `fn` types and `Fn` types
share one implementation-defined size and alignment. It is 8 on the `x86_64`
and `aarch64` targets of `mettle`.

```mettle run
import "std/io";

fn main() -> int32 {
  println("{sizeof(int32*)} {sizeof(rawptr)} {sizeof(cstring)}");
  println("{sizeof(fn(int32) -> int32)} {sizeof(Fn(int32) -> int32)}");
  return 0;
}
```

```text
8 8 8
8 8
```

## 4.2 Integer types

`type.int.kinds` There are eight integer types. `int8`, `int16`, `int32`
and `int64` are signed and hold the values from minus 2 to the power N-1 up
to 2 to the power N-1 minus 1, where N is the number in the name. `uint8`,
`uint16`, `uint32` and `uint64` are unsigned and hold the values from 0 up to
2 to the power N minus 1.

```mettle run
import "std/io";

fn main() -> int32 {
  var low: int8 = -128;
  var high: int8 = 127;
  var most: uint8 = 255;
  var wide: uint64 = 18446744073709551615;
  println("{low} {high} {most} {wide}");
  return 0;
}
```

```text
-128 127 255 18446744073709551615
```

`type.int.representation` Signed integers use two's complement with no
padding bits. Byte order is implementation-defined; the `x86_64` and
`aarch64` targets of `mettle` are little-endian.

```mettle run
import "std/io";

fn main() -> int32 {
  var minus: int8 = -1;
  println("{(uint8)minus}");
  return 0;
}
```

```text
255
```

`type.int.literal` An integer literal has type `int32` when its value fits
`int32`. A larger literal has type `int64` when it fits, and `uint64`
otherwise. Where the literal is converted at once to another integer type, it
takes that type, and its value must fit.

```mettle run
import "std/io";

fn size_of<T>(x: T) -> int64 { return sizeof(T); }

fn main() -> int32 {
  var small = 7;
  var large = 3000000000;
  var huge = 10000000000000000000;
  var wide: int64 = 42;
  println("{size_of(small)} {size_of(large)} {size_of(wide)} {huge}");
  return 0;
}
```

```text
4 8 8 10000000000000000000
```

```mettle reject M0118
fn main() -> int32 {
  var small: int8 = 300;
  return (int32)small;
}
```

`type.int.literal.wide` Where a declaration or an assignment stores into
`int64` or `uint64` a binary expression built only from integer literals and
the operators `+ - * / % << >> & | ^`, every literal in it takes the
destination's type, so the expression computes at 64 bits. For `uint64`
the rule applies only where no literal is negated. An expression with any
typed operand keeps `type.int.literal`.

```mettle run
import "std/io";

const SHIFT: int64 = 1 << 40;
const WIDE: int64 = 2147483647 * 2;

fn main() -> int32 {
  var local: int64 = 0;
  local = 3000000000 + 3000000000;
  println("{SHIFT} {WIDE} {local}");
  return 0;
}
```

```text
1099511627776 4294967294 6000000000
```

## 4.3 Floating-point types

`type.float.kinds` `float32` is the IEEE 754 binary32 format and `float64`
is the binary64 format.

```mettle run
import "std/io";

fn main() -> int32 {
  var third: float32 = 1.0;
  third = third / 3.0;
  var exact: float64 = 0.1;
  println("{third} {exact + 0.2}");
  return 0;
}
```

```text
0.333333 0.3
```

`type.float.literal` A float literal has type `float64`. Where the literal
is converted at once to `float32`, or is an operand of a binary operator whose
other operand is `float32`, it takes type `float32`, so `f * 0.1` computes in
`float32` for `f: float32` whatever the destination is.

```mettle run
import "std/io";

fn size_of<T>(x: T) -> int64 { return sizeof(T); }

fn main() -> int32 {
  var whole = 2.5;
  var single: float32 = 2.5;
  var f: float32 = 7.0;
  var product: float64 = f * 0.1;
  println("{size_of(whole)} {size_of(single)} {size_of(f * 0.1)} {size_of(0.1 * f)}");
  println("{product:.17}");
  return 0;
}
```

```text
8 4 4 4
0.69999998807907104
```

## 4.4 bool

`type.bool.values` `bool` holds one of two values, written `true` and
`false`. `true` is stored as the byte 1 and `false` as the byte 0.

```mettle run
import "std/io";

fn main() -> int32 {
  var yes: bool = true;
  var no: bool = false;
  println("{yes} {no} {(int32)yes} {(int32)no}");
  return 0;
}
```

```text
true false 1 0
```

## 4.5 char

`type.char.byte` `char` holds one byte, with a value from 0 to 255. A
character literal has type `char`.

```mettle run
import "std/io";

fn size_of<T>(x: T) -> int64 { return sizeof(T); }

fn main() -> int32 {
  var letter = 'a';
  var top: char = '\xff';
  println("{size_of(letter)} {(int32)letter} {(int32)top}");
  return 0;
}
```

```text
1 97 255
```

## 4.6 string

`type.string.view` A `string` is a pointer to bytes and a count of them. Its
size is twice the size of a pointer. `s.length` is the count as an `int64`,
and `s.chars` is the pointer as a `uint8*`. A `string` does not own the bytes
it points at.

> The `.length` of an array, a slice, a view and a string is an `int64`, so
> lengths mix with no cast.

```mettle run
import "std/io";

fn main() -> int32 {
  var word: string = "hello";
  println("{sizeof(string)} {word.length} {(int32)word.chars[1]}");
  return 0;
}
```

```text
16 5 101
```

`type.string.literal` A string literal has type `string`. The byte after
the last byte of a string literal is zero, and `length` does not count it.

```mettle run
import "std/io";

fn main() -> int32 {
  var word: string = "abc";
  println("{word.length} {(int32)word.chars[3]}");
  return 0;
}
```

```text
3 0
```

`type.string.index` `s[i]` reads the byte at index `i` as a `char`. A
string cannot be assigned through an index.

```mettle run
import "std/io";

fn main() -> int32 {
  var word: string = "hello";
  println("{word[0]}{word[4]}");
  return 0;
}
```

```text
ho
```

```mettle reject E0003
fn main() -> int32 {
  var word: string = "abc";
  word[0] = 'x';
  return (int32)word.length;
}
```

## 4.7 Pointers

`type.pointer.kinds` `T*` is a pointer to a `T`. `rawptr` is a pointer to
memory of no stated type. `cstring` is a pointer to bytes that end at a zero
byte.

```mettle run
import "std/io";

fn main() -> int32 {
  var n: int32 = 7;
  var p: int32* = &n;
  var raw: rawptr = p;
  var back: int32* = raw;
  var text: cstring = "seven";
  println("{*p} {back[0]} {(int32)text[0]}");
  return 0;
}
```

```text
7 7 115
```

`type.pointer.null` The null pointer is address 0. There is no `null`
keyword: the literal `0` converts implicitly to any pointer type and compares
with any pointer. No other integer converts to a pointer without a cast.

```mettle run
import "std/io";

fn main() -> int32 {
  var p: int32* = 0;
  if (p == 0) { println("null"); }
  return 0;
}
```

```text
null
```

```mettle reject E0004
fn main() -> int32 {
  var p: int32* = 16;
  return *p;
}
```

`type.pointer.volatile` `volatile T` is the type `T` with the property that
every read and every write of a value of that type is an observable action of
the program. An implementation performs each such access exactly as many
times, and in the same order, as the program states.

```mettle run
import "std/io";

fn main() -> int32 {
  var cell: int32 = 4;
  var port: volatile int32* = (volatile int32*)&cell;
  port[0] = 5;
  port[0] = 6;
  println("{port[0]}");
  return 0;
}
```

```text
6
```

## 4.8 Arrays

`type.array.fixed` `T[N]` is N values of type `T` stored one after another
with no gap. N is an integer constant of 1 or more. The size of `T[N]` is N
times the size of `T`, and its alignment is the alignment of `T`.

```mettle run
import "std/io";

const ROWS: int64 = 4;

fn main() -> int32 {
  var xs: int32[3] = [10, 20, 30];
  var table: int16[ROWS];
  println("{sizeof(int32[3])} {sizeof(int16[ROWS])} {table.length} {xs[2]}");
  return 0;
}
```

```text
12 8 4 30
```

```mettle reject E0003
fn main() -> int32 {
  var none: int32[0];
  return none[0];
}
```

`type.array.length` `a.length` on an array of type `T[N]` is the constant N,
of type `int64`.

```mettle run
import "std/io";

fn main() -> int32 {
  var xs: int32[3] = [1, 2, 3];
  var count: int64 = xs.length;
  println("{count}");
  return 0;
}
```

```text
3
```

```mettle
fn size_of<T>(x: T) -> int64 { return sizeof(T); }

fn main() -> int32 {
  var xs: int32[3] = [1, 2, 3];
  var len = xs.length;
  return (int32)size_of(len) - 8;
}
```

`type.array.nested` `T[N][M]` is N arrays of `T[M]`. `a[i][j]` reads element
`j` of row `i`, and the rows are stored in order.

```mettle run
import "std/io";

fn main() -> int32 {
  var grid: int32[2][3];
  grid[1][2] = 7;
  var flat: int32* = &grid[0][0];
  println("{sizeof(int32[2][3])} {flat[5]} {grid[1].length}");
  return 0;
}
```

```text
24 7 3
```

`type.array.constant-index` An index into an array that is a constant
outside 0 to N-1 is an error.

```mettle reject E0003
fn main() -> int32 {
  var xs: int32[3] = [1, 2, 3];
  return xs[3];
}
```

## 4.9 Slices

`type.slice.shape` `T[]` is a slice: a pointer to `T` and a count of
elements. `s.data` is the pointer as a `T*` and `s.length` is the count as an
`int64`. The size of a slice is twice the size of a pointer. A slice does not
own the elements it points at.

```mettle run
import "std/io";

fn main() -> int32 {
  var xs: int32[3] = [10, 20, 30];
  var s: int32[] = xs;
  s[1] = 21;
  println("{sizeof(int32[])} {s.length} {s.data[2]} {xs[1]}");
  return 0;
}
```

```text
16 3 30 21
```

`type.slice.literal` A slice is built from a pointer and a count by a
literal that names both fields.

```mettle run
import "std/io";

fn main() -> int32 {
  var xs: int32[4] = [1, 2, 3, 4];
  var tail: int32[] = { data: &xs[2], length: 2 };
  println("{tail[0]} {tail[1]}");
  return 0;
}
```

```text
3 4
```

## 4.10 Views

`type.view.shape` `T[,]` is a view of rank 2 and `T[,,]` is a view of rank
3. A view holds a pointer to `T`, one extent for each dimension, and one
leading dimension for each dimension but the last. `v.data` is the pointer,
`v.dims[k]` is the extent of dimension `k`, `v.lead[k]` is the number of
elements from one index of dimension `k` to the next, and `v.length` is
`v.dims[0]`. A view does not own the elements it points at.

```mettle run
import "std/io";

fn main() -> int32 {
  var grid: int32[2][3];
  grid[1][2] = 7;
  var v: int32[,] = grid;
  println("{v.length} {v.dims[0]} {v.dims[1]} {v.lead[0]} {v.data[5]}");
  return 0;
}
```

```text
2 2 3 3 7
```

`type.view.index` Indexing a view of rank 2 with `i` gives the slice of
`v.dims[1]` elements that begins `i * v.lead[0]` elements after `v.data`.
Indexing a view of rank 3 gives a view of rank 2. No element is copied.

```mettle run
import "std/io";

fn main() -> int32 {
  var grid: int32[2][3];
  var v: int32[,] = grid;
  var row: int32[] = v[1];
  row[2] = 9;
  println("{row.length} {grid[1][2]} {v[1][2]}");
  return 0;
}
```

```text
3 9 9
```

`type.view.literal` A view is built by a literal that names `data`, `dims`
and `lead`.

```mettle run
import "std/io";

fn main() -> int32 {
  var backing: int32[4][8];
  backing[1][2] = 5;
  backing[2][4] = 6;
  var tile: int32[,] = { data: &backing[1][2], dims: [2, 3], lead: [8] };
  println("{tile[0][0]} {tile[1][2]}");
  return 0;
}
```

```text
5 6
```

## 4.11 Structs

`type.struct.layout` A struct stores its fields in the order they are
declared. Each field sits at the lowest offset that is not below the end of
the field before it and is a multiple of the field's alignment. The alignment
of a struct is the largest alignment of its fields, and its size is the end of
its last field rounded up to a multiple of that alignment.

```mettle run
import "std/io";

struct Mixed { a: int8; b: int64; c: int16; }
struct Pair { a: int8; b: int8; }

fn main() -> int32 {
  println("{sizeof(Mixed)} {sizeof(Pair)}");
  comptime for f in typeof(Mixed).fields {
    println("{f.name} {f.offset}");
  }
  return 0;
}
```

```text
24 2
a 0
b 8
c 16
```

`type.struct.nominal` Two struct types are the same type only when they are
the same declaration. Two structs with the same fields are different types.

```mettle reject E0004
struct Metres { value: float64; }
struct Feet { value: float64; }

fn main() -> int32 {
  var m: Metres = { value: 1.0 };
  var f: Feet = m;
  return (int32)f.value;
}
```

## 4.12 Enums

`type.enum.plain` An enum with no payload on any variant is a plain enum.
A variant with `= value` has that value; a variant without has the previous
variant's value plus 1, or 0 if it is first. A plain enum with no width is 8
bytes whatever its values.

```mettle run
import "std/io";

enum Color { Red = 1, Green = 2, Blue = 3 }
enum Step { First, Second, Third }

fn main() -> int32 {
  var c: Color = Color.Green;
  println("{sizeof(Color)} {(int32)c} {(int32)Step.First} {(int32)Step.Third}");
  return 0;
}
```

```text
8 2 0 2
```

`type.enum.width` A plain enum may name an integer type after its name, as
in `enum Format: uint32 { ... }`. The enum then has that type's size,
alignment and signedness, so it lays out in a struct and passes to a C
function as that integer would. Each variant's value must fit the width.

```mettle run
import "std/io";

enum Format: uint32 { Undefined = 0, Rgba8 = 37, Top = 0xFFFFFFFE }
enum Small: uint8 { A = 1, B = 200 }

struct Image { format: Format; width: uint32; }

fn main() -> int32 {
  var image: Image = { format: Format.Top, width: 640 };
  println("{sizeof(Format)} {sizeof(Small)} {sizeof(Image)} {(uint64)image.format}");
  return 0;
}
```

```text
4 1 8 4294967294
```

```mettle reject E0003
enum Small: uint8 { A = 1, B = 300 }

fn main() -> int32 { return 0; }
```

`type.enum.distinct` A plain enum is a type of its own. A value of one
converts to an integer only by a cast.

```mettle reject E0004
enum Color { Red = 1, Green = 2 }

fn main() -> int32 {
  var c: Color = Color.Red;
  var n: int32 = c;
  return n;
}
```

`type.enum.tagged` An enum with at least one variant that carries a payload
is a tagged enum. A value of a tagged enum holds a tag that says which variant
it is, and the payload of that variant. A variant carries one value or several,
and a variant with several holds them in order, laid out like a struct with
one field per value.

```mettle run
import "std/io";

enum Shape { Circle(float64), Square(int32), Empty }

fn describe(s: Shape) {
  match (s) {
    case Circle(r): { println("circle {r}"); }
    case Square(w): { println("square {w}"); }
    case Empty: { println("empty"); }
  }
}

fn main() -> int32 {
  describe(Circle(1.5));
  describe(Square(4));
  describe(Empty);
  println("{sizeof(Shape)}");
  return 0;
}
```

```text
circle 1.5
square 4
empty
16
```

## 4.13 Function types

`type.fn.pointer` `fn(A, B) -> R` is the type of the address of a function
that takes an `A` and a `B` and returns an `R`. `fn() -> void` is the type of
one that returns nothing. A value of this type holds a code address only.

```mettle run
import "std/io";

fn double(x: int32) -> int32 { return x * 2; }
fn hello() { println("hello"); }

fn main() -> int32 {
  var f: fn(int32) -> int32 = double;
  var g: fn() -> void = hello;
  g();
  println("{f(21)}");
  return 0;
}
```

```text
hello
42
```

`type.fn.closure` `Fn(A, B) -> R` is the type of a closure. A value of this
type holds a code address and the values the closure captured.

```mettle run
import "std/io";

fn main() -> int32 {
  var k: int32 = 10;
  var add: Fn(int32) -> int32 = fn(x: int32) -> int32 { return x + k; };
  println("{add(5)}");
  return 0;
}
```

```text
15
```

`type.fn.suffix` In a function type a suffix after the return type belongs
to the return type. Parentheses make the suffix apply to the function type.

```mettle run
import "std/io";

fn one(x: int32) -> int32 { return x + 1; }
fn two(x: int32) -> int32 { return x + 2; }

fn main() -> int32 {
  var table: (fn(int32) -> int32)[2];
  table[0] = &one;
  table[1] = &two;
  println("{table[0](10)} {table[1](10)}");
  return 0;
}
```

```text
11 12
```

## 4.14 Zero value

`type.zero.value` The zero value of a type is the value whose every byte is
0. It is 0 for an integer, positive 0.0 for a float, `false`
for a `bool`, the null pointer for a pointer, an empty string for a `string`,
an empty slice for a slice, and for an array or a struct the value whose every
element or field is its zero value.

```mettle run
import "std/io";

struct Point { x: int32; y: float64; next: Point*; }

fn main() -> int32 {
  var p: Point;
  var xs: int32[3];
  var s: string;
  if (p.next == 0) { println("{p.x} {p.y} {xs[2]} {s.length}"); }
  return 0;
}
```

```text
0 0.0 0 0
```

## 4.15 Implicit conversions

Implicit conversions apply at four sites: the initializer of a declaration,
the right side of an assignment, an argument, and a `return` operand. The
operands of a binary operator follow the usual arithmetic conversions of
section 6.2 instead. A change of type outside the rules of this section
needs a cast (section 6.6).

`mettle` decides assignability in `type_checker_is_assignable_from`
(`src/semantic/type_checker_types.c`). Integer narrowing is reported as
`M0119` and a literal that does not fit as `M0118`; other mismatches are
`E0004`.

`type.convert.integer` An integer converts to another integer type when
every value of its type is a value of the other type.

```mettle run
import "std/io";

fn main() -> int32 {
  var small: uint8 = 200;
  var mid: int32 = small;
  var wide: int64 = mid;
  var u: uint32 = 4000000000;
  var held: int64 = u;
  println("{mid} {wide} {held}");
  return 0;
}
```

```text
200 200 4000000000
```

```mettle reject M0119
fn main() -> int32 {
  var wide: int64 = 70000;
  var small: int8 = wide;
  return (int32)small;
}
```

```mettle reject M0119
fn main() -> int32 {
  var u: uint32 = 5;
  var s: int32 = u;
  return s;
}
```

```mettle reject M0119
fn main() -> int32 {
  var s: int32 = -1;
  var u: uint64 = s;
  return (int32)u;
}
```

`type.convert.float` A `float32` converts to `float64`, and a `float64`
converts to `float32` with the value rounded to the nearest `float32`. An
integer converts to either float type, rounded to the nearest value of that
type. A float does not convert to an integer without a cast.

```mettle run
import "std/io";

fn main() -> int32 {
  var n: int32 = 3;
  var d: float64 = n;
  var f: float32 = d;
  var back: float64 = f;
  println("{d} {f} {back}");
  return 0;
}
```

```text
3.0 3.0 3.0
```

```mettle run
import "std/io";

fn main() -> int32 {
  var f: float32 = 1.5;
  var d: float64 = f;
  var narrow: float32 = d * 0.1;
  println("{d} {narrow}");
  return 0;
}
```

```text
1.5 0.15
```

```mettle reject E0004
fn main() -> int32 {
  var f: float64 = 2.5;
  var n: int32 = f;
  return n;
}
```

`type.convert.bool` An integer converts to `bool`, giving `false` for 0 and
`true` for every other value. A `bool` converts to an integer type, giving 1
for `true` and 0 for `false`.

```mettle run
import "std/io";

fn main() -> int32 {
  var five: int32 = 5;
  var set: bool = five;
  var one: int32 = set;
  var zero: int32 = !set;
  println("{set} {one} {zero}");
  return 0;
}
```

```text
true 1 0
```

> `bool` is the one destination that accepts a wider integer without a cast:
> `var set: bool = five;` compiles where `var b: int8 = five;` is `M0119`.
> The conversion tests against zero, so no bits are lost in the sense the
> narrowing rule guards.

`type.convert.char` A `char` converts to any integer type wider than one
byte. An integer converts to `char` only by a cast, except for an integer
literal from 0 to 255.

```mettle run
import "std/io";

fn main() -> int32 {
  var letter: char = 'h';
  var code: int32 = letter;
  var from: char = 65;
  println("{code} {from}");
  return 0;
}
```

```text
104 A
```

```mettle reject M0119
fn main() -> int32 {
  var code: int32 = 104;
  var letter: char = code;
  return (int32)letter;
}
```

`type.convert.pointer` A `T*` converts to `rawptr` and a `rawptr` converts
to any `T*`. A `T*` does not convert to a `U*`, and a pointer does not convert
to or from an integer, without a cast.

```mettle reject E0004
fn main() -> int32 {
  var n: int32 = 5;
  var p: int32* = &n;
  var q: int64* = p;
  return (int32)q[0];
}
```

```mettle reject E0004
fn main() -> int32 {
  var n: int32 = 5;
  var p: int32* = &n;
  var address: int64 = p;
  return (int32)address;
}
```

`type.convert.array` A `T[N]` converts to a `T*` that points at its first
element, and to a `T[]` that points at its first element with a count of N. A
`T[N][M]` converts to a `T[,]` with extents N and M and a leading dimension
of M.

```mettle run
import "std/io";

fn first(xs: int32*) -> int32 { return xs[0]; }

fn total(xs: int32[]) -> int64 {
  var sum: int64 = 0;
  for x in xs { sum = sum + (int64)x; }
  return sum;
}

fn main() -> int32 {
  var xs: int32[3] = [10, 20, 30];
  println("{first(xs)} {total(xs)}");
  return 0;
}
```

```text
10 60
```

`type.convert.function` The name of a function converts to the `fn` type of
its signature. The address of a named function, written `&f`, converts to the
`Fn` type of its signature.

```mettle run
import "std/io";

fn twice(x: int64) -> int64 { return x * 2; }

fn apply(f: Fn(int64) -> int64, v: int64) -> int64 { return f(v); }

fn main() -> int32 {
  var plain: fn(int64) -> int64 = twice;
  println("{plain(4)} {apply(&twice, 5)}");
  return 0;
}
```

```text
8 10
```
