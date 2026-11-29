# Protocol Buffers and gRPC

Specs: [encoding](https://protobuf.dev/programming-guides/encoding/),
[proto3](https://protobuf.dev/reference/protobuf/proto3-spec/),
[proto2](https://protobuf.dev/reference/protobuf/proto2-spec/),
[gRPC over HTTP/2](https://github.com/grpc/grpc/blob/master/doc/PROTOCOL-HTTP2.md).

## codec_protoc

```text
codec_protoc [-I DIR]... [--out DIR] [--prefix NAME] [--runtime PATH] FILE.proto...
```

FILE names are import paths found in the `-I` directories (default `.`); every
imported file is generated too. `a/b.proto` becomes `OUT/a/b_pb.mettle`.
`--prefix` goes in front of every type name. `--runtime` is the import prefix
for Codec (default `codec`).

Build it from a clone with `mbuild build -r codec_protoc` (the binary lands in
`build/linux/release/`), then call it from an `mbuild gen` command in your
project and generate before the first build.

```mettle
fn cmd_gen(a: MbArgs*) -> int32 {
  var protoc: string = "../codec/build/linux/release/codec_protoc";
  return mb_sh(protoc + " -I proto --out src/gen service.proto");
}
```

Then `import "gen/service_pb";`.

Supported: proto2 and proto3 messages, enums, all scalar types, `repeated`
(packed and unpacked both accepted), `map`, `oneof`, `optional`, `required`,
`default`, `packed`, groups, `reserved`, `extensions` ranges, `import`
(`public` and `weak` too) and services with streaming methods. `extend` blocks
are ignored and editions files are refused. JSON and text format are not
supported.

## Generated code

For `message Person`:

| Name | Does |
|---|---|
| `struct Person` | one field per proto field, `has_x` flags for fields with presence, `x_case` per oneof, `_unknown` for unknown fields |
| `Person_FIELD_x` | field number of `x` |
| `Person_encode(m, w)` | appends `m` to a `CodecRev` |
| `Person_serialize(m, w) -> string` | empties `w`, encodes, returns the bytes as a view into `w` |
| `Person_decode(m, data) -> int32` | merges `data` into `m`; `CODEC_OK` or an error code |
| `Person_read(m, r, depth, group)` | the same from a `CodecReader`, used for nesting |
| `Person_check(m) -> bool` | every proto2 `required` field is set |
| `Person_init(m)` | zeroes `m`, then sets proto2 defaults |
| `Person_free(m)` | frees what decoding allocated |

An enum `Color` gets a constant per value (`Color_RED`), `Color_valid(v)` and
`Color_name(v)`.

| proto | Mettle |
|---|---|
| `double`, `float` | `float64`, `float32` |
| `int32`, `sint32`, `sfixed32`, enum | `int32` |
| `int64`, `sint64`, `sfixed64` | `int64` |
| `uint32`, `fixed32` | `uint32` |
| `uint64`, `fixed64` | `uint64` |
| `bool` | `bool` |
| `string`, `bytes` | `string` |
| message | `T*`, 0 when absent |
| `repeated T` | `CodecList<T>` (messages by value) |
| `map<K, V>` | `CodecList<Msg_FieldEntry>` with `key` and `value` |

Nested names are joined with `_` (`Person_PhoneNumber`); a field named like a
Mettle keyword gets a trailing `_`.

Decoded strings and bytes point into the input, so keep it alive while the
message is in use. A repeated map key keeps the last value. proto3 strings must
be valid UTF-8; proto2 strings are not checked. A proto2 enum value that is
unknown stays as an unknown field, and is dropped from a packed field.
Unknown fields are written back unchanged.

```mettle
var w: CodecRev;
codec_rev_init(&w, 256);
var bytes: string = Person_serialize(&p, &w);
var back: Person;
if (Person_decode(&back, bytes) != CODEC_OK) { ... }
Person_free(&back);
```

## gRPC

For `rpc SayHello (HelloRequest) returns (HelloReply)` in `service Greeter`:

| Name | Side |
|---|---|
| `Greeter_SayHello_PATH` | `"/pkg.Greeter/SayHello"` |
| `Greeter_SayHello_frame_request(req, w) -> string` | client: 5-byte prefix and message |
| `Greeter_SayHello_read_response(msg, out) -> int32` | client: decodes an `H2GrpcMessage` |
| `Greeter_SayHello_read_request(msg, req) -> int32` | server |
| `Greeter_SayHello_frame_response(resp, w) -> string` | server |

`H2GrpcMessage` and `h2_grpc_read` come from `std/http2`. Compressed messages
fail with `CODEC_ERR_INVALID`. Frame each message of a stream on its own,
because `CodecRev` grows toward the front.

## Wire helpers

`codec/proto/wire` holds what generated code calls: `codec_pb_put_*` for each
type, `codec_pb_put_len(w, field, mark)` to close a length-delimited field,
`codec_pb_read_tag`, `codec_pb_read_sub`, `codec_pb_read_bytes`,
`codec_pb_skip` and `codec_pb_keep_unknown`.

Nesting stops at `CODEC_PB_DEPTH` (100) with `CODEC_ERR_DEPTH`.
