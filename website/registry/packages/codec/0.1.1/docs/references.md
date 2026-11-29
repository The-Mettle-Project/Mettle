# References

| Format | Specification |
|---|---|
| Protocol Buffers | <https://protobuf.dev/programming-guides/encoding/> and the proto2 and proto3 specs at <https://protobuf.dev/reference/protobuf/> |
| gRPC framing | <https://github.com/grpc/grpc/blob/master/doc/PROTOCOL-HTTP2.md> |
| MessagePack | <https://github.com/msgpack/msgpack/blob/master/spec.md> |
| JSON | RFC 8259, <https://www.rfc-editor.org/rfc/rfc8259> |
| CBOR | RFC 8949, <https://www.rfc-editor.org/rfc/rfc8949> |
| UTF-8 | RFC 3629, <https://www.rfc-editor.org/rfc/rfc3629> |

Implementations studied, with no code copied: upb, protobuf-c and protobuf C++
(BSD), msgpack-c (BSL-1.0), rmp, RapidJSON, yyjson and TinyCBOR (MIT), simdjson
(Apache-2.0). The float formatter follows Loitsch, "Printing Floating-Point
Numbers Quickly and Accurately with Integers" (PLDI 2010).

Test data:

- msgpack-test-suite by Yusuke Kawasaki (<https://github.com/kawanet/msgpack-test-suite>, MIT) in `tests/data/msgpack-test-suite/`.
- RFC 8949 Appendix A examples in `tests/data/cbor_vectors.txt`.
