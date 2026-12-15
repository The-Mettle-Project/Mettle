# 6. Expressions

```ebnf
expression = or-expression ;
or-expression = and-expression { "||" and-expression } ;
and-expression = bit-or-expression { "&&" bit-or-expression } ;
bit-or-expression = bit-xor-expression { "|" bit-xor-expression } ;
bit-xor-expression = bit-and-expression { "^" bit-and-expression } ;
bit-and-expression = equality-expression { "&" equality-expression } ;
equality-expression = relational-expression { ( "==" | "!=" ) relational-expression } ;
relational-expression = shift-expression { ( "<=" | ">=" | "<" | ">" ) shift-expression } ;
shift-expression = additive-expression { ( "<<" | ">>" ) additive-expression } ;
additive-expression = multiplicative-expression { ( "+" | "-" ) multiplicative-expression } ;
multiplicative-expression = unary-expression { ( "*" | "/" | "%" ) unary-expression } ;
unary-expression = "&" name type-arguments ! "("
                 | "try" unary-expression
                 | ( "-" | "+" | "!" | "~" | "&" | "*" ) unary-expression
                 | cast-expression
                 | postfix-expression ;
cast-expression = "(" type ")" unary-expression ;
new-expression = "new" type-name [ type-arguments ] { "*" } [ "[" expression { "," expression } "]" ] ;
postfix-expression = primary-expression { postfix } ;
postfix = "(" [ arguments ] ")"
        | type-arguments "(" [ arguments ] ")"
        | "[" expression { "," expression } "]"
        | "." member-word
        | "->" member-word ;
member-word = type-word | "asm" | "barrier" | "break" | "case" | "const"
            | "continue" | "default" | "defer" | "dispatch" | "else" | "enum"
            | "errdefer" | "export" | "extern" | "fn" | "for" | "if" | "impl"
            | "import" | "import_str" | "match" | "method" | "new" | "private"
            | "return" | "struct" | "switch" | "this" | "trait" | "var"
            | "where" | "while" | "workgroup" ;
arguments = argument { "," argument } ;
argument = name ":" ( "workgroup" | expression ) | expression ;
primary-expression = new-expression | number | char-literal | string-literal
                   | array-literal | struct-literal | lambda
                   | "sizeof" "(" type { "," expression } ")"
                   | "typeof" "(" type ")"
                   | "import_str" unary-expression
                   | value-block | if-expression | switch-expression
                   | match-expression | loop-expression
                   | "(" expression { "," expression } ")"
                   | "this"
                   | type-word ;
array-literal = "[" expression ";" expression "]"
              | "[" [ expression { "," expression } [ "," ] ] "]" ;
struct-literal = "{" [ field-value { "," field-value } [ "," ] ] "}" ;
field-value = name ":" expression ;
lambda = "fn" "(" [ parameters ] ")" [ ( "->" | ":" ) type ] { effect-clause } block ;
```

Chapter 7 defines `value-block`, `if-expression`, `switch-expression`,
`match-expression`, `loop-expression` and `block`. Chapter 5 defines
`parameters`.

## 6.1 Evaluation order and precedence

`expr.eval.order` Evaluation order is fixed. A binary operator evaluates its
left operand, then its right. A call evaluates its arguments left to right,
then transfers control. Assignment evaluates its right side before it writes
(`stmt.assign.order`).

> C leaves the order of argument evaluation unspecified.
> [control-flow.md](../docs/control-flow.md), "Order", states the Mettle rule
> for operands, including an operand that writes a variable the other reads.

```mettle run
import "std/io";

fn say(n: int32) -> int32 {
  print("{n} ");
  return n;
}

fn sum(a: int32, b: int32, c: int32) -> int32 { return a + b + c; }

fn main() -> int32 {
  var r: int32 = sum(say(1), say(2), say(3)) + say(4) * say(5);
  println("= {r}");
  return 0;
}
```

```text
1 2 3 4 5 = 26
```

`expr.eval.precedence` The grammar at the head of this chapter fixes
precedence, and all binary operators are left-associative. The levels are
C's, including the two that cause bugs there: `+` binds tighter than `<<`, so
`1 << 2 + 1` is 8, and `&` binds looser than `==`, so `7 & 3 == 3` is
`7 & (3 == 3)`, which is 1. The compiler warns (M0137) where `&`, `|` or `^`
takes an unparenthesized comparison as an operand, and where a comparison
takes an unparenthesized comparison as its left operand.

```mettle run warns=M0137
import "std/io";

fn main() -> int32 {
  println("{1 << 2 + 1} {2 + 3 * 4} {10 - 4 - 3} {7 & 3 == 3} {1 | 2 ^ 3 & 4}");
  return 0;
}
```

