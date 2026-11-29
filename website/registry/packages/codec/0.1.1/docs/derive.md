# @codec_derive

MessagePack and JSON for a struct, written by the compiler from its fields.

```mettle
import "codec/codec";
import "codec/derive";

@codec_derive struct Config {
  name: string;
  port: int32;
  tags: CodecList<string>;
}
```

| Function | Does |
|---|---|
| `Config_mp_write(v: Config*, b: CodecBuf*)` | MessagePack map from field name to value |
| `Config_mp_read(v: Config*, r: CodecReader*) -> bool` | keys in any order; unknown keys skipped, missing keys left as they are |
| `Config_json_write(v: Config*, w: CodecJson*)` | JSON object, one member per field |

Field types: `int8` to `int64`, `uint8` to `uint64`, `float32`, `float64`,
`bool`, `char`, `string`, another `@codec_derive` struct, a pointer to one
(nil when 0), and `CodecList<T>` or `T[N]` of any of these. Any other type
stops the build with a message naming the field.

Reading fails with `CODEC_ERR_TYPE` when an integer does not fit its field,
stops nesting through pointers at `CODEC_MP_DEPTH`, and returns strings as
views into the input. Read into a zeroed value, since lists are appended to.
Pointer fields and lists are allocated with `malloc`.

Each struct also gets a build-time rule that writes a zero value and reads it
back, so a mapping that does not round-trip stops the build.
