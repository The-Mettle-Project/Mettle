# RaizeSession

Sessions for the raize web framework: cookie sessions, rotation, CSRF protection and flash messages. The framework-agnostic core is in [ses/](ses/README.md).

Add it in `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("raize_session", "../raize_web/libs/session");
}
```

```mettle
import "std/io";
import "raize_session/ses/session";

fn main() -> int32 {
  if (ses_cookie_name_ok("sid")) { println("sid is a valid cookie name"); }
  return 0;
}
```

The API reference is [docs/api.md](docs/api.md).

## License

Apache License 2.0. See [LICENSE](LICENSE).
