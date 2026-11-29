# RaizeResource

Resources for the raize web framework: declared attributes and actions, a typed code interface, a JSON API and a memory data layer.

Add it in `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("raize_resource", "../raize_web/libs/resource");
}
```

```mettle
import "std/io";
import "raize_core/core";
import "raize_resource/resource";

fn main() -> int32 {
  var errs: RzErrors;
  rz_errors_clear(&errs);
  println("errors: {rz_errors_count(&errs)}");
  return 0;
}
```

The API reference is [docs/api.md](docs/api.md).

## License

Apache License 2.0. See [LICENSE](LICENSE).
