# Reference

A host imports `assay`, which passes on `assay/bind`, `assay/machine` and `assay/program`.

## Generators

- `@give fn name(...)` lets scripts call the function. It writes `name__give() -> AssayGive`.
- `@open fn name(...)` lets a script replace the function. It writes `name__open() -> AssayOpen`
  and the global `name__patch`.
- `@shape struct Name` lets scripts read and store the struct's fields through a `Name*`. It writes
  `Name__shape() -> AssayShape`.

A parameter, result or field a script can hold is one of `bool`, `char`, `int8` to `int64`,
`uint8` to `uint64`, `string`, `uint8[]` or a pointer to a shaped struct. `@give` and `@open`
refuse a function with any other type. A field of another type stays in the struct and a script
that reads it fails to load.

## Functions

- `assay_new(words: int64, most: int32) -> Assay` makes a machine with a stack of `words` 8-byte
  words and calls nested at most `most` deep.
- `assay_give(m: Assay*, g: AssayGive)` offers a host function to scripts.
- `assay_shape(m: Assay*, s: AssayShape)` offers a host struct to scripts.
- `assay_open(m: Assay*, o: AssayOpen)` offers a host function for scripts to replace.
- `assay_text(m: Assay*, bytes: int64)` sets how many bytes the strings with `{}` that one call
  from the host builds may hold at once. It is 4096 unless set.
- `assay_fuel(m: Assay*, steps: int64)` bounds each call from the host to `steps` jumps back to
  the top of a loop and script calls. 0 removes the bound.
- `assay_load(m: Assay*, file: string, text: string) -> bool` checks and compiles a script, runs
  its global initializers and puts it in place of the one the machine held. On false the old
  script keeps running and `assay_error` says why.
- `assay_error(m: Assay*) -> string` gives the last load error or run failure as
  `file:line: message`.
- `assay_failures(m: Assay*) -> int64` counts calls whose script failed, after which the host's
  own function ran.
- `assay_free(m: Assay*)` unbinds every open function, so each runs its own body again, and frees
  the machine.
- `assay_run(owner: rawptr, index: int32, a: int64*) -> bool` runs a script function on argument
  words. The code `@open` writes calls it.
- `bytes_at(p: uint8*, n: int64) -> uint8[]` makes a `uint8[]` of the `n` bytes at `p`.

## Script grammar

```text
script     = { fn | global }
global     = ("var" | "const") name [":" type] ["=" expr] ";"
fn         = "fn" name "(" [name ":" type {"," name ":" type}] ")" ["->" type] block
block      = "{" {statement} "}"
statement  = ("var" | "const") name [":" type] ["=" expr] ";"
           | "if" expr block ["else" (block | if)]
           | "while" expr block
           | "for" name "in" (expr ".." expr | expr) block
           | "switch" expr "{" {"case" cases ":" [block]} ["default" ":" block] "}"
           | "return" [expr] ";" | "break" ";" | "continue" ";"
           | block | place ("=" | update) expr ";" | place ("++" | "--") ";" | call ";"
update     = "+=" | "-=" | "*=" | "/=" | "%=" | "&=" | "|=" | "^=" | "<<=" | ">>="
type       = name ["*" | "[" "]"]
expr       = binary operators of Mettle over unary
unary      = ("-" | "!" | "~") unary | "(" type ")" unary | postfix
postfix    = primary {("." | "->") name ["(" [expr {"," expr}] ")"] | "[" expr "]"}
primary    = number | 'c' | "text" | true | false | name | call | "(" expr ")" | choice
           | "switch" expr "{" {"case" cases ":" expr ","} "default" ":" expr [","] "}"
choice     = "if" expr arm "else" (arm | choice)
arm        = "{" expr "}" | expr
cases      = expr [".." expr] {"," expr [".." expr]}
```

`o.name(...)` and `o->name(...)` on a `Shape*`, or on a field holding a `Shape`, call the host's
`Shape_name__ptr` with `o` first, as Mettle calls a pointer method. `for c in s` walks a `string`
as `char` values and a `uint8[]` as `uint8` values, reading `s` once.

`x += e` stores `x + e` into `x`, and `x++` stores `x + 1`. A place that holds a call, such as
`xs[next()]`, takes `=` only.

A case takes numbers or characters written out, and `lo..hi` includes `hi`. A case with no block
runs the next case's block. `break` in a `switch` statement leaves the switch.

A string may hold `{expr}` where `expr` is an integer, `char`, `bool` or `string`, as in Mettle,
when the string is itself an argument of a host function. `{{` writes `{`. `{expr:format}` pads
and picks a base, with format `[[fill]align][0][width][x|X|b|o]` and a width up to 255.

Operators bind as in Mettle, tightest first: `* / %`, `+ -`, `<< >>`, `< <= > >=`, `== !=`, `&`,
`^`, `|`, `&&`, `||`.

## Run failures

A call fails, and the host's own function runs in its place, on division by zero, an index past
the length, a field read or stored through a null pointer, running out of fuel, calls nested
past the stack and strings with `{}` past the bytes `assay_text` set. A global initializer that
fails makes `assay_load` give false.

## Load limits

Expressions and blocks nest at most 256 levels, counting each parenthesis and each unary operator,
so a hostile script fails to load instead of exhausting the host's stack.
