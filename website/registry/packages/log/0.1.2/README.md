# log

Structured logging for [Mettle](https://github.com/Lex-Dellimere/Mettle): levels, key-value fields, `RUST_LOG`-style filters, async sinks, file rotation, JSON, logfmt, syslog and journald.

## Add it

In `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("log", "../log");
}
```

## Example

```mettle
import "log/log";

fn main() -> int32 {
  var lg: LogLogger* = log_logger("app/server");
  log_info(lg, "listening", log_str("addr", "0.0.0.0"), log_int("port", 8080));
  log_shutdown();
  return 0;
}
```

Run with `METTLE_LOG=debug` to set the filter and `METTLE_LOG_FORMAT=json` to change the format.

## API

See [docs/api.md](docs/api.md).

## License

Apache-2.0. See [LICENSE](LICENSE).
