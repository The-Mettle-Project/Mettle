# RaizeRealtime

Real-time layer of the raize web framework: epoll loop, WebSocket protocol, hub thread and Phoenix v2 channels.

Add it in `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("raize_realtime", "../raize_web/libs/realtime");
}
```

```mettle
import "std/io";
import "raize_core/core";
import "raize_realtime/realtime";

fn main() -> int32 {
  var b: RzBuf* = rz_buf_new();
  rz_chan_encode(b, "1", "2", "room:lobby", "new_msg", "[\"hi\"]");
  println(rz_buf_str(b));
  rz_buf_free(b);
  return 0;
}
```

The API reference is [docs/api.md](docs/api.md).

## License

Apache License 2.0. See [LICENSE](LICENSE).
