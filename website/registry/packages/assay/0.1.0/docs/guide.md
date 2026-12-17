# Guide

## How a host and a script meet

```mermaid
flowchart LR
  G["@give fn"] -->|assay_give| M[Assay machine]
  S["@shape struct"] -->|assay_shape| M
  O["@open fn"] -->|assay_open| M
  T[script text] -->|assay_load| M
  M -->|binds| O
  O -->|no script: its own body| H[host code]
  O -->|script: assay_run| M
```

Mettle generators write all glue at compile time. `@give` writes a function that reads argument
words and calls the host function. `@shape` writes a table of field names, types and offsets.
`@open` keeps the function's body and adds a test of one global before it. When no script
replaces the function, the test fails and the body runs. When a script defines a function of the
same name and types, `assay_load` sets the global, and calls go to the script.

## The language

A script is Mettle source. It holds `fn`, `var` and `const` at its top, and inside functions the
statements `var`, `const`, `if`, `while`, `for i in a..b`, `for c in s`, `switch`, `return`,
`break`, `continue`, assignment with `=`, `+=` and the rest, `++`, `--` and calls. It has no
floats, arrays, struct values, allocation or imports. It reaches the world only through functions
the host gives and structs the host shapes.

`if` and `switch` also give values, as in Mettle:

```mettle
var fee: int64 = if (o.member) { 0 } else { 250 };
var size: string = switch (o.items) {
  case 0: "empty",
  case 1..9: "small",
  default: "bulk",
};
```

With a type to go to, each arm converts to it. With none, the arms must agree, and a number
written with no sign takes the type of the arm beside it.

A host gives a method the Mettle way, as a function named for its struct, and a script calls it
as Mettle code does:

```mettle
@give fn Order_total__ptr(o: Order*) -> int64 {
  return o.items * o.cents;
}
```

```mettle
if (o.total() > 10000) {
  log("large order {o.id}");
}
```

A string passed to a host function may hold expressions, as in Mettle:

```mettle
log("order {o.id:06} costs {total:>8} cents, flags {o.flags:x}");
```

The machine builds such a string in a buffer of its own, and the buffer space comes back when the
host function returns. The host function reads the string the way any Mettle function reads a
`string` argument, and copies it with `str_dup` to keep it. A script that puts such a string
anywhere else fails to load.

Every script in `tests/programs` also builds as Mettle with the runner's host functions, and
prints the same. The test `same_as_mettle` checks this.

The checker follows Mettle's integer rules.

- An unmarked number is `int32`, or `int64` when it does not fit.
- Two values of one type give that type, so `int8 + int8` wraps at 8 bits.
- Two widths give the wider type, so `uint8 + 1` is `int32`.
- `char` arithmetic is `int32`.
- A shift keeps the type of its left side and masks the count to that width, so an `int8`
  shifted by 9 shifts by 1.
- A result stores back into the type of its operands, so `u = u + 10` works on a `uint8`.
- A narrower value widens into a wider type on its own. An unsigned value widens into a wider
  signed type. A signed value never widens into an unsigned one.
- Mixing signed and unsigned of one width needs a cast unless one side is a number. Then
  arithmetic takes the left side's type, so `7 / u` on a `uint32` divides as `int32`, and a
  comparison takes the unsigned type, so `-1 < u` is false.
- Each side converts to the type of the operation before it runs.
- A `char` passes where `uint8` is expected, because Mettle reports `char` parameters and fields
  of host code as `uint8`.
- `{{` in a string writes `{`, and `--` and `++` are refused as Mettle refuses them.

`tests/fuzz.py` writes random integer programs and checks that Assay prints what Mettle prints for
each. 210 programs agreed after the rules above.

A division by a zero the checker can see, such as `n / 0`, is refused, as Mettle refuses it. A
zero divisor that turns up while the script runs fails that call, where Mettle stops the program.

Values live in 8-byte words on every target. A `string` or `uint8[]` takes two words, a pointer
and a length, and copies the way Mettle copies them.

## Loading and updates

`assay_load` compiles the whole script before it touches the machine. A script that does not
compile, or whose global initializers fail, leaves the old script bound and running. A script that
loads replaces every binding at once and starts its globals from their initializers.

A string a script stores in a host struct points into the script's own text, and stays valid until
`assay_free`, across later loads. A host that keeps such a string past `assay_free` copies it with
`str_dup`.

`examples/live` reloads its script from disk whenever the file changes, while it runs, on x86-64
and on riscv32 under qemu.

## Failures

A call that fails keeps whatever it stored before the failure, then the host's own function runs
and `assay_failures` goes up by one. Fuel bounds the jumps back to the top of a loop and the script
calls of one call from the host, so a script that loops forever costs at most its fuel.

## Checked values

A script stores plain integers. A host that needs a declared type checks the value first, and
Mettle refuses to build a host that skips the check. `examples/config` reads a port from a script
into `type Port = int32 where value >= 1 && value <= 65535`; without its range test the build
stops with "cannot prove `value >= 1` for `p`, which 'Port' requires".

## Cost

`examples/filter/run.sh count` counts instructions for a million packets with valgrind.

```mermaid
xychart-beta
  title "Instructions for one million packets, x86-64"
  x-axis ["filter built in", "no script", "filter as script"]
  y-axis "millions" 0 --> 700
  bar [84, 69, 640]
```

An `@open` function with no script costs about 11 instructions per call against the same
function with no `@open`, 68.8 million against 57.4 million for a million calls. The filter as a
script takes about 7.6 times the instructions of the same file built in as Mettle. A host that
wants the speed back appends the script to its own source, as `examples/filter/run.sh` does with
`native.mettle`.

## Targets

`tests/targets.sh` builds the test runner for `riscv64-linux` and `riscv32-linux` and runs every
test under qemu, against the same golden output as x86-64.