```text
8 14 3 1 3
```

## 6.2 Usual arithmetic conversions

These rules give the common type of the two operands of an arithmetic,
bitwise or comparison operator. `mettle` reports the chosen type when it
refuses to infer a binding from such an expression, for example "'int32 *
int64' gives 'int64' by promotion".

`expr.operand.float` Where one operand of an arithmetic or comparison
operator is a float and the other is an integer or a float of another type,
both convert to `float64` if either is a `float64`, and to `float32`
otherwise.

```mettle run
import "std/io";

fn size_of<T>(x: T) -> int64 { return sizeof(T); }

fn main() -> int32 {
  var f: float32 = 1.5;
  var d: float64 = 2.25;
  var n: int64 = 2;
  var mixed: float64 = f + d;
  var scaled: float32 = f * n;
  println("{mixed} {scaled} {size_of(f + d)} {size_of(n * f)}");
  return 0;
}
```

```text
3.75 3.0 8 4
```

`expr.operand.char` A `char` operand of an arithmetic operator converts to
`int32` first.

```mettle run
import "std/io";

fn main() -> int32 {
  var c: char = 'c';
  var offset: int32 = c - 'a';
  var next: char = (char)(c + 1);
  println("{offset} {next}");
  return 0;
}
```

```text
2 d
```

`expr.operand.integer` Two integer operands of different types convert to
the wider type. At equal width they convert to the type of the left operand.
A `bool` operand converts to the other operand's type.

> Signedness plays no part when widths differ: `int8 + uint16` is `uint16`.
> At equal width the result depends on operand order, so `s + u` is `int32`
> and `u + s` is `uint32` for `s: int32`, `u: uint32`. The bits are the same
> either way; what changes is how a later `/`, `%`, `>>`, comparison or
> widening reads them. `tests/test_mixed_signed_unsigned.mettle` pins the
> behaviour. C would pick `unsigned` in both orders.

The compiler warns (M0139) where `+`, `-`, `*`, `/` or `%` meets a signed and
an unsigned operand of one width, neither a literal, and the signed operand is
not known to be non-negative.

```mettle run warns=M0139
import "std/io";

fn main() -> int32 {
  var small: int8 = -1;
  var wide: uint16 = 1;
  var s: int32 = -1;
  var u: uint32 = 1;
  var left: int32 = s + u;
  var right: uint32 = u + s;
  var widened: uint16 = small + wide;
  println("{left} {right} {widened}");
  return 0;
}
```

```text
0 0 0
```

`expr.operand.literal` An integer literal operand takes the type of the
other operand when its value fits that type.

```mettle run
import "std/io";

fn main() -> int32 {
  var wide: int64 = 4000000000;
  var small: uint8 = 250;
  var sum: int64 = wide + 1;
  var wrapped: uint8 = small + 10;
  println("{sum} {wrapped}");
  return 0;
}
```

```text
4000000001 4
```

## 6.3 Arithmetic

`expr.arith.wrap` Integer `+`, `-`, `*` and unary `-` are modular: the
result is the exact value reduced modulo 2^N, N being the width of the result
type. This holds for signed types too.

> [ideology.md](../docs/ideology.md) section 7: "Signed arithmetic wraps, so
> there is no overflow to bet on." `mettle --check-overflow` turns a signed
> wrap into a fault for testing, and `--assume-no-signed-overflow` leaves the
> standard (`conf.options`).

```mettle run
import "std/io";

fn main() -> int32 {
  var top: int32 = 2147483647;
  var byte: uint8 = 255;
  var low: int8 = -128;
  top = top + 1;
  byte = byte + 1;
  low = -low;
  println("{top} {byte} {low}");
  return 0;
}
```

```text
-2147483648 0 -128
```

`expr.arith.divide` Integer `/` gives the quotient rounded toward zero, and
`%` gives the remainder, which has the sign of the left operand. For every
`a` and every `b` other than 0, `(a / b) * b + a % b` equals `a`.

```mettle run
import "std/io";

fn main() -> int32 {
  println("{7 / 2} {-7 / 2} {7 / -2} {7 % 3} {-7 % 3} {7 % -3}");
  return 0;
}
```

```text
3 -3 -3 1 -1 1
```

`expr.arith.divide-min` Dividing the least value of a signed type by -1
gives that least value, and the remainder is 0.

```mettle run
import "std/io";

fn minus_one() -> int32 { return -1; }

fn main() -> int32 {
  var least: int32 = -2147483647 - 1;
  println("{least / minus_one()} {least % minus_one()}");
  return 0;
}
```

