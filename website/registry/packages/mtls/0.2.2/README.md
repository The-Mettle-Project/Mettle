# mtls

TLS 1.3 and TLS 1.2 client and server for Mettle, written in pure Mettle, with X.509 validation, mutual TLS, ALPN, session resumption and blocking, thread-shared and non-blocking I/O. Crypto comes from [cryptex](https://github.com/Lex-Dellimere/Cryptex).

## Install

Check out cryptex next to mtls, then in your `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("mtls", "../mtls");
}
```

## Example

```mettle
import "std/io";
import "mtls/mtls";

fn main() -> int32 {
  var roots: MtlsRoots;
  mtls_roots_init(&roots);
  mtls_roots_load_system(&roots);
  var cfg: MtlsConfig;
  mtls_config_init(&cfg);
  cfg.roots = &roots;
  mtls_config_add_alpn(&cfg, "http/1.1");

  var s: MtlsStream;
  var rc: int32 = mtls_dial(&s, "www.example.org", 443, &cfg, 10000);
  if (rc != MTLS_OK) {
    println("connect failed: {mtls_err_text(rc)}");
    return 1;
  }
  mtls_stream_write_str(&s, "GET / HTTP/1.1\r\nHost: www.example.org\r\nConnection: close\r\n\r\n");
  var buf: uint8[4096];
  var n: int64 = mtls_stream_read(&s, &buf[0], 4096);
  print(str_from_bytes((cstring)&buf[0], n));
  mtls_stream_close(&s);
  mtls_roots_free(&roots);
  return 0;
}
```

More programs are in [examples/](examples).

## Documentation

- [API reference](docs/API.md)
- [Non-blocking use with alph](docs/nonblocking.md)
- [Standards](docs/references.md)

## License

Apache License 2.0. See [LICENSE](LICENSE).
