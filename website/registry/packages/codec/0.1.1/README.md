# Codec

Protocol Buffers with a `.proto` compiler and gRPC framing, MessagePack, a JSON
writer and CBOR for [Mettle](https://github.com/The-Mettle-Project/Mettle), in
pure Mettle.

## Use it

In your `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep("codec", "v0.1.0");
}
```

```mettle
import "codec/codec";
import "codec/derive";
import "std/io";

@codec_derive struct Job {
  id: uint64;
  name: string;
}

fn main() -> int32 {
  var job: Job;
  job.id = 7;
  job.name = "build";

  var b: CodecBuf;
  codec_buf_init(&b, 256);
  Job_mp_write(&job, &b);

  var r: CodecReader;
  codec_rd_init(&r, b.data, b.len);
  var back: Job;
  if (!Job_mp_read(&back, &r)) {
    println(codec_error_name(r.err));
    return 1;
  }
  println("{back.name} {back.id}");
  return 0;
}
```

## API reference

[Protocol Buffers and gRPC](docs/protobuf.md), [MessagePack](docs/msgpack.md),
[JSON writer](docs/json.md), [CBOR](docs/cbor.md), [@codec_derive](docs/derive.md),
[testing](docs/testing.md) and [references](docs/references.md).

## License

Apache-2.0. See [LICENSE](LICENSE) and [NOTICE](NOTICE).
