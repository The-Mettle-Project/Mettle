# ses

The session core of RaizeSession: opaque hashed tokens, idle and absolute expiry, rotation, data, CSRF, flash messages, signed values and cookie strings over a `SesStore` that you supply. It uses plain strings, bytes and structs, so it works without raize, and takes all cryptography from the crypto library (`../cryptex`).

Add it in `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("raize_session", "../raize_web/libs/session");
}
```

```mettle
// my_store_bind, load_secret and unix_now are yours.
import "std/io";
import "raize_session/ses/session";

fn main() -> int32 {
  var st: SesStore;
  my_store_bind(&st);
  var cfg: SesConfig;
  ses_config_defaults(&cfg);
  load_secret(&cfg.key.b[0], 32);
  var m: SesManager;
  if (ses_init(&m, &cfg, &st) != SES_OK) { return 1; }
  defer ses_close(&m);

  var now: int64 = unix_now();
  var tok: SesToken;
  var s: SesSession;
  if (ses_create(&m, "user-42", now, &tok, &s) != SES_OK) { return 1; }
  var again: SesSession;
  if (ses_lookup(&m, ses_token_str(&tok), now + 5, &again) == SES_OK) {
    println("signed in as " + ses_subject(&again));
  }
  ses_token_wipe(&tok);
  return 0;
}
```

The API reference is [../docs/api.md](../docs/api.md).

## SesStore contract

- Keys are the SHA-256 of the token; the token never reaches the store.
- Inputs are borrowed for the call; copy what you keep. `get` copies a whole `SesRecord` into `*out`.
- Return `SES_OK`, `SES_E_NOT_FOUND` (get or del of a missing hash), `SES_E_LIMIT` (full), `SES_E_STORE` (backend failure), or a count of 0 or more from `del_subject` and `prune`.
- One call at a time per session. A store shared with other threads must lock inside each function.
- Rotation is `put(new)` then `del(old)`, with `del(new)` if that fails.

`tests/teststore.mettle` is a complete store for tests.
