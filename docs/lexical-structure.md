# Lexical structure

How the compiler turns Mettle source text into tokens: comments, names,
literals, and the words you cannot use as names.

## Source text

Source files are UTF-8 and end in `.mettle`. A byte-order mark at the start of
a file is skipped. Line endings may be LF or CRLF.

Outside string literals, spaces, tabs, and newlines separate tokens and carry
no other meaning. A statement ends at a semicolon or at the end of a line, so
both of these are one statement:

```mettle
var a: int32 = 1;
var b: int32 = 2
```

An expression may span lines. The compiler keeps reading while the statement is
plainly unfinished, so a long call or a long arithmetic chain can be broken
across lines without a continuation marker. The break may go either side of the
operator:

```mettle
var trailing: float64 = x +
    a(i) +
    b(i);

var leading: float64 = x
    + a(i)
    + b(i);
```

A chain of member accesses reads the same way down the page, through `.` or
`->`. Blank lines inside a split expression are allowed.

`*` is the one operator that only splits on the trailing form, because a line
opening with it is a dereference-assignment statement:

```mettle
var n: int32 = compute()
*p = 5;                     // two statements, not one expression
```

A line that opens with `-`, `+` or `&` and is not indented past the statement
above it draws warning M0144, because it reads as a statement of its own while
the compiler joins it to the line above:

```text
var x: int32 = 1
-1;                         // M0144: x is 1 - 1
```

## Comments

`//` starts a comment that runs to the end of the line. `/*` starts a comment
that ends at the matching `*/`. An unterminated block comment is a lexical
error.

```mettle
// this line is a comment
var n: int32 = 0;  /* so is this */
```

## Identifiers

An identifier starts with a letter or `_` and continues with letters, digits,
and `_`. Identifiers are case sensitive.

A local you declare and never read draws a warning. Rename it with a leading
underscore to keep it on purpose:

```text
warning[M0141]: unused variable 'r'
   = help: remove it, or rename it to '_r' to keep it intentionally
```

## Keywords

These words are reserved and cannot name a variable, a type or a function. A
member name after `.` or `->` and a method name may still be one, so
`list.dispatch(0)` calls `CommandList_dispatch`:

```text
asm       barrier   break     case      const     continue  default
defer     dispatch  else      enum      errdefer  export    extern
fn        for       if        impl      import    import_str
match     method    new       private   return    struct    switch
this      trait     var       where     while     workgroup
```

The built-in type names are also reserved: `int8`, `int16`, `int32`, `int64`,
`uint8`, `uint16`, `uint32`, `uint64`, `float32`, `float64`, `string`.

Some names are recognized by position and stay usable elsewhere: `bool`,
`char`, `cstring`, `rawptr`, `comptime`, `volatile`, `in`, `sizeof`, `typeof`,
`Fn`, `Type`, `Field`, `quiesce`, `fallthrough`, `kernel`, `try`. Writing one where a
type belongs gets you that type. Writing one as a variable name works. `quiesce;`
and `fallthrough;` are statements only when a semicolon follows the name.
`kernel` declares a GPU kernel only where a declaration starts and a name or
`(` follows it; `var kernel: float32[9]` and `conv.kernel` name ordinary values.

An `asm` block is not lexed as Mettle at all. Everything between its braces is
handed to the compiler's own assembler for the target, x86 or RISC-V, which
has its own comment styles (`;`, `#`, `//`, `/* */`) and its own names for
instructions and registers.
Only `{name}` reaches back into Mettle, to name a variable. See
[Bare metal](bare-metal.md).

## Integer literals

Decimal, hexadecimal with `0x`, octal with `0o`, and binary with `0b`. Hex
digits and the `x`, `o` or `b` marker may be upper or lower case. A decimal
integer cannot start with `0`, so `0755` is an error: write `0o755` or `755`.

```mettle
var d: int32 = 1000;
var h: int32 = 0xFF;
var o: int32 = 0o755;
var b: int32 = 0b1010;
```

An integer literal with no other context is `int32`. Assigning it to a wider
type converts it in place, so `var n: int64 = 42` is exact. A literal too big
for its destination is rejected by [M0118](diagnostics.md).

## Float literals

A run of digits with a `.` in it is `float64`. To get a `float32`, name the
type or cast.

```mettle
var d: float64 = 3.14;
var f: float32 = (float32)3.14;
```

## Character literals

A single character in single quotes has type `char`, which is one byte. The
escapes are `\n`, `\t`, `\r`, `\`, `\'`, `\0`, and `\x` followed by two hex
digits for any byte, as in `'\x7f'`. Any other escape is an error.

```mettle
var c: char = 'h';
var nl: char = '\n';
```

## String literals

Text in double quotes has type `string`. The escapes are `\n`, `\t`, `\r`,
`\`, `\"`, `\0`, and `\xHH` for one byte, so `"a\xC3\xA9"` is `a` followed by
the two bytes of `é`. Any other escape is an error, as it is in a character
literal.

Every string literal is scanned for interpolation. `{expr}` splices the value
of `expr` into the text, and `{{` writes one literal `{`:

```mettle
var n: int32 = 7;
println("n is {n}, twice is {n * 2}, a brace is {{");
```

```text
n is 7, twice is 14, a brace is {
```

[Expressions](expressions.md#string-interpolation) covers what may appear
inside the braces and which types print how.

## Operators and punctuation

```text
+   -   *   /   %   ~   !   &   |   ^   <<  >>
&&  ||  ==  !=  <   >   <=  >=
=   +=  -=  *=  /=  %=  &=  |=  ^=  <<= >>=
++  --  ->  .   ..  ,   ;   :   @
(   )   {   }   [   ]
```

[Expressions](expressions.md#precedence) gives the precedence table.

## See also

- [Types](types.md)
- [Declarations](declarations.md)
