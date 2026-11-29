# RaizeCore

HTTP core of the raize web framework: strings, status codes, request context, router, HTTP/1.1 server, middleware, config and static files.

Add it in `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("raize_core", "../raize_web/libs/core");
}
```

```mettle
import "std/io";
import "raize_core/core";

fn main() -> int32 {
  println(rz_status_text(RZ_E_NOT_FOUND));
  return 0;
}
```

The API reference is [docs/api.md](docs/api.md).

## License

Apache License 2.0. See [LICENSE](LICENSE).
