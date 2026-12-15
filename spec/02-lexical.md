# 2. Lexical structure

## 2.1 Source text

`lex.source.encoding` A module is a byte sequence. Bytes 0x80 to 0xFF are
permitted only inside comments, string literals and character literals, where
they pass through unchanged. A module containing such a byte anywhere else is
ill-formed.

```mettle run
import "std/io";

fn main() -> int32 {
  var word: string = "né";
  println("{word.length}");
  return 0;
}
```

```text
3
```

```mettle reject E0001
fn main() -> int32 {
  var café: int32 = 0;
  return café;
}
```

> Nothing validates the bytes as UTF-8. A string literal holding an invalid
> sequence compiles, and `std/utf8` is where a program checks one.

`lex.source.bom` A UTF-8 byte order mark (EF BB BF) at offset 0 is ignored.

```mettle start=bom
fn main() -> int32 {
  return 0;
}
```

`lex.source.lines` LF ends a line. CR is white space, so CRLF files lex the
same as LF files.

```mettle eol=crlf
fn main() -> int32 {
  var x: int32 = 1
  return x - 1
}
```

`lex.source.tokens` Tokenization is greedy: at each position the lexer takes
the longest token that matches (maximal munch). `>>=` is one token, and
`a+++b` lexes as `a ++ + b`.

```mettle run
import "std/io";

fn main() -> int32 {
  var bits: int32 = 64;
  bits >>= 2;
  println("{bits}");
  return 0;
}
```

```text
16
```

> Maximal munch is why `Option<Option<int32>>` needs help from the parser:
> the lexer produces `>>` and `parser_consume_type_arg_close` in
> `src/parser/parser.c` splits it when a type argument list is open.

```ebnf
source = { white-space | comment | token } ;
end-of-line = ? a line feed that rule lex.line.end keeps as a token ? ;
end-of-module = ? the end of the module ? ;
token = word | number | char-literal | string-literal | punctuation ;
white-space = " " | ? HT ? | ? LF ? | ? CR ? | ? VT ? | ? FF ? ;
```

## 2.2 Comments

```ebnf
comment = line-comment | block-comment ;
line-comment = "//" { ? any byte except LF ? } ;
block-comment = "/*" { block-comment | ? any byte ? } "*/" ;
```

`lex.comment.line` A line comment runs from `//` to the byte before the next
LF. The LF itself is not part of the comment, so it can still end a statement
(`lex.line.end`).

```mettle
fn main() -> int32 {
  var code: int32 = 0 // no semicolon; the LF ends the statement
  return code
}
```

`lex.comment.block` Block comments nest. Each `/*` needs its own `*/`.

```mettle
fn main() -> int32 {
  /* outer /* inner */ still the outer comment */
  return 0;
}
```

> C and Go end a block comment at the first `*/`. Code that is correct there
> and contains `/*` inside a block comment changes meaning here.

`lex.comment.open` An unterminated block comment makes the module
ill-formed.

```mettle reject E0001
fn main() -> int32 {
  /* never closed
  return 0;
}
```

`lex.comment.space` A comment separates the tokens on either side of it.

```mettle
fn main() -> int32 {
  return/* between two tokens */0;
}
```

## 2.3 Words

```ebnf
word = word-start { word-start | digit } ;
word-start = "a" .. "z" | "A" .. "Z" | "_" ;
digit = "0" .. "9" ;
```

`lex.word.case` Words are case-sensitive.

```mettle
fn main() -> int32 {
  var count: int32 = 1;
  var Count: int32 = 2;
  return count + Count - 3;
}
```

`lex.word.keyword` The 44 reserved words below cannot be declared as names.
The table is `g_lex_keywords` in `src/lexer/lexer.c`.

```text
asm       barrier   break     case      const     continue  default
defer     dispatch  else      enum      errdefer  export    extern
fn        for       if        impl      import    import_str
match     method    new       private   return    struct    switch
this      trait     var       where     while     workgroup
float32   float64   int8      int16     int32     int64     string
uint8     uint16    uint32    uint64
```

```mettle reject E0002
fn main() -> int32 {
  var match: int32 = 1;
  return match;
}
```

