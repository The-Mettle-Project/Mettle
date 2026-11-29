# Press API

```mettle
import "press/press";
```

Every function that can fail returns an `int32`: `PRESS_OK` (0) or a negative
`PRESS_E_*` code. Bad input gives a code and never a crash.

## Status codes

| Code | Meaning |
|---|---|
| `PRESS_E_ARG` | bad argument |
| `PRESS_E_DATA` | input is not valid for the format |
| `PRESS_E_TRUNC` | input ended early |
| `PRESS_E_CHECK` | checksum mismatch |
| `PRESS_E_LIMIT` | output would pass the buffer limit |
| `PRESS_E_MEM` | out of memory |
| `PRESS_E_UNSUPPORTED` | dictionaries |
| `PRESS_E_STATE` | stream calls in the wrong order |

`press_error_text(rc: int32) -> string` returns a short message.

## PressBuf

A growable byte buffer with fields `data`, `len`, `cap` and `limit`. A zeroed
`var b: PressBuf;` is empty with no limit. Functions append to it; a failed
call removes the bytes it appended.

- `press_buf_limit(b: PressBuf*, limit: int64)`: refuse to grow past `limit` bytes (0 for no limit).
- `press_buf_clear(b: PressBuf*)`: empty it and keep the memory.
- `press_buf_free(b: PressBuf*)`: free the memory.
- `press_buf_reserve(b: PressBuf*, extra: int64) -> int32`: make room for `extra` more bytes.
- `press_buf_append(b: PressBuf*, p: uint8*, n: int64) -> int32`: append `n` bytes.
- `press_buf_push(b: PressBuf*, v: uint8) -> int32`: append one byte.

## One shot

DEFLATE, zlib and gzip take levels 0 to 9, or -1 for 6. Zstandard takes 1 to
22 (0 means 3, negative means 1). LZ4 takes 1 to 12.

- `press_deflate_compress(src: uint8*, n: int64, level: int32, out: PressBuf*) -> int32`
- `press_deflate_decompress(src: uint8*, n: int64, out: PressBuf*) -> int32`
- `press_zlib_compress(src: uint8*, n: int64, level: int32, out: PressBuf*) -> int32`
- `press_zlib_decompress(src: uint8*, n: int64, out: PressBuf*) -> int32`
- `press_gzip_compress(src: uint8*, n: int64, level: int32, out: PressBuf*) -> int32`
- `press_gzip_decompress(src: uint8*, n: int64, out: PressBuf*) -> int32`: reads every member.
- `press_zstd_compress(src: uint8*, n: int64, level: int32, out: PressBuf*) -> int32`
- `press_zstd_decompress(src: uint8*, n: int64, out: PressBuf*) -> int32`: reads every frame; windows above 128 MiB give `PRESS_E_LIMIT`.
- `press_zstd_decompress_ex(src: uint8*, n: int64, out: PressBuf*, window_max: int64) -> int32`: sets the window limit.
- `press_lz4_compress(src: uint8*, n: int64, level: int32, out: PressBuf*) -> int32`
- `press_lz4_decompress(src: uint8*, n: int64, out: PressBuf*) -> int32`: reads every frame.
- `press_lz4_block_compress(src: uint8*, n: int64, level: int32, out: PressBuf*) -> int32`: raw block, no header.
- `press_lz4_block_decompress(src: uint8*, n: int64, out: PressBuf*, max_out: int64) -> int32`: at most `max_out` bytes.
- `press_lz4_block_bound(n: int64) -> int64`: largest compressed block for `n` input bytes.

## Streaming

Each encoder and decoder takes input in pieces of any size and appends output
to `out`. `_finish` on a decoder returns `PRESS_E_TRUNC` when the input ended
inside a stream.

- `press_deflate_enc_init(e: PressDeflateEnc*, format: int32, level: int32) -> int32`: `format` is `PRESS_FMT_RAW`, `PRESS_FMT_ZLIB` or `PRESS_FMT_GZIP`.
- `press_deflate_enc_feed(e: PressDeflateEnc*, p: uint8*, n: int64, out: PressBuf*) -> int32`
- `press_deflate_enc_flush(e: PressDeflateEnc*, out: PressBuf*) -> int32`: make everything fed so far decodable.
- `press_deflate_enc_finish(e: PressDeflateEnc*, out: PressBuf*) -> int32`
- `press_deflate_enc_free(e: PressDeflateEnc*)`
- `press_deflate_dec_init(d: PressDeflateDec*, format: int32) -> int32`: `PRESS_FMT_AUTO` also accepts zlib or gzip.
- `press_deflate_dec_feed(d: PressDeflateDec*, p: uint8*, n: int64, out: PressBuf*) -> int32`
- `press_deflate_dec_finish(d: PressDeflateDec*) -> int32`
- `press_deflate_dec_free(d: PressDeflateDec*)`
- `press_zstd_enc_init(z: PressZstdEnc*, level: int32) -> int32`
- `press_zstd_enc_feed(z: PressZstdEnc*, p: uint8*, n: int64, out: PressBuf*) -> int32`
- `press_zstd_enc_finish(z: PressZstdEnc*, out: PressBuf*) -> int32`
- `press_zstd_enc_free(z: PressZstdEnc*)`
- `press_zstd_dec_init(z: PressZstdDec*) -> int32`
- `press_zstd_dec_feed(z: PressZstdDec*, p: uint8*, n: int64, out: PressBuf*) -> int32`
- `press_zstd_dec_finish(z: PressZstdDec*) -> int32`
- `press_zstd_dec_free(z: PressZstdDec*)`
- `press_lz4_enc_init(e: PressLz4Enc*, level: int32) -> int32`
- `press_lz4_enc_feed(e: PressLz4Enc*, p: uint8*, n: int64, out: PressBuf*) -> int32`
- `press_lz4_enc_finish(e: PressLz4Enc*, out: PressBuf*) -> int32`
- `press_lz4_enc_free(e: PressLz4Enc*)`
- `press_lz4_dec_init(d: PressLz4Dec*) -> int32`
- `press_lz4_dec_feed(d: PressLz4Dec*, p: uint8*, n: int64, out: PressBuf*) -> int32`
- `press_lz4_dec_finish(d: PressLz4Dec*) -> int32`
- `press_lz4_dec_free(d: PressLz4Dec*)`

## Checksums

- `press_crc32(crc: uint32, p: uint8*, n: int64) -> uint32`: start with 0, pass the result back to continue.
- `press_adler32(adler: uint32, p: uint8*, n: int64) -> uint32`: start with 1.
- `press_xxh32(p: uint8*, n: int64, seed: uint32) -> uint32`
- `press_xxh64(p: uint8*, n: int64, seed: uint64) -> uint64`
- `press_xxh32_init(s: PressXxh32*, seed: uint32)`, `press_xxh32_update(s: PressXxh32*, p: uint8*, n: int64)`, `press_xxh32_digest(s: PressXxh32*) -> uint32`
- `press_xxh64_init(s: PressXxh64*, seed: uint64)`, `press_xxh64_update(s: PressXxh64*, p: uint8*, n: int64)`, `press_xxh64_digest(s: PressXxh64*) -> uint64`
