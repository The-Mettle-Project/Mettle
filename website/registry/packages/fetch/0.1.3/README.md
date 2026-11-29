# fetch

An HTTP/1.1 client for Mettle on top of `std/http`: connection reuse, redirects, cookies, gzip and deflate, and https through [mtls](https://github.com/Lex-Dellimere/Mtls).

## Install

fetch depends on mtls and [Press](https://github.com/Lex-Dellimere/Press), which sit next to it as path dependencies. In your `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("fetch", "../fetch");
}
```

## Example

```mettle
import "fetch/fetch";
import "std/arena";
import "std/io";

fn main() -> int32 {
  var arena: Arena* = arena_init(0);
  var jar: FetchCookieJar;
  fetch_cookie_jar_init(&jar);

  var c: FetchClient;
  fetch_client_init(&c);
  c.jar = &jar;

  match (fetch_client_get(&c, arena, "https://example.org/")) {
    case Ok(r): { println("{r->status} {r->body}"); }
    case Err(e): { println("failed: {e}"); }
  }

  fetch_client_free(&c);
  fetch_cookie_jar_free(&jar);
  arena_free(arena);
  return 0;
}
```

## Documentation

- [Client](docs/client.md)
- [Cookie jar](docs/cookies.md)

## License

Apache-2.0. See [LICENSE](LICENSE).
