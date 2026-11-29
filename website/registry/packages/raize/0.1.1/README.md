# raize

A web framework for [Mettle](https://github.com/The-Mettle-Project/Mettle): HTTP/1.1 server, router, middleware, templates, Signals (server-rendered real-time views), channels, resources, sessions and JSON APIs. `import "raize/raize";` brings in the whole framework; each layer is also its own package under `libs/`.

Clone it with its submodules and the libraries it uses next to it:

```bash
git clone --recursive https://github.com/Lex-Dellimere/RaizeWeb.git raize_web
./raize_web/tools/clone-deps.sh
```

Then add it in `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("raize", "../raize_web");
}
```

```mettle
import "raize/raize";

fn home(ctx: RzContext*) -> int32 { return rz_ctx_text(ctx, 200, "hello"); }

fn declare(app: RzApp*) { rz_get(app, "/", &home); }

fn main() -> int32 { return rz_run("hello", &declare); }
```

`make test` runs the lint and the unit tests; `make integration` runs every suite over real sockets. Examples are in `examples/`.

API references: [core](libs/core/docs/api.md), [realtime](libs/realtime/docs/api.md), [template](libs/template/docs/api.md), [signal](libs/signal/docs/api.md), [resource](libs/resource/docs/api.md), [app](libs/app/docs/api.md), [session](libs/session/docs/api.md), [auth](libs/auth/docs/api.md), [api](libs/api/docs/api.md), [telemetry](libs/telemetry/docs/api.md).

## License

Apache License 2.0. See [LICENSE](LICENSE).