```text
-2147483648 0
```

`expr.arith.divide-zero` Integer `/` or `%` with a zero divisor faults. A
divisor that is the constant 0 makes the program ill-formed.

> x86-64 raises the fault in hardware. AArch64 `sdiv` returns 0 instead, so
> the `mettle` AArch64 backend tests a non-constant divisor and executes
> `brk` on zero ([known-limitations.md](../docs/known-limitations.md), "The
> AArch64 backend").

```mettle fault
fn zero() -> int32 { return 0; }

fn main() -> int32 {
  return 10 / zero();
}
```

```text
divide by zero
```

```mettle reject M0116
fn main() -> int32 {
  var n: int32 = 10;
  return n / 0;
}
```

`expr.arith.float` Float `+`, `-`, `*` and `/` give the IEEE 754 result
rounded to nearest, ties to even, in the type of the operation. Division by
zero gives an infinity or a NaN and is not a fault. `%` does not apply to
floats.

```mettle run
import "std/io";

fn zero() -> float64 { return 0.0; }

fn main() -> int32 {
  println("{7.0 / 2.0} {0.1 + 0.2 == 0.3} {1.0 / zero()} {-1.0 / zero()}");
  return 0;
}
```

```text
3.5 false inf -inf
```

```mettle reject E0004
fn main() -> int32 {
  var r: float64 = 7.5 % 2.0;
  return (int32)r;
}
```

## 6.4 Bitwise operators and shifts

`expr.bit.ops` `&`, `|` and `^` combine the bits of two integers, and `~`
inverts the bits of one.

```mettle run
import "std/io";

fn main() -> int32 {
  var byte: uint8 = 5;
  println("{5 & 3} {5 | 3} {5 ^ 3} {~5} {(uint8)~byte}");
  return 0;
}
```

```text
1 7 6 -6 250
```

`expr.bit.shift` `a << n` moves the bits of `a` toward the high end by `n`
places and fills with zeros. `a >> n` moves them toward the low end, filling
with copies of the sign bit where the type of `a` is signed and with zeros
where it is unsigned. The result has the type of `a`.

```mettle run
import "std/io";

fn main() -> int32 {
  var all: uint32 = 4294967295;
  println("{1 << 4} {-17 >> 2} {all >> 31} {(uint8)((uint8)1 << 7)}");
  return 0;
}
```

```text
16 -5 1 128
```

`expr.bit.shift-count` The shift count is reduced modulo the bit width of the
left operand's type. A count equal to the width therefore shifts by 0, where
a reader may expect a result of 0.

> This is what x86 `shl` does for 32- and 64-bit operands, and `mettle`
> extends it to 8- and 16-bit types: `(uint8)1 << 9` is 2. A constant count
> at or past the width draws warning `M0115`.

```mettle run
import "std/io";

fn count(n: int32) -> int32 { return n; }

fn main() -> int32 {
  var one: int32 = 1;
  var wide: int64 = 1;
  println("{one << count(33)} {wide << count(64)} {wide << count(40)}");
  return 0;
}
```

```text
2 1 1099511627776
```

```mettle warn M0115
fn main() -> int32 {
  var one: int32 = 1;
  return one << 32;
}
```

## 6.5 Comparison and logical operators

`expr.compare.result` `==`, `!=`, `<`, `<=`, `>` and `>=` give a `bool`.

```mettle run
import "std/io";

fn main() -> int32 {
  var less: bool = 2 < 3;
  println("{less} {2 == 3} {2.5 >= 2.5} {'a' != 'b'}");
  return 0;
}
```

```text
true false true true
```

`expr.compare.mixed-sign` A comparison of a signed integer with an unsigned
integer is made in the wider of the two types. Where the unsigned type is as
wide as the signed type or wider, the comparison is unsigned.

```mettle run
import "std/io";

fn main() -> int32 {
  var minus: int32 = -1;
  var byte: uint8 = 200;
  println("{minus < byte}");
  return 0;
}
```

```text
true
```

```mettle warn M0125
fn pick() -> int32 { return -1; }

fn main() -> int32 {
  var minus: int32 = pick();
  var big: uint64 = 1;
  if (minus < big) { return 1; }
  return 0;
}
```

`expr.compare.float` A comparison with a NaN operand is false, except `!=`,
which is true.

```mettle run
import "std/io";

fn zero() -> float64 { return 0.0; }

fn main() -> int32 {
  var nan: float64 = zero() / zero();
  println("{nan == nan} {nan != nan} {nan < 1.0} {nan >= 1.0}");
  return 0;
}
```

```text
false true false false
```

`expr.compare.pointer` Two pointers compare with `==` and `!=` by address.
The ordering operators do not apply to pointers.

```mettle reject E0003
fn main() -> int32 {
  var xs: int32[2] = [1, 2];
  var p: int32* = &xs[0];
  var q: int32* = &xs[1];
  if (p < q) { return 1; }
  return 0;
}
```

`expr.compare.string` Two strings are equal under `==` when they have the
same length and the same bytes. `<`, `<=`, `>` and `>=` order strings by their
bytes as unsigned values, and a string that is a prefix of a longer one comes
first.

```mettle run
import "std/io";

fn main() -> int32 {
  var a: string = "ab";
  var b: string = a + "c";
  println("{a == "ab"} {b == "abc"} {a != b}");
  return 0;
}
```

```text
true true true
```

```mettle run
import "std/io";

fn main() -> int32 {
  var a: string = "ab";
  println("{a < "b"} {a < "abc"} {"b" > "abc"} {a <= "ab"} {"" < a}");
  return 0;
}
```

```text
true true true true true
```

`expr.compare.aggregate` The comparison operators do not apply to structs or
arrays, except through methods (`expr.op.method`).

```mettle reject E0003
struct Point { x: int32; y: int32; }

fn main() -> int32 {
  var a: Point = { x: 1, y: 2 };
  var b: Point = { x: 1, y: 2 };
  if (a == b) { return 1; }
  return 0;
}
```

`expr.logic.short` `&&` and `||` short-circuit and yield `bool`.

```mettle run
import "std/io";

fn loud(v: bool) -> bool {
  print("called ");
  return v;
}

fn main() -> int32 {
  var a: bool = false && loud(true);
  var b: bool = true || loud(false);
  var c: bool = true && loud(true);
  println("{a} {b} {c}");
  return 0;
}
```

```text
called false true true
```

`expr.logic.not` `!a` gives `true` where `a` is false or 0, and `false`
otherwise.

```mettle run
import "std/io";

fn main() -> int32 {
  var n: int32 = 5;
  println("{!true} {!(n > 9)} {!n}");
  return 0;
}
```

```text
false true false
```

## 6.6 Casts

`(T)e` is the only cast syntax. The parser separates a cast from a
parenthesized expression by attempting a type and backtracking
(`parser_parse_cast_expression`); `tests/test_cast_versus_grouping.mettle`
holds the cases that were ambiguous.

`expr.cast.integer` A cast from an integer to an integer type keeps the low
bits of the value that fit the new type. A cast to a wider type extends with
the sign bit where the source type is signed and with zeros where it is
unsigned.

```mettle run
import "std/io";

fn main() -> int32 {
  var big: int32 = 300;
  var minus: int8 = -1;
  var byte: uint8 = 255;
  println("{(uint8)big} {(int8)200} {(int64)minus} {(int64)byte} {(uint32)minus}");
  return 0;
}
```

```text
44 -56 -1 255 4294967295
```

`expr.cast.float-to-int` A float-to-integer cast truncates toward zero. If
the truncated value is not representable in the destination type, or the
operand is a NaN, the result is an unspecified value of the destination type.

> `mettle` 0.18.0 on x86-64 yields 0 for `(int32)1.0e30`, both folded and at
> run time. C makes the same cast undefined. `std/math` has `floor_i32`,
> `ceil_i32`, `round_i32` and `trunc_i32` for a stated rounding mode
> ([expressions.md](../docs/expressions.md), "Casts").

```mettle run
import "std/io";

fn main() -> int32 {
  println("{(int32)2.7} {(int32)(-2.7)} {(int64)1.0e10}");
  return 0;
}
```

```text
2 -2 10000000000
```

`expr.cast.int-to-float` A cast from an integer to a float type gives the
nearest value of that type.

```mettle run
import "std/io";

fn main() -> int32 {
  var n: int32 = 7;
  println("{(float64)n / 2.0} {(float32)16777217}");
  return 0;
}
```

```text
3.5 16777216.0
```

`expr.cast.pointer` A cast from one pointer type to another keeps the
address. A cast between a pointer and an integer of the same width keeps the
bits.

```mettle run
import "std/io";

fn main() -> int32 {
  var word: uint32 = 0x01020304;
  var bytes: uint8* = (uint8*)&word;
  var address: int64 = (int64)bytes;
  var back: uint32* = (uint32*)address;
  println("{bytes[0] + bytes[3]} {*back == word}");
  return 0;
}
```

```text
5 true
```

`expr.cast.enum` A cast from a plain enum to an integer type gives the value
the variant names, and a cast from an integer to a plain enum gives the enum
value with that integer.

```mettle run
import "std/io";

enum Color { Red = 1, Green = 2, Blue = 3 }

fn main() -> int32 {
  var c: Color = (Color)3;
  println("{(int32)Color.Green} {(int32)c}");
  return 0;
}
```

```text
2 3
```

## 6.7 Place expressions

A place expression denotes storage (an lvalue in C terms). The forms are a
variable name, `a.f`, `p->f`, `a[i]` and `*p`. Only a place expression can be
assigned to or have its address taken (`parser_is_assignment_target`).

`expr.place.address` `&x` is the address of the place `x`. Its type is `T*`
where `x` has type `T`. `&` does not apply to an expression that is not a
place.

```mettle run
import "std/io";

struct Point { x: int32; y: int32; }

fn main() -> int32 {
  var p: Point = { x: 3, y: 4 };
  var xs: int32[2] = [5, 6];
  var py: int32* = &p.y;
  var second: int32* = &xs[1];
  *py = 40;
  *second = 60;
  println("{p.y} {xs[1]}");
  return 0;
}
```

```text
40 60
```

```mettle reject E0003
fn main() -> int32 {
  var p: int32* = &(1 + 2);
  return *p;
}
```

`expr.place.deref` `*p` is the place the pointer `p` points at. Its type is
`T` where `p` has type `T*`. `*` does not apply to a value that is not a
pointer, and `rawptr` has no target type.

```mettle reject E0003
fn main() -> int32 {
  var n: int32 = 1;
  return *n;
}
```

`expr.place.member` `a.f` is field `f` of the struct place `a`. `p->f` is
field `f` of the struct that `p` points at.

```mettle run
import "std/io";

struct Point { x: int32; y: int32; }

fn main() -> int32 {
  var p: Point = { x: 3, y: 4 };
  var q: Point* = &p;
  q->x = 30;
  println("{p.x} {q->y}");
  return 0;
}
```

```text
30 4
```

`expr.place.index` `a[i]` is element `i` of an array, a slice or a view, and
the element `i` places after the target of a pointer. The first element has
index 0.

```mettle run
import "std/io";

fn main() -> int32 {
  var xs: int32[3] = [10, 20, 30];
  var p: int32* = &xs[1];
  p[1] = 31;
  println("{xs[0]} {p[0]} {xs[2]}");
  return 0;
}
```

```text
10 20 31
```

`expr.place.index-width` An index is evaluated as an `int64`. Integer `+`,
`-`, `*` and `<<` written directly inside the brackets are computed at
`int64` and do not wrap at the width of their operands.

```mettle run
import "std/io";

fn main() -> int32 {
  var xs: int32[300];
  xs[260] = 7;
  var pos: uint8 = 250;
  var step: uint8 = 10;
  println("{xs[pos + step]}");
  return 0;
}
```

```text
7
```

`expr.place.slice-bound` Indexing a slice or a view outside `0 .. length - 1`
faults. An implementation may offer a mode without the check, in which the
access is undefined behaviour (`beh.undefined.bounds`). `mettle --release` is
such a mode, and `--safe` keeps the check under `--release`
([memory-safety.md](../docs/memory-safety.md)).

> Arrays and pointers get no run-time check outside `--safe`. An array index
> that is a constant is checked statically (`type.array.constant-index`), and
> `mettle` also rejects indexes its range analysis proves out of bounds
> (`M0105`), which is why the example below takes its index from `argc`.

```mettle fault
import "std/io";

fn pick(xs: int32[], i: int64) -> int32 { return xs[i]; }

fn main(argc: int32, argv: cstring*) -> int32 {
  var xs: int32[3] = [1, 2, 3];
  println("{pick(xs, (int64)argc + 4)}");
  return 0;
}
```

## 6.8 Pointer arithmetic

`expr.pointer.add` `p + n` and `p - n`, where `p` is a `T*` and `n` is an
integer, give the `T*` that is `n` elements after or before `p`. The address
changes by `n` times the size of `T`.

```mettle run
import "std/io";

fn main() -> int32 {
  var xs: int32[4] = [10, 20, 30, 40];
  var p: int32* = &xs[0];
  var q: int32* = p + 2;
  println("{*q} {*(q - 1)} {(int64)q - (int64)p}");
  return 0;
}
```

```text
30 20 8
```

`expr.pointer.difference` `q - p`, where both are `T*`, gives the number of
elements from `p` to `q` as an `int64`.

```mettle run
import "std/io";

fn main() -> int32 {
  var xs: int32[4] = [10, 20, 30, 40];
  var p: int32* = &xs[0];
  var q: int32* = &xs[3];
  println("{q - p}");
  return 0;
}
```

```text
3
```

## 6.9 Calls

`expr.call.arguments` A call must pass one argument for each parameter, and
each argument converts implicitly to the type of its parameter. The value of
the call is the value the function returns.

```mettle reject E0003
fn add(a: int32, b: int32) -> int32 { return a + b; }

fn main() -> int32 {
  return add(1);
}
```

```mettle reject E0004
fn add(a: int32, b: int32) -> int32 { return a + b; }

fn main() -> int32 {
  return add(1, "two");
}
```

`expr.call.by-value` A call copies each argument into its parameter. An
assignment to a parameter does not change the argument.

```mettle run
import "std/io";

struct Point { x: int32; y: int32; }

fn move_right(p: Point) -> int32 {
  p.x = p.x + 10;
  return p.x;
}

fn main() -> int32 {
  var p: Point = { x: 1, y: 2 };
  println("{move_right(p)} {p.x}");
  return 0;
}
```

```text
11 1
```

`expr.call.function-value` A function name with no argument list is a value
of the function's `fn` type and does not call the function. A value of a
function type is called with an argument list.

```mettle run
import "std/io";

fn triple(x: int32) -> int32 { return x * 3; }

fn main() -> int32 {
  var f: fn(int32) -> int32 = triple;
  println("{f(5)}");
  return 0;
}
```

```text
15
```

`expr.call.method` `a.m(args)` calls the function named `T_m`, where `T` is
the type of `a`, with `a` as the first argument. `p->m(args)` calls the
function named `T_m__ptr` with the pointer `p` as the first argument. Where
`a` is a place and only `T_m__ptr` exists, `a.m(args)` calls it with `&a`.
Where `a` is a pointer to `T`, `a.m(args)` calls `T_m` with `*a`, or
`T_m__ptr` with `a` when only that one exists.

```mettle run
import "std/io";

struct Counter { n: int32; }

fn Counter_get(c: Counter) -> int32 { return c.n; }
fn Counter_bump__ptr(c: Counter*, by: int32) { c->n = c->n + by; }

fn main() -> int32 {
  var c: Counter = { n: 1 };
  var p: Counter* = &c;
  p->bump(2);
  c.bump(4);
  p.bump(1);
  println("{c.get()} {p.get()}");
  return 0;
}
```

```text
8 8
```

`expr.call.receiver` A method's receiver may be a struct, an enum or a
declared type. The name after `.` or `->` may be a reserved word. A method may
take type parameters of its own: the receiver binds the parameters it fixes,
type arguments written at the call bind the rest in order, and the remaining
arguments are inferred (`gen.infer.argument`).

```mettle run
import "std/io";

enum Mode { Off, On }
struct Device { written: int64; }
struct Box<T> { value: T; }

fn Mode_flipped(m: Mode) -> Mode { return if (m == Mode.On) Mode.Off else Mode.On; }
fn Device_dispatch(d: Device, n: int32) -> int32 { return n * 2; }
fn Device_write__ptr<T>(d: Device*, data: T[]) -> int64 {
  d->written = data.length * sizeof(T);
  return d->written;
}
fn Box_size<T, U>(b: Box<T>) -> int64 { return sizeof(T) + sizeof(U); }

fn main() -> int32 {
  var d: Device;
  var words: uint32[4] = [1, 2, 3, 4];
  var b: Box<int32> = { value: 1 };
  var m: Mode = Mode.Off;
  println("{(int32)m.flipped()} {d.dispatch(3)} {d.write(words)} {b.size<int64>()}");
  return 0;
}
```

```text
1 6 16 12
```

`expr.op.method` A binary operator whose operand is a struct, an enum or a
declared type `T` calls the method that the operator names, where one is
declared: `a + b` is `T_add(a, b)`, and likewise `-` `sub`, `*` `mul`, `/`
`div`, `%` `rem`, `&` `bit_and`, `|` `bit_or`, `^` `bit_xor`, `<<` `shl` and
`>>` `shr`. `a == b` is `T_eq(a, b)` and `a != b` is `!T_eq(a, b)`. `a < b`
is `T_cmp(a, b) < 0`, and `<=`, `>` and `>=` compare `T_cmp(a, b)` with zero
the same way. `-a` is `T_neg(a)` and `~a` is `T_bit_not(a)`. `m[i]` is
`*T_index__ptr(&m, i)` where that method exists and `m` is a place, and
`T_index(m, i)` otherwise. The left operand's type is tried before the right
operand's. Inside the method of an enum or a declared type, the operator on
two operands of that type keeps its built-in meaning.

```mettle run
import "std/io";

struct Vec2 { x: float32; y: float32; }

fn Vec2_add(a: Vec2, b: Vec2) -> Vec2 { return { x: a.x + b.x, y: a.y + b.y }; }
fn Vec2_mul(a: Vec2, k: float32) -> Vec2 { return { x: a.x * k, y: a.y * k }; }
fn Vec2_mul(k: float32, a: Vec2) -> Vec2 { return a * k; }
fn Vec2_eq(a: Vec2, b: Vec2) -> bool { return a.x == b.x && a.y == b.y; }
fn Vec2_cmp(a: Vec2, b: Vec2) -> int32 {
  if (a.x < b.x) { return -1; }
  return if (a.x > b.x) 1 else 0;
}

struct Grid { cells: int32[4]; }
fn Grid_index__ptr(g: Grid*, i: int32) -> int32* { return &g->cells[i]; }

enum Usage { Vertex = 1, Index = 2, Uniform = 4 }
fn Usage_bit_or(a: Usage, b: Usage) -> Usage { return (Usage)((int64)a | (int64)b); }

fn main() -> int32 {
  var a: Vec2 = { x: 1.0, y: 2.0 };
  var b: Vec2 = { x: 3.0, y: 4.0 };
  var c: Vec2 = a + 2.0 * b;
  var g: Grid;
  g[1] = 5;
  g[1] += 1;
  var u: Usage = Usage.Vertex | Usage.Uniform;
  println("{c.x} {c.y} {a == b} {a != b} {a < b} {g[1]} {(int64)u}");
  return 0;
}
```

```text
7.0 10.0 false true true 6 5
```

`expr.try` `try e`, where `e` is a `Result<T, E>`, gives the `T` of an `Ok`,
and on an `Err` returns it from the enclosing function, which returns a
`Result` whose error type takes an `E`. Where `e` is an `Option<T>`, `try e`
gives the `T` of a `Some`, and on a `None` returns `None` from a function that
returns an `Option`. The return runs `defer` and `errdefer` statements as a
written `return` does. Any other operand, or an enclosing function that
returns neither, is ill-formed.

```mettle run
import "std/io";
import "std/core";

fn half(n: int32) -> Result<int32, string> {
  if (n % 2 != 0) { return Err("odd"); }
  return Ok(n / 2);
}

fn quarter(n: int32) -> Result<int32, string> {
  errdefer println("gave up on {n}");
  var h = try half(n);
  return Ok(try half(h));
}

fn main() -> int32 {
  match (quarter(8)) { case Ok(v): { println("{v}"); } case Err(e): { println(e); } }
  match (quarter(6)) { case Ok(v): { println("{v}"); } case Err(e): { println(e); } }
  return 0;
}
```

```text
2
gave up on 6
odd
```

```mettle reject E0003
import "std/core";

fn half(n: int32) -> Result<int32, string> { return Ok(n / 2); }

fn main() -> int32 {
  return try half(4);
}
```

## 6.10 Aggregate literals

`expr.literal.array` `[a, b, c]` gives an array whose elements are the
values listed, in order. The number of values must equal the length of the
array type it initialises.

```mettle run
import "std/io";

fn main() -> int32 {
  var xs: int32[3] = [10, 20, 30];
  println("{xs[0] + xs[1] + xs[2]}");
  return 0;
}
```

```text
60
```

`expr.literal.repeat` `[e; n]`, with `n` an integer constant expression, is
an array literal of `n` elements. `e` is evaluated once per element, in
order.

```mettle run
import "std/io";

const N: int64 = 3;

var calls: int32 = 0;

fn next() -> int32 {
  calls = calls + 1;
  return calls;
}

fn main() -> int32 {
  var xs: int32[3] = [next(); 3];
  var ys: uint8[N] = [7; N];
  println("{xs[0]} {xs[1]} {xs[2]} {ys[2]}");
  return 0;
}
```

```text
1 2 3 7
```

> The form is in `tests/codegen/runtime_aggregate_literal.mettle` and no
> other document mentions it. Rust evaluates the operand once; Mettle expands
> the literal to `n` copies of `e`.

`expr.literal.struct` `{ f: a, g: b }` gives a struct with each named field
set to its value. A field the literal does not name has its zero value. The
literal takes its struct type from the place it initialises.

```mettle run
import "std/io";

struct Point { x: int32; y: int32; z: int32; }

fn main() -> int32 {
  var p: Point = { z: 3, x: 1 };
  println("{p.x} {p.y} {p.z}");
  return 0;
}
```

```text
1 0 3
```

```mettle reject E0003
struct Point { x: int32; y: int32; }

fn main() -> int32 {
  var p: Point = { x: 1, w: 2 };
  return p.x;
}
```

`expr.literal.empty` `{}` gives the zero value (`type.zero.value`) of the
place it initialises, whatever its type: a struct, an array, a number, a
`bool`, a pointer or a plain enum. Generic code writes the zero of a type
parameter this way.

```mettle run
import "std/io";

fn zero<T>() -> T {
  var z: T = {};
  return z;
}

fn main() -> int32 {
  var n: int32 = zero<int32>();
  var f: float64 = zero<float64>();
  var b: bool = zero<bool>();
  println("{n} {f} {b}");
  return 0;
}
```

```text
0 0.0 false
```

## 6.11 Allocation

`expr.new.one` `new T` allocates storage for one `T`, sets it to the zero
value, and gives a `T*`. The result is the null pointer where the allocation
fails.

```mettle run
import "std/io";
import "std/mem";

struct Node { value: int32; next: Node*; }

fn main() -> int32 {
  var n: Node* = new Node;
  if (n == 0) { return 1; }
  println("{n->value} {n->next == 0}");
  free(n);
  return 0;
}
```

```text
0 true
```

`expr.new.many` `new T[n]` allocates `n` elements of `T`, sets each to the
zero value, and gives a `T[]` of length `n`. `new T[m, n]` allocates `m`
times `n` elements and gives a `T[,]` with extents `m` and `n`.

```mettle run
import "std/io";
import "std/mem";

fn main() -> int32 {
  var count: int64 = 4;
  var xs: int32[] = new int32[count];
  var grid: float32[,] = new float32[2, 3];
  xs[3] = 9;
  println("{xs.length} {xs[0]} {xs[3]} {grid.dims[0]} {grid.dims[1]}");
  free(xs.data);
  free(grid.data);
  return 0;
}
```

```text
4 0 9 2 3
```

## 6.12 Lambdas

`expr.lambda.value` A lambda is a function written as an expression. Where
its value has an `fn` type, its body may name its own parameters, its own
locals and the declarations of the module, and no local of the function
around it.

```mettle run
import "std/io";

fn main() -> int32 {
  var double: fn(int32) -> int32 = fn(x: int32) -> int32 { return x * 2; };
  println("{double(21)}");
  return 0;
}
```

```text
42
```

```mettle reject E0003
fn main() -> int32 {
  var k: int32 = 10;
  var add: fn(int32) -> int32 = fn(x: int32) -> int32 { return x + k; };
  return add(1);
}
```

`expr.lambda.capture` Where the value of a lambda has an `Fn` type, each
local of the enclosing function that the body names is copied into the
closure when the lambda is evaluated, and a local of owning type moves there
(`own.closure.capture`). A later assignment to the local does not change the
copy, and an assignment inside the body changes only the copy. The compiler
warns (M0136) where the function writes a captured local after the lambda and
the body reads it, or where the body writes a captured local that the function
reads after the lambda.

```mettle run warns=M0136
import "std/io";

fn main() -> int32 {
  var k: int32 = 10;
  var add: Fn(int32) -> int32 = fn(x: int32) -> int32 { return x + k; };
  k = 500;
  println("{add(5)}");
  return 0;
}
```

```text
15
```

## 6.13 String operators

`expr.string.concat` `a + b`, where both are strings, gives a new string
holding the bytes of `a` followed by the bytes of `b`.

```mettle run
import "std/io";

fn main() -> int32 {
  var a: string = "ab";
  var b: string = a + "cd" + a;
  println("{b} {b.length}");
  return 0;
}
```

```text
abcdab 6
```

`expr.interpolation.value` A string literal with interpolations gives a new
string: the bytes of the literal with each interpolation replaced by the text
of its value. An integer gives its decimal digits, with a leading `-` where
it is negative. A `bool` gives `true` or `false`. A `char` gives its one
byte. A `string` or a `cstring` gives its bytes. A float gives a decimal
form that an implementation chooses.

```mettle run
import "std/io";

fn main() -> int32 {
  var i: int32 = -7;
  var u: uint8 = 200;
  var c: char = 'z';
  var s: string = "txt";
  var raw: cstring = "raw";
  println("{i} {u} {c} {s} {raw} {i == -7} {i * 2 + 1}");
  return 0;
}
```

```text
-7 200 z txt raw true -13
```

## 6.14 Compile-time queries

`expr.query.typeof` `typeof(T)` gives a value of the compile-time type `Type`
that describes `T`. Chapter 12 defines its members.

```mettle run
import "std/io";

struct Point { x: int32; y: int32; }

fn main() -> int32 {
  comptime for f in typeof(Point).fields {
    println("{f.name}");
  }
  return 0;
}
```

```text
x
y
```
