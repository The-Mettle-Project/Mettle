# semver

Semantic Versioning 2.0.0 for Mettle: parse, compare and bump versions, and match them against npm ranges and Cargo requirements.

```bash
mbuild get semver
```

```mettle
import "std/io";
import "semver/semver";

fn main() -> int32 {
  match (semver_parse("1.4.2-rc.1+build.7")) {
    case Ok(v): { println("{v.major} {v.minor} {v.patch} pre={v.pre} build={v.build}"); }
    case Err(e): { println("bad version at {e.at}: {e.why}"); }
  }
  println("{semver_npm_satisfies(\"1.5.0\", \"^1.2 || 2.x\")}");
  println("{semver_cargo_matches(\"1.3.0\", \"~1.2\")}");
  return 0;
}
```

`examples/pick.mettle` picks the best version for a requirement: `mbuild run pick -- npm "^1.2" 1.1.0 1.4.2`.

The API is in [docs/api.md](docs/api.md).

## License

Apache-2.0. See [LICENSE](LICENSE).
