# grpc

gRPC clients and servers for Mettle, in pure Mettle: unary and streaming calls, generated stubs, deadlines, metadata, compression, retries, health and reflection services, and TLS through [mtls](https://github.com/Lex-Dellimere/mtls).

## Install

In your `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("grpc", "../grpc");
  mb_dep_path("codec", "../codec");
  mb_dep_path("press", "../press");
  mb_dep_path("mtls", "../mtls");
  mb_dep_path("cryptex", "../cryptex");
}
```

Generate stubs from a `.proto` file with `grpc_gen`:

```bash
mbuild build grpc_gen
build/linux/debug/grpc_gen -I proto --out src/gen helloworld.proto
```

## Example

A server and a client in one process, over the in-memory transport. [examples/greeter](examples/greeter) also shows streaming.

```mettle
import "std/io";
import "std/mem";
import "grpc/grpc";
import "gen/helloworld_grpc";

fn say_hello(u: rawptr, c: GrpcCall*, req: HelloRequest*, resp: HelloReply*) -> GrpcStatus {
  resp->message = "Hello " + req->name;
  return grpc_status(GRPC_OK, "");
}

fn run_server(u: rawptr) {
  grpc_server_conn_poll((GrpcServerConn*)u);
}

fn main() -> int32 {
  var h: Greeter_Handlers;
  h.SayHello = &say_hello;
  var sopts: GrpcServerOptions;
  var srv: GrpcServer;
  grpc_server_init(&srv, &sopts);
  Greeter_register(&srv, &h);

  var pipe: GrpcMemPipe;
  grpc_mem_pipe_init(&pipe);
  var conn: GrpcServerConn;
  grpc_server_conn_init(&conn, &srv, grpc_mem_transport(&pipe.server));
  pipe.client.idle = &run_server;
  pipe.client.idle_user = (rawptr)&conn;

  var copts: GrpcChannelOptions;
  var ch: GrpcChannel;
  grpc_channel_init(&ch, grpc_mem_transport(&pipe.client), &copts);
  var o: GrpcCallOptions = grpc_call_options();
  o.timeout_ns = 1000000000;

  var req: HelloRequest;
  HelloRequest_init(&req);
  req.name = "world";
  var resp: HelloReply;
  HelloReply_init(&resp);
  var buf: GrpcBytes;
  var st: GrpcStatus = Greeter_SayHello(&ch, &req, &resp, &buf, &o);
  if (st.code != GRPC_OK) { return 1; }
  println(resp.message);
  free(buf.data);

  grpc_channel_close(&ch);
  grpc_server_conn_free(&conn);
  grpc_mem_pipe_free(&pipe);
  grpc_server_free(&srv);
  return 0;
}
```

## Documentation

- [API](docs/api.md)
- [Generated code](docs/codegen.md)
- [Standards](docs/references.md)
- [Interop](docs/interop.md)

## License

Apache-2.0. See [LICENSE](LICENSE). The files in `proto/` come from grpc/grpc-proto and googleapis (Apache-2.0) and protocolbuffers/protobuf (BSD-3-Clause); their own headers say so.
