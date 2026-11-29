# uuid

UUIDs and ULIDs for Mettle, following [RFC 9562](https://www.rfc-editor.org/rfc/rfc9562). It makes versions 1, 3, 4, 5, 6, 7 and 8, parses and formats every text form, and depends on [cryptex](https://github.com/Lex-Dellimere/Cryptex) for the MD5 and SHA-1 behind versions 3 and 5.

## Add it

```
mbuild get uuid
```

Then `import "uuid/uuid";`. Until the package registry is live, clone Cryptex next to this repo as `../cryptex`.

## Example

```mettle
import "std/io";
import "std/mem";
import "uuid/uuid";

fn main() -> int32 {
  var id: Uuid = uuid_v7();
  var s: string = uuid_to_string(id);
  println(s);
  free(s.chars);

  match (uuid_parse("urn:uuid:6ba7b810-9dad-11d1-80b4-00c04fd430c8")) {
    case Ok(u): { println("version {uuid_version(u)}"); }
    case Err(e): { println("bad UUID at {e.at}: {e.why}"); }
  }
  return 0;
}
```

## Docs

[API reference](docs/api.md)

## License

Apache License 2.0. See [LICENSE](LICENSE).
