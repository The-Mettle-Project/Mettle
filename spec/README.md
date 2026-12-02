# The Mettle standard

Edition for Mettle 0.18.0. Chapter 1 says how to read it.

1. [Scope and conformance](01-scope.md)
2. [Lexical structure](02-lexical.md)
3. [Modules](03-modules.md)
4. [Types](04-types.md)
5. [Declarations](05-declarations.md)
6. [Expressions](06-expressions.md)
7. [Statements](07-statements.md)

Not yet written: 8 generics and traits, 9 ownership, 10 declared types and
deadlines, 11 effects, 12 compile-time evaluation, 13 foreign interface and
`asm`, 14 device code, 15 undefined behaviour. Rules in chapters 1 to 7 that
cite `gen.`, `own.`, `beh.` and similar names point at those chapters.

- [grammar.ebnf](grammar.ebnf): every production, generated
- [rules.md](rules.md): every rule name, generated
- [defects.md](defects.md): where `mettle` 0.18.0 disagrees with a rule
- [unchecked.txt](unchecked.txt): rules with no example, and why

```bash
python tools/spec/check.py            # run every example against bin/mettle
python tools/spec/check.py --write    # also regenerate grammar.ebnf and rules.md
python tools/spec/check.py --only 06  # one chapter
```