```mettle reject E0002
fn main() -> int32 {
  var int32: int32 = 1;
  return int32;
}
```

`lex.word.contextual` A word outside that list is an identifier, including
the ones the grammar gives a meaning in one position: `bool`, `char`,
`cstring`, `rawptr`, `true`, `false`, `type`, `effect`, `in`, `comptime`,
`volatile`, `kernel`, `Fn`, `sizeof`, `typeof`, `try` and others named where
they are used.

```mettle
fn main() -> int32 {
  var true: int32 = 1;
  var type: int32 = 2;
  var in: int32 = 3;
  var kernel: int32 = 4;
  var bool: int32 = 5;
  return true + type + in + kernel + bool - 15;
}
```

> Shadowing `true` compiles, as the example shows. `bool`, `true` and `false`
> are absent from `g_lex_keywords` while `int32` and `string` are in it.

`lex.word.asm` Inside an `asm` block, x86 mnemonics and register names are
recognized without regard to case. Outside one they are identifiers.

```mettle
fn main() -> int32 {
  var mov: int32 = 1;
  var RAX: int32 = 2;
  return mov + RAX - 3;
}
```

> The lexer does not know where an `asm` block starts. It tags these 49 words
> (`g_lex_asm_words`) everywhere and `parser_is_identifier_like` turns them
> back into identifiers. A consequence: `rax` and `RAX` are two different
> variables but one register.

## 2.4 Numeric literals

```ebnf
number = hex-literal | binary-literal | octal-literal | decimal-literal ;
hex-literal = "0" ( "x" | "X" ) hex-digit { hex-digit } ;
binary-literal = "0" ( "b" | "B" ) ( "0" | "1" ) { "0" | "1" } ;
octal-literal = "0" ( "o" | "O" ) octal-digit { octal-digit } ;
decimal-literal = digit { digit } [ "." { digit } ] [ exponent ] ;
exponent = ( "e" | "E" ) [ "+" | "-" ] digit { digit } ;
hex-digit = digit | "a" .. "f" | "A" .. "F" ;
octal-digit = "0" .. "7" ;
```

There are no digit separators and no type suffixes. `1_000` is the literal
`1` followed by the identifier `_000`, which the parser rejects. The type of
a literal comes from `type.int.literal` and `type.float.literal`.

`lex.int.forms` Integer literals are decimal, or hexadecimal, octal or binary
after the prefix `0x`, `0o` or `0b`. Prefix letters and hexadecimal digits
are case-insensitive.

```mettle run
import "std/io";

fn main() -> int32 {
  println("{1000} {0xFF} {0Xff} {0o755} {0b1010}");
  return 0;
}
```

```text
1000 255 255 493 10
```

`lex.int.digits` A prefix needs at least one digit of its base. A binary or
octal literal directly followed by a decimal digit outside its base is
ill-formed.

```mettle reject E0001
fn main() -> int32 {
  return 0x;
}
```

```mettle reject E0001
fn main() -> int32 {
  return 0b102;
}
```

```mettle reject E0001
fn main() -> int32 {
  return 0o18;
}
```

`lex.int.zero` A decimal integer literal longer than one digit does not start
with `0`.

```mettle reject E0001
fn main() -> int32 {
  return 0755;
}
```

> C reads `0755` as octal. Mettle rejects the spelling so that neither
> reading can be the silent one; the diagnostic offers `0o755` and `755`
> (`lexer_reject_leading_zero`).

`lex.int.range` An integer literal is at most 2^64 - 1.

```mettle reject E0002
fn main() -> int32 {
  var big: uint64 = 99999999999999999999;
  return (int32)big;
}
```

> The parser converts the digits, so the code is `E0002`. An octal literal
> past the limit is caught earlier, in the lexer, and reports `E0001`.

`lex.float.forms` A decimal literal with a fraction part or an exponent is a
float literal. The integer part is required and the fraction digits are not:
`4.` is a float, `.5` is a syntax error. Hexadecimal float literals do not
exist.

```mettle run
import "std/io";

fn main() -> int32 {
  println("{3.25} {1e3} {2.5E-1} {4.}");
  return 0;
}
```

```text
3.25 1000.0 0.25 4.0
```

