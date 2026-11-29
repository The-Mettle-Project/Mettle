# regex

Regular expressions for Mettle, in pure Mettle. Matching takes time linear in the haystack, so no pattern can backtrack catastrophically.

## Add it

```mettle
fn deps() {
  mb_dep_path("regex", "../regex");
}
```

## Example

```mettle
import "std/io";
import "std/core";
import "regex/regex";

fn main() -> int32 {
  match (regex_new("(?P<user>[\\w.]+)@(?P<host>[\\w.]+)")) {
    case Ok(re): {
      var h: string = "mail ada@example.org today";
      var c: RegexCaptures = regex_captures_new(re);
      if (regex_captures(re, h, &c)) {
        println("user {regex_group_str(&c, h, 1)} host {regex_group_str(&c, h, 2)}");
      }
      regex_captures_free(&c);
      regex_free(re);
    }
    case Err(e): { println("bad pattern at byte {e.offset}: {e.msg}"); }
  }
  return 0;
}
```

Mettle string literals interpolate `{...}`, so a literal `{` in a pattern is written `{{`.

## Reference

- [docs/api.md](docs/api.md): public functions
- [docs/syntax.md](docs/syntax.md): pattern syntax and flags
- [docs/benchmarks.md](docs/benchmarks.md): timings against ripgrep

## License

Apache-2.0, see [LICENSE](LICENSE). Unicode and test data come from third parties, see [THIRD_PARTY.md](THIRD_PARTY.md).
