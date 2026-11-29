# MessagePack

Spec: <https://github.com/msgpack/msgpack/blob/master/spec.md>

## Writing

Each call appends to a `CodecBuf` in the smallest form the spec allows.

| Signature | Writes |
|---|---|
| `codec_mp_nil(b: CodecBuf*)` | nil |
| `codec_mp_bool(b, v: bool)` | bool |
| `codec_mp_uint(b, v: uint64)` | non-negative integer |
| `codec_mp_int(b, v: int64)` | signed integer; non-negative values use the unsigned forms |
| `codec_mp_float32(b, v: float32)` | float32 |
| `codec_mp_float64(b, v: float64)` | float64 |
| `codec_mp_str(b, s: string)` | string |
| `codec_mp_str_head(b, n: int64)` | string header; write n bytes next |
| `codec_mp_bin(b, data: uint8*, n: int64)` | binary |
| `codec_mp_bin_head(b, n: int64)` | binary header; write n bytes next |
| `codec_mp_array(b, n: int64)` | array header; write n items next |
| `codec_mp_map(b, n: int64)` | map header; write n key and value pairs next |
| `codec_mp_ext(b, ext_type: int32, data: uint8*, n: int64)` | extension |
| `codec_mp_ext_head(b, ext_type: int32, n: int64)` | extension header; write n bytes next |
| `codec_mp_timestamp(b, sec: int64, nsec: int64)` | timestamp (type -1) in the 4, 8 or 12 byte form |

## Reading

Reads come from a `CodecReader`. Strings, binary and extension data are views
into the input. After the first error every read returns zero; check `r->err`
once at the end.

| Signature | Does |
|---|---|
| `codec_mp_read(r: CodecReader*, v: CodecMpValue*) -> bool` | reads any value; false at the end or on an error |
| `codec_mp_peek(r) -> int32` | kind of the next value, 0 at the end |
| `codec_mp_read_nil(r) -> bool` | reads nil if it is next |
| `codec_mp_read_bool(r) -> bool` | bool |
| `codec_mp_read_int(r) -> int64` | integer |
| `codec_mp_read_uint(r) -> uint64` | unsigned integer |
| `codec_mp_read_float(r) -> float64` | float32, float64 or integer |
| `codec_mp_read_str(r) -> string` | string, not checked for UTF-8 (see `codec_utf8_valid_string`) |
| `codec_mp_read_bin(r) -> string` | binary |
| `codec_mp_read_array(r) -> int64` | item count |
| `codec_mp_read_map(r) -> int64` | pair count |
| `codec_mp_read_ext(r, ext_type: int32*) -> string` | extension data |
| `codec_mp_read_timestamp(r, sec: int64*, nsec: int64*) -> bool` | timestamp |
| `codec_mp_timestamp_of(data: string, sec: int64*, nsec: int64*) -> bool` | decodes timestamp extension data |
| `codec_mp_skip(r, max_depth: int32) -> bool` | skips one value; `CODEC_ERR_DEPTH` past max_depth |
| `codec_mp_check(data: uint8*, n: int64, max_depth: int32) -> int32` | `CODEC_OK` when data is one well-formed value |

A typed read of another kind fails with `CODEC_ERR_TYPE`. An array or map that
claims more items than bytes left fails with `CODEC_ERR_LIMIT`. `max_depth` is
at most `CODEC_MP_DEPTH` (512).
