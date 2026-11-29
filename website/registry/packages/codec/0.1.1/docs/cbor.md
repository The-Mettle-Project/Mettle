# CBOR

RFC 8949: <https://www.rfc-editor.org/rfc/rfc8949>

## Writing

Heads use the shortest form (preferred serialization). NaN is written as
`0xf97e00`.

| Signature | Writes |
|---|---|
| `codec_cbor_uint(b: CodecBuf*, v: uint64)`, `codec_cbor_int(b, v: int64)` | integers |
| `codec_cbor_nint(b, m: uint64)` | the negative integer -1 minus m, below the int64 range |
| `codec_cbor_bytes(b, p: uint8*, n: int64)`, `codec_cbor_text(b, s: string)` | strings |
| `codec_cbor_array(b, n: int64)`, `codec_cbor_map(b, n: int64)` | headers; items follow |
| `codec_cbor_tag(b, tag: uint64)` | tag; the tagged item follows |
| `codec_cbor_begin(b, major: int32)`, `codec_cbor_break(b)` | indefinite-length item (major 2 to 5) and its end |
| `codec_cbor_bool(b, v: bool)`, `codec_cbor_null(b)`, `codec_cbor_undefined(b)` | simple values |
| `codec_cbor_simple(b, v: int32)` | simple value 0..19 or 32..255 |
| `codec_cbor_float(b, f: float64)` | the shortest of half, single and double that keeps the value |
| `codec_cbor_float32(b, f: float32)`, `codec_cbor_float64(b, f: float64)` | a fixed width |

## Reading

| Signature | Does |
|---|---|
| `codec_cbor_read(r: CodecReader*, v: CodecCborValue*) -> bool` | reads one item head; false at the end or on an error |
| `codec_cbor_read_int(r) -> int64`, `_uint(r) -> uint64`, `_float(r) -> float64`, `_bool(r) -> bool` | typed reads |
| `codec_cbor_read_bytes(r) -> string`, `_text(r) -> string` | definite-length strings, as views into the input |
| `codec_cbor_read_array(r) -> int64`, `_map(r) -> int64` | item or pair count |
| `codec_cbor_skip(r, max_depth: int32) -> bool` | skips one item |
| `codec_cbor_check(data: uint8*, n: int64, max_depth: int32) -> int32` | `CODEC_OK` when data is exactly one well-formed item |
| `codec_cbor_half(h: uint16) -> float64` | converts half-precision bits |

Arrays and maps give a count, or -1 when indefinite, closed by a `BREAK` item.
A tag gives its number in `u` and the tagged item comes next. Text is checked
as UTF-8. A typed read of another kind fails with `CODEC_ERR_TYPE`. Nesting,
tags included, stops at `CODEC_CBOR_DEPTH` (512).
