# RaizeSignal

Signals for the raize web framework: server-rendered real-time views with html literals, diff rendering and a small browser client.

Add it in `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("raize_signal", "../raize_web/libs/signal");
}
```

```mettle
import "std/io";
import "raize_core/core";
import "raize_signal/signal";

fn main() -> int32 {
  var statics: string[2] = ["<p>Count: ", "</p>"];
  var h: RzHtml* = rz_html_node(&statics[0], 2, 1);
  rz_html_put_text(h, 0, "<3>");
  var out: RzBuf* = rz_buf_new();
  rz_html_render(h, out);
  println(rz_buf_str(out));
  rz_buf_free(out);
  rz_html_free(h);
  return 0;
}
```

The API reference is [docs/api.md](docs/api.md).

## License

Apache License 2.0. See [LICENSE](LICENSE).
