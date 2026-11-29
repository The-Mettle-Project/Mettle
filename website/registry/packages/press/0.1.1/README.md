# Press

Compression for [Mettle](https://github.com/The-Mettle-Project/Mettle), written in pure Mettle: DEFLATE, zlib, gzip, Zstandard, LZ4, CRC-32, Adler-32 and xxHash, one-shot and streaming.

## Install

Add Press to your project's `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("press", "../press");
}
```

## Example

```mettle
import "std/io";
import "press/press";

fn main() -> int32 {
  var text: string = "hello hello hello hello";
  var packed: PressBuf;
  var rc: int32 = press_gzip_compress(text.chars, (int64)text.length, 6, &packed);
  if (rc != PRESS_OK) { return 1; }

  var back: PressBuf;
  press_buf_limit(&back, 1 << 20);
  rc = press_gzip_decompress(packed.data, packed.len, &back);
  if (rc != PRESS_OK) { println("gzip: {press_error_text(rc)}"); return 1; }

  press_buf_free(&packed);
  press_buf_free(&back);
  return 0;
}
```

See [examples/gz](examples/gz) for a gzip tool built on the streaming API.

## Documentation

[docs/api.md](docs/api.md) lists every function.

## License

Apache License 2.0. See [LICENSE](LICENSE).
