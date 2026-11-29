# raize_telemetry

Named events, handlers and spans for Mettle programs, in the style of Elixir's `:telemetry`. It has no dependencies, uses the `tm_` prefix, and runs on Linux x86-64.

Add it in `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("raize_telemetry", "../raize_web/libs/telemetry");
}
```

```mettle
import "std/io";
import "raize_telemetry/raize_telemetry";

var g_req_stop: int32 = 0;

fn log_request(ev: TmEvent*, cfg: rawptr) {
  var d: TmKV* = tm_kv_find(ev->meas, ev->n_meas, "duration_ns");
  if (d != 0) { println("duration_ns {d->val.i}"); }
}

fn main() -> int32 {
  tm_init();
  g_req_stop = tm_event("app.request.stop");
  tm_attach("logger", "app.request", &log_request, (rawptr)0);

  if (tm_has_handlers(g_req_stop)) {
    var meas: TmKV[1];
    meas[0] = tm_int("duration_ns", 1234);
    var meta: TmKV[1];
    meta[0] = tm_str("route", "/users/:id");
    tm_execute(g_req_stop, &meas[0], 1, &meta[0], 1);
  }
  tm_shutdown();
  return 0;
}
```

The API reference is [docs/api.md](docs/api.md). `mbuild test-programs` runs the suites in debug and release.

## License

Apache License 2.0. See [LICENSE](LICENSE).
