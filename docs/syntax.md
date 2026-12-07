# Syntax on one page

`mettle help syntax` prints this page. The program below compiles and runs as
written; `mettle docs <topic>` prints the full reference for any part of it.

```bash
mettle check app.mettle                  # errors and warnings, writes nothing
mettle check --error-format=short app.mettle
mettle --build app.mettle -o app         # app.exe on Windows
mettle run app.mettle arg1 arg2          # build in a temporary directory and run
mettle run --leaks app.mettle            # list every block left allocated at exit
mettle test app.mettle                   # run the @test functions
```

```mettle
import "std/io";
import "std/conv";
import "std/sort";
import "std/string";
import "std/collections";
import "std/hash";

const LIMIT: int32 = 3;

struct Point {
  x: int32;
  y: int32;
  method sum() -> int32 { return this.x + this.y; }
  method shift(d: int32) { this.x = this.x + d; }
}

enum Shape {
  Circle(float64),
  Square(int32),
  Empty
}

fn area(s: Shape) -> float64 {
  match (s) {
    case Circle(r): { return 3.14159 * r * r; }
    case Square(w): { return (float64)(w * w); }
    case Empty: { return 0.0; }
  }
}

fn halve(n: int64) -> Result<int64, string> {
  if (n % 2 != 0) { return Err("odd"); }
  return Ok(n / 2);
}

fn largest<T>(xs: T[]) -> T {
  var best: T = xs[0];
  for v in xs { if (best < v) { best = v; } }
  return best;
}

fn main() -> int32 {
  var count: int64 = 0;
  var ratio = 0.5;
  var bytes: uint8[4];
  var big: int64 = (int64)LIMIT * 1000;

  var p: Point = { x: 3, y: 4 };
  p.shift(10);
  var pp: Point* = &p;
  pp->y = 1;

  var name: string = "ada";
  var line: string = "{name} has {p.sum()} points, ratio {ratio:.2}, id {big:08}, mask {255:x}";
  println(line);
  if (name == "ada" && name < "bob") { println("ordered"); }
  var empty: string = "";
  println("{empty.length - 1}");

  var nums: int32[5] = [5, 2, 9, 1, 7];
  sort(nums);
  println("{nums[0]} {largest(nums)} {nums.length}");
  for i in 0..nums.length { count = count + (int64)nums[i]; }
  var k: int32 = 0;
  while (k < LIMIT) { k = k + 1; }

  var heap: int32* = new int32[8].data;
  defer free(heap);

  var names: List<String> = list_init<String>();
  list_push(&names, "carol");
  list_push(&names, "{name}!");
  names.sort();
  var first: String* = list_get_ptr(&names, 0);
  first.push(" smith");
  println("{*first} of {names.length}");

  var ages: HashMap<String, int32> = hash_map_init<String, int32>(&hash_string_ptr, &string_equal_ptr);
  hash_map_put(&ages, "ada", 36);
  var it = hash_map_iter(&ages);
  while (it.next()) { println("{*it.key} is {*it.value}"); }

  match (halve(count)) {
    case Ok(h): { println("half {h}"); }
    case Err(why): { println("no: {why}"); }
  }
  var parsed: float64 = str_to_f64_or("2.5e3", 0.0);
  var n: int64 = str_to_i64_or("42", 0);
  println("{parsed} {n} {area(Circle(1.0)):.3} {area(Empty)} {bytes[0]}");
  return 0;
}
```

```text
ada has 14 points, ratio 0.50, id 00003000, mask ff
ordered
-1
1 9 5
ada! smith of 2
ada is 36
half 12
2500.0 42 3.142 0.0 0
```

## Rules that differ from C, Rust and Swift

- Every statement ends with `;`, and `if`, `while` and `match` take parentheses.
- `var` declares, and a type after a colon is optional only where the
  initializer names it. `const` is a compile-time constant.
- Integer literals are `int32`. A narrowing conversion needs a cast such as
  `(int32)x`; widening needs none.
- Every length is an `int64`: `s.length`, `xs.length`, `list.length`.
- `string` is a view of bytes. `String` from `std/string` owns its bytes and
  frees them when it is dropped; store `String` in structs and collections.
- `p.field` on a value, `p->field` through a pointer. `method` inside a struct
  receives `this`; one that writes `this` changes the caller's value.
- `new T` gives a zeroed `T*`; `new T[n]` gives a slice whose `.data` is the
  pointer. Free with `free`; `defer` runs at the end of the scope.
- A struct with a `drop` method, a `List`, a `HashMap` and a `String` are
  dropped at the end of their scope unless they moved.
- `{expr:spec}` formats: `.2` decimals, `08` zero pad, `<10` `>10` `^10`
  alignment, `x` `X` `b` `o` bases.
- Generic calls infer their types: `sort(nums)`, `list_push(&names, "x")`.
