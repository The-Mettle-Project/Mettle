# Standards

| Area | Source |
|---|---|
| Wire protocol, headers, trailers, framing, timeouts | grpc/grpc doc/PROTOCOL-HTTP2.md |
| Status codes and which ones a library may produce | doc/statuscodes.md |
| Status when the HTTP response is not gRPC | doc/http-grpc-status-mapping.md |
| Compression and encoding negotiation | doc/compression.md |
| Service config JSON | doc/service_config.md, gRFC A2 |
| Retries, hedging, throttling, pushback, transparent retry | gRFC A6 |
| Client keepalive, `too_many_pings` | doc/keepalive.md, gRFC A8 |
| Server connection idle/age, ping enforcement | gRFC A9 |
| Reconnect backoff (1 s, x1.6, jitter 0.2, max 120 s) | doc/connection-backoff.md |
| Health service | doc/health-checking.md, grpc/health/v1/health.proto |
| Reflection service | doc/server-reflection.md, grpc/reflection/v1/reflection.proto |
| Rich errors | google/rpc/status.proto, google/rpc/error_details.proto |
| Protobuf JSON durations | protobuf JSON mapping (google.protobuf.Duration) |
| JSON | RFC 8259 |
| Base64 for `-bin` metadata | RFC 4648 (padded and unpadded accepted, unpadded sent) |
| HTTP/2, HPACK | RFC 9113, RFC 7541, through std/http2 and std/hpack |
