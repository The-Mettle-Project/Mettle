# RaizeApp

App layer of the raize web framework: rz_run, declarations for routes, Signals, resources, channels and guards, middleware and timers.

Add it in `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("raize_app", "../raize_web/libs/app");
}
```

```mettle
import "raize_core/core";
import "raize_app/app";

fn home(ctx: RzContext*) -> int32 { return rz_ctx_text(ctx, 200, "hello"); }

fn declare(app: RzApp*) { rz_get(app, "/", &home); }

fn main() -> int32 { return rz_run("hello", &declare); }
```

The API reference is [docs/api.md](docs/api.md).

## License

Apache License 2.0. See [LICENSE](LICENSE).
