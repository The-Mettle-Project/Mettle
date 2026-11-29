# Interop

`tools/interop` holds the gRPC interop test server and client (doc/interop-test-descriptions.md), on the generated `grpc.testing` stubs.

```bash
mbuild build interop_server interop_client
build/linux/debug/interop_server --port=50051
build/linux/debug/interop_client --server_host=127.0.0.1 --server_port=50051 --test_case=large_unary
```

`--probe=false` skips the first step of the client_compressed cases, for servers that do not check `expect_compressed`.
