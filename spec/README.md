# The Mettle standard

Edition for Mettle 0.18.0. Chapter 1 says how to read it.

1. [Scope and conformance](01-scope.md)
2. [Lexical structure](02-lexical.md)
3. [Modules](03-modules.md)
4. [Types](04-types.md)
5. [Declarations](05-declarations.md)
6. [Expressions](06-expressions.md)
7. [Statements](07-statements.md)
8. [Generics and traits](08-generics.md)
9. [Ownership](09-ownership.md)
10. [Declared types and deadlines](10-declared-types.md)
11. [Effects](11-effects.md)
12. [Compile-time evaluation](12-compile-time.md)
13. [Foreign interface and machine access](13-foreign.md)
14. [Device code](14-device.md)
15. [Undefined behaviour](15-undefined.md)

- [grammar.ebnf](grammar.ebnf): every production, generated
- [rules.md](rules.md): every rule name, generated
- [defects.md](defects.md): where `mettle` disagrees with a rule
- [unchecked.txt](unchecked.txt): rules with no example, and why

```bash
python tools/spec/check.py            # run every example against bin/mettle
python tools/spec/check.py --write    # also regenerate grammar.ebnf and rules.md
python tools/spec/check.py --only 06  # one chapter
python tools/spec/check.py --corpus   # also parse stdlib, examples and packages
```
