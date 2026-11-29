# erasure API

```mettle
import "erasure/erasure";
```

Every function that can fail returns an `int32` status: `ERASURE_OK` (0) or a negative code.

| Code | Meaning |
|---|---|
| `ERASURE_E_ARG` | bad argument: null pointer, bad count or size |
| `ERASURE_E_SHARDS` | fewer than k shards present |
| `ERASURE_E_VERIFY` | parity does not match the data |
| `ERASURE_E_MEM` | out of memory |
| `ERASURE_E_IO` | a stream read or write callback failed |
| `ERASURE_E_SIZE` | stream shards of different lengths, or a short input |

`erasure_error_text(rc: int32) -> string` gives the message for a code.

A shard set is `uint8**` with k + m pointers, data shards first. Every pointer must be valid, lost shards included, because a rebuild writes into their buffers. `present` is a `bool*` of k + m entries that marks shards holding good data.

## Reed-Solomon over GF(2^8)

At most 256 shards in total. A codec is not safe to share between threads while it rebuilds; encode and verify only read it.

| Function | Description |
|---|---|
| `erasure_rs_new(c: ErasureRS*, k: int32, m: int32) -> int32` | Sets up a codec with the Vandermonde matrix. |
| `erasure_rs_new_with(c, k, m, kind: int32) -> int32` | Same, with `ERASURE_MATRIX_VANDERMONDE` or `ERASURE_MATRIX_CAUCHY`. |
| `erasure_rs_free(c: ErasureRS*)` | Frees the codec. |
| `erasure_rs_encode(c, shards: uint8**, size: int64) -> int32` | Computes the m parity shards. |
| `erasure_rs_encode_range(c, shards, off: int64, n: int64) -> int32` | Encodes bytes `off..off+n` only. |
| `erasure_rs_verify(c, shards, size) -> int32` | Returns `ERASURE_OK` or `ERASURE_E_VERIFY`. |
| `erasure_rs_reconstruct(c, shards, present: bool*, size) -> int32` | Rebuilds every missing shard. |
| `erasure_rs_reconstruct_data(c, shards, present, size) -> int32` | Rebuilds only the missing data shards. |
| `erasure_rs_reconstruct_range(c, shards, present, off, n, data_only: bool) -> int32` | Rebuilds bytes `off..off+n`. |
| `erasure_rs_coef(c, r: int32, j: int32) -> uint8` | Entry of the coding matrix at row r, column j. |
| `erasure_shard_size(len: int64, k: int32) -> int64` | Shard size that holds len bytes over k data shards. |
| `erasure_split(data: uint8*, len, shards, k, size) -> int32` | Copies data into the k data shards, zero padded. |
| `erasure_join(shards, k, size, out: uint8*, len) -> int32` | Copies the first len bytes of the data shards into out. |

## Streaming

For shards larger than memory. `read` and `write` have these types:

```mettle
read:  Fn(int32, uint8*, int64) -> int64   // (shard, buf, max): bytes read, 0 at the end, < 0 on error
write: Fn(int32, uint8*, int64) -> int32   // (shard, buf, n): 0 on success, nonzero on error
```

`chunk` is bytes per shard per step; 0 means `ERASURE_STREAM_CHUNK` (1 MiB). Shard -1 is the whole input or output.

| Function | Description |
|---|---|
| `erasure_rs_stream_split(c, total: int64, read, write, chunk: int64) -> int32` | Splits one input into the k data shards. |
| `erasure_rs_stream_encode(c, read, write, chunk) -> int32` | Reads the data shards, writes the parity shards. |
| `erasure_rs_stream_verify(c, read, chunk) -> int32` | Reads all shards and checks the parity. |
| `erasure_rs_stream_reconstruct(c, present, read, write, chunk, data_only: bool) -> int32` | Reads the present shards, writes the missing ones. |
| `erasure_rs_stream_join(c, total, read, write, chunk) -> int32` | Joins the data shards into one output. |

## Reed-Solomon over GF(2^16)

Up to 65536 shards in total; shard sizes must be even.