```mettle reject E0002
fn main() -> int32 {
  var half: float64 = .5;
  return (int32)half;
}
```

A second `.` in a number is ill-formed:

```mettle reject E0001
fn main() -> int32 {
  var odd: float64 = 1.2.3;
  return (int32)odd;
}
```

`lex.float.range` `..` is never part of a number. `0..5` is three tokens.

```mettle run
import "std/io";

fn main() -> int32 {
  var total: int32 = 0;
  for i in 0..5 { total = total + i; }
  println("{total}");
  return 0;
}
```

```text
10
```

## 2.5 Character literals

```ebnf
char-literal = "'" ( char-escape | ? any byte except ', \, LF and CR ? ) "'" ;
char-escape = '\' ( "n" | "t" | "r" | '\' | "'" | "0" | "x" hex-digit [ hex-digit ] ) ;
```

`lex.char.one` A character literal denotes one byte. A multi-byte UTF-8
character between the quotes is ill-formed, as is an empty literal.

```mettle run
import "std/io";

fn main() -> int32 {
  var letter: char = 'h';
  println("{letter} {(int32)letter}");
  return 0;
}
```

```text
h 104
```

```mettle reject E0001
fn main() -> int32 {
  var pair: char = 'ab';
  return (int32)pair;
}
```

```mettle reject E0001
fn main() -> int32 {
  var wide: char = 'é';
  return (int32)wide;
}
```

`lex.char.escape` The escape sequences are `\n` (0x0A), `\t` (0x09), `\r`
(0x0D), `\\`, `\'`, `\0` and `\x` with one or two hexadecimal digits. Any
other character after the backslash is ill-formed.

```mettle run
import "std/io";

fn main() -> int32 {
  println("{(int32)'\n'} {(int32)'\t'} {(int32)'\r'} {(int32)'\\'}");
  println("{(int32)'\''} {(int32)'\0'} {(int32)'\x7f'} {(int32)'\xA'}");
  return 0;
}
```

```text
10 9 13 92
39 0 127 10
```

```mettle reject E0001
fn main() -> int32 {
  var bad: char = '\q';
  return (int32)bad;
}
```

> `\x` stops after two digits and accepts one, so `'\xA'` is 0x0A. There is
> no `\u` escape and no octal escape other than `\0`. `\"` is valid in a
> string literal and not here.

## 2.6 String literals

```ebnf
string-literal = '"' { string-escape | interpolation | "{{" | ? any byte except ", \ and { ? } '"' ;
string-escape = '\' ( "n" | "t" | "r" | '\' | '"' | "0" | "x" hex-digit [ hex-digit ] ) ;
interpolation = "{" ? expression source text, up to the matching } ? "}" ;
```

`lex.string.bytes` A string literal denotes the bytes between its quotes
after escape processing. A literal may contain LF, which then becomes a byte
of the string. There is no raw-string form.

```mettle run
import "std/io";

fn main() -> int32 {
  var text: string = "one
two";
  println("{text.length}");
  return 0;
}
```

```text
7
```

`lex.string.escape` String literals accept the escapes of `lex.char.escape`
with `\"` in place of `\'`.

```mettle run
import "std/io";

fn main() -> int32 {
  println("tab\there \x41 \\ \" end");
  return 0;
}
```

```text
tab	here A \ " end
```

```mettle reject E0001
fn main() -> int32 {
  var bad: string = "a\qb";
  return (int32)bad.length;
}
```

`lex.string.open` A string literal that reaches the end of the module
without a closing quote is ill-formed.

```mettle reject E0001
fn main() -> int32 {
  var open: string = "never closed;
  return 0;
}
```

`lex.string.interpolation` An unescaped `{` starts an interpolation. The
lexer finds its end by counting braces, skipping nested string and character
literals (`lexer_interpolation_end`). The text between the braces is parsed
as an `expression` (chapter 6), and `expr.interpolation.value` gives its
result.

```mettle run
import "std/io";

fn main() -> int32 {
  var n: int32 = 7;
  println("n is {n}, twice is {n * 2}, text is {"in{n}"}");
  return 0;
}
```

```text
n is 7, twice is 14, text is in7
```

