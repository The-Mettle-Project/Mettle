# erasure

Reed-Solomon erasure coding for [Mettle](https://github.com/Lex-Dellimere), written in pure Mettle. It stores data as k data shards plus m parity shards, and any k of them rebuild the rest. Shards match klauspost/reedsolomon byte for byte.

```
mbuild get erasure
```

```mettle
import "std/io";
import "std/mem";
import "erasure/erasure";

fn main() -> int32 {
  var size: int64 = 1024;
  var shards: uint8*[6];
  for i in 0..6 { shards[i] = (uint8*)malloc(size); }
  for i in 0..4 { for j in 0..size { shards[i][j] = (uint8)(i * 31 + j); } }

  var c: ErasureRS;
  if (erasure_rs_new(&c, 4, 2) != ERASURE_OK) { return 1; }
  erasure_rs_encode(&c, shards, size);

  var present: bool[6] = [true, true, true, true, true, true];
  present[1] = false;
  present[4] = false;
  var rc: int32 = erasure_rs_reconstruct(&c, shards, present, size);
  println("rebuild: {erasure_error_text(rc)}");
  erasure_rs_free(&c);
  return 0;
}
```

API reference: [docs/api.md](docs/api.md)

## License

Apache-2.0. See [LICENSE](LICENSE).