| Function | Description |
|---|---|
| `erasure_rs16_new(c: ErasureRS16*, k: int32, m: int32) -> int32` | Sets up a codec. |
| `erasure_rs16_free(c: ErasureRS16*)` | Frees the codec. |
| `erasure_rs16_encode(c, shards, size) -> int32` | Computes the parity shards. |
| `erasure_rs16_verify(c, shards, size) -> int32` | Returns `ERASURE_OK` or `ERASURE_E_VERIFY`. |
| `erasure_rs16_reconstruct(c, shards, present, size) -> int32` | Rebuilds every missing shard. |
| `erasure_rs16_reconstruct_data(c, shards, present, size) -> int32` | Rebuilds only the missing data shards. |
| `erasure_rs16_coef(c, p: int32, j: int32) -> uint16` | Coefficient of data shard j in parity shard p. |

## XOR parity

One parity shard, the XOR of the k data shards. `shards` has k + 1 pointers.

| Function | Description |
|---|---|
| `erasure_xor_encode(shards, k: int32, size: int64) -> int32` | Writes `shards[k]`. |
| `erasure_xor_verify(shards, k, size) -> int32` | Checks `shards[k]`. |
| `erasure_xor_rebuild(shards, k, size, lost: int32) -> int32` | Rebuilds shard `lost` (0..k). |

## Fields, matrices and kernels

Call `erasure_gf8_init()` or `erasure_gf16_init()` before using the field functions directly; codecs do it themselves.

| Function | Description |
|---|---|
| `erasure_gf8_mul(a, b: uint8) -> uint8`, `erasure_gf8_div`, `erasure_gf8_inv(a)`, `erasure_gf8_pow(a, n: int32)` | GF(2^8) arithmetic. Division by 0 and the inverse of 0 give 0. |
| `erasure_gf8_mul_row(c: uint8) -> uint8*` | Row of the multiply table for c: `row[b] = c * b`. |
| `erasure_gf8_mat_mul(a, b, out: uint8*, r, n, c: int32)` | out (r x c) = a (r x n) times b (n x c). |
| `erasure_gf8_mat_invert(m: uint8*, n: int32) -> int32` | Inverts an n x n matrix in place; `ERASURE_E_ARG` if singular. |
| `erasure_gf8_vandermonde(out: uint8*, k, m: int32) -> int32` | Systematic Vandermonde coding matrix, (k + m) x k. |
| `erasure_gf8_cauchy(out: uint8*, k, m: int32)` | Systematic Cauchy coding matrix, (k + m) x k. |
| `erasure_gf8_plan_init(p: ErasureGf8Plan*, coef: uint8*, rows, cols: int32) -> int32` | Sets up a plan for a coefficient matrix (copied). |
| `erasure_gf8_plan_apply(p, srcs: uint8**, dsts: uint8**, off, n: int64)` | Multiplies bytes `off..off+n` of the sources by the matrix with the fastest kernel. An output must not be a source. |
| `erasure_gf8_plan_free(p)` | Frees the plan. |
| `erasure_gf16_mul(a, b: uint16) -> uint16`, `erasure_gf16_inv(a)`, `erasure_gf16_exp(n: int32)` | GF(2^16) arithmetic. |
| `erasure_gf16_tables(c: uint16, lo: uint16*, hi: uint16*)` | Fills lo[256] and hi[256] so that c * x = lo[x & 255] ^ hi[x >> 8]. |
| `erasure_gf16_mul_add(dst, src: uint16*, n: int64, c: uint16, tab: uint16*, set: bool)` | dst ^= c * src, or dst = c * src when `set`; tab holds 512 uint16 of scratch. |
| `erasure_simd_best() -> int32` | Best kernel level: `ERASURE_SIMD_NONE`, `_AVX2`, `_GFNI` or `_AVX512`. Vector kernels exist for x86-64 only. |
| `erasure_simd_level() -> int32` | Level in use. |
| `erasure_simd_set(level: int32) -> int32` | Caps the level and returns the level in use. |
| `erasure_simd_name(level: int32) -> string` | Name of a level. |
