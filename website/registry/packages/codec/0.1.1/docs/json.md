# JSON writer

RFC 8259: <https://www.rfc-editor.org/rfc/rfc8259>

```mettle
var b: CodecBuf;
codec_buf_init(&b, 256);
var w: CodecJson;
codec_json_init(&w, &b);
codec_json_object(&w);
codec_json_field_int(&w, "id", 7);
codec_json_end(&w);
if (codec_json_finish(&w) == CODEC_OK) { println(codec_buf_view(&b)); }
```

## Functions

| Signature | Does |
|---|---|
| `codec_json_init(w: CodecJson*, out: CodecBuf*)` | starts a writer |
| `codec_json_init_flags(w, out, flags: int32)` | the same with flags |
| `codec_json_pretty(w, spaces: int32)` | indents each level by spaces |
| `codec_json_object(w)`, `codec_json_array(w)`, `codec_json_end(w)` | brackets |
| `codec_json_key(w, k: string)` | member name; its value goes next |
| `codec_json_string(w, s: string)` | string |
| `codec_json_bytes_as_string(w, p: uint8*, n: int64)` | string from raw bytes |
| `codec_json_int(w, v: int64)`, `codec_json_uint(w, v: uint64)` | integers |
| `codec_json_float(w, v: float64)`, `codec_json_float32(w, v: float32)` | shortest digits that read back exactly |
| `codec_json_bool(w, v: bool)`, `codec_json_null(w)` | bool, null |
| `codec_json_raw(w, text: string)` | text that is already JSON, unchecked |
| `codec_json_field_string`, `_int`, `_uint`, `_float`, `_bool`, `_null` `(w, k, v)` | a key and a value |
| `codec_json_finish(w) -> int32` | `CODEC_OK`, or the first error |
| `codec_format_f64(v: float64, out: uint8*) -> int32` | writes a float to a buffer of 32 bytes or more; length, or 0 for NaN and infinity |
| `codec_format_f32(v: float32, out: uint8*) -> int32` | the same for float32 |
| `codec_format_i64(v: int64, p: uint8*) -> int32`, `codec_format_u64(v: uint64, p: uint8*) -> int32` | decimal integer; length |

Commas, colons and indentation are added for you. A value where a key belongs,
a key in an array, an unclosed object or a second top-level value gives
`CODEC_ERR_STATE`. Nesting stops at 256 levels.

## Flags

| Flag | Effect |
|---|---|
| `CODEC_JSON_ASCII` | non-ASCII as `\uXXXX`, with surrogate pairs |
| `CODEC_JSON_LOSSY_UTF8` | invalid UTF-8 becomes U+FFFD; the default is `CODEC_ERR_UTF8` |
| `CODEC_JSON_ESCAPE_SLASH` | `/` as `\/` |
| `CODEC_JSON_NAN_ERROR` | NaN and infinity are an error; the default writes `null` |

Floats follow JavaScript's layout (`1`, `0.5`, `1e+21`, `1.5e-7`); `-0.0` is
written as `-0`.

## Streaming

Send `codec_buf_view(&b)`, then set `b.len = 0` before writing more; the
writer keeps its nesting state. A buffer from `codec_buf_fixed` never
allocates and fails with `CODEC_ERR_LIMIT` when full.
