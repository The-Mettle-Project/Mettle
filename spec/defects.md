# Defects in mettle 0.18.0

Places where the reference implementation disagrees with the standard. Each
entry names the rule and what `mettle` does. The example under the rule
carries the defect's number, and `tools/spec/check.py` fails when an entry
here stops reproducing.

D1 to D6 were found and fixed on 2026-12-02. Their numbers are not reused.

## D7 a range counter takes its type from the lower bound

Rule `stmt.for.range`. Found 2026-12-02.

`for i in 0..n` with `n: int64` gives `i` the type `int32`, the type of the
literal `0`. [control-flow.md](../docs/control-flow.md) says the counter
takes its type from the bound. The comparison widens `i`, so a loop whose `n`
exceeds 2147483647 wraps the counter and does not end. Writing the type,
`for i: int64 in 0..n`, gives an `int64`.

## D8 a string loop rereads its subject

Rule `stmt.for.each`. Found 2026-12-02.

`for c in s` reads `s` again on each iteration when `s` is a variable, so
assigning `s` in the body ends or redirects the loop. Slices are held since
2026-12-02. A held copy of a string that owns its bytes would outlive the drop
that the assignment inserts (`src/semantic/ownership_string.c`), so the fix
needs the drop to wait for the loop.