> There is no separate format-string type and no `f` prefix: every string
> literal is scanned. JSON and C source embedded in a literal therefore need
> their braces doubled.

`lex.string.brace` `{{` denotes one `{`. A `}` outside an interpolation
denotes itself, and `}}` is two bytes.

```mettle run
import "std/io";

fn main() -> int32 {
  println("open {{ close } both {{}} end");
  return 0;
}
```

```text
open { close } both {}} end
```

> The asymmetry is deliberate in the lexer (`lexer_read_string_body` only
> special-cases `{{`), and it surprises people coming from Rust or Python,
> where `}}` is the escape.

## 2.7 Punctuation

```ebnf
punctuation = "<<=" | ">>=" | "&&" | "||" | "==" | "!=" | "<=" | ">="
            | "<<" | ">>" | "+=" | "-=" | "*=" | "/=" | "%=" | "&=" | "|="
            | "^=" | "++" | "--" | "->" | ".."
            | "+" | "-" | "*" | "/" | "%" | "~" | "!" | "&" | "|" | "^"
            | "<" | ">" | "=" | "." | "," | ";" | ":" | "@"
            | "(" | ")" | "{" | "}" | "[" | "]" ;
```

`#`, `$`, `?`, the backquote and `\` outside a literal start no token.

`lex.punct.unknown` A byte that starts no token makes the module ill-formed.

```mettle reject E0001
fn main() -> int32 {
  return 1 $ 2;
}
```

## 2.8 Line ends

Statements end at `;` or at an LF. `mettle` implements `lex.line.bracket` and
`lex.line.trailing` in the lexer (`lexer_token_continues_line`) and
`lex.line.leading` in the parser (`parser_operator_opens_continuation_line`,
`parser_skip_chain_continuation`).

`lex.line.end` An LF is the token `end-of-line` unless `lex.line.bracket`,
`lex.line.trailing` or `lex.line.leading` makes it white space. A production
that does not mention `end-of-line` skips any that appear, which is what
allows blank lines and a `{` on its own line.

```mettle
fn main() -> int32
{
  var x: int32 = 1
  var y: int32 = 2; var z: int32 = 3

  return x + y + z - 6
}
```

```mettle reject E0002
fn main() -> int32 { var a: int32 = 1 return a - 1 }
```

`lex.line.bracket` An LF inside `( )` or `[ ]` is white space. Braces do not
have this effect.

```mettle run
import "std/io";

fn add(a: int32,
       b: int32) -> int32 {
  return a + b;
}

fn main() -> int32 {
  var xs: int32[3] = [
    1,
    2,
    3
  ];
  println("{add(xs[0],
               xs[2])}");
  return 0;
}
```

```text
4
```

`lex.line.trailing` An LF is white space after a binary operator, an
assignment operator, `->`, `.` or `..`.

```mettle run
import "std/io";

fn main() -> int32 {
  var sum: int32 = 1 +
    2 *
    3;
  var big: bool = sum >
    6;
  println("{sum} {big}");
  return 0;
}
```

```text
7 true
```

`lex.line.leading` Inside an expression, an LF is white space when the next
token is `.`, `->`, or a binary operator other than `*`. Blank lines may
intervene.

```mettle run
import "std/io";

struct Point { x: int32; y: int32; }

fn Point_sum(p: Point) -> int32 { return p.x + p.y; }

fn main() -> int32 {
  var p: Point = { x: 3, y: 4 };
  var total: int32 = p
    .sum()

    + 10
    - 1;
  println("{total}");
  return 0;
}
```

```text
16
```

> `-` and `&` are binary operators here even though they are also prefix
> operators. A statement cannot begin with a negation or an address-of, since
> an expression statement must be a call or an assignment (`stmt.expr.kinds`),
> so nothing is lost.

`lex.line.star` A line starting with `*` starts a new statement.

```mettle run
import "std/io";

fn main() -> int32 {
  var n: int32 = 1;
  var p: int32* = &n;
  var m: int32 = n
  *p = 5;
  println("{n} {m}");
  return 0;
}
```

```text
5 1
```

> `*p = 5;` is a common statement, so `*` is the one binary operator that
> cannot lead a continuation line. Break a product after the `*`.
