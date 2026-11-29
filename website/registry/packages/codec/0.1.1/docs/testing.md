# Testing

`mbuild test` runs every test program in debug and `mbuild test -r` in release.
`mbuild gen` rebuilds the generated code in `tests/gen` and the example.

## Protobuf conformance

`mbuild conformance` runs Google's conformance suite against
`tests/conformance/testee.mettle`. It needs a protobuf source tree with the
runner built; `PROTOBUF_DIR` names it (default `~/.cache/codec-conformance`).

```bash
mkdir -p ~/.cache/codec-conformance && cd ~/.cache/codec-conformance
git clone --depth 1 --branch v29.3 --recurse-submodules --shallow-submodules https://github.com/protocolbuffers/protobuf.git src
cmake -S src -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -Dprotobuf_BUILD_CONFORMANCE=ON -Dprotobuf_BUILD_TESTS=OFF -Dprotobuf_INSTALL=OFF
ninja -C build conformance_test_runner protoc
```

With protobuf 29.3, debug and release:

```text
CONFORMANCE SUITE PASSED: 1368 successes, 1307 skipped, 0 expected failures, 0 unexpected failures.
```

The skipped tests use JSON or text format.

## Fuzzing

`tests/fuzz_test.mettle` runs 3,000 rounds per decoder under `mbuild test`;
`mbuild fuzz N` runs N rounds in release. `tools/float_check.py` sends a
million random floats through `floatdump` and reads each result back.

## Speed

`mbuild build -r && build/linux/release/codec_bench`, on one x86-64 Linux core
with mettle v0.18.0:

| Test | Codec | Reference |
|---|---|---|
| protobuf encode, 199-byte message | 1535 MB/s, 123 ns | C++ protobuf 29.3, `-O2`: 1340 MB/s, 142 ns |
| protobuf decode, same message | 1084 MB/s, 174 ns | C++ protobuf 29.3, `-O2`: 843 MB/s, 225 ns |
| MessagePack encode, 89-byte struct | 945 MB/s, 89 ns | Python msgpack: 394 ns |
| MessagePack decode, same struct | 846 MB/s, 100 ns | Python msgpack: 386 ns |
| JSON write, 114-byte object | 482 MB/s, 225 ns | Python json: 1851 ns |
| JSON float64 | 103 ns per value | |
| JSON string escaping, 1 MiB | 1675 MB/s | |

`tools/cpp_bench.cc` builds against `libprotobuf.a` from the tree above, and
`tools/bench_ref.py` gives the Python numbers.
