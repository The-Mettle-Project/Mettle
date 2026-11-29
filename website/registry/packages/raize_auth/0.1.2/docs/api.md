# raize_auth API

Exported functions by module. Import a module as `import "raize_auth/<module>";`.

## config

- `ra_config_defaults(c: RaConfig*)` Fills a config with the defaults: Argon2id INTERACTIVE, lock after 5 wrong passwords within 15 minutes, for 15 minutes.
- `ra_auth_init(a: RaAuth*, cfg: RaConfig*, stores: RaStores*) -> int32` Sets up a RaAuth over the app's stores.

## login

- `ra_login(a: RaAuth*, login: string, pw: string, now: int64, owner: int64*) -> int32` Signs a user in with a login and password.
- `ra_set_password(a: RaAuth*, owner: int64, pw: string) -> int32` Sets a user's password (sign-up, change, or reset): checks the policy, hashes at cfg.pw_preset and stores the hash.
- `ra_lockout_clear(a: RaAuth*, login: string) -> int32` Clears a login's lockout (an admin unlock, or after a password reset).

## password

- `ra_password_ok(pw: string) -> bool` Checks a password against the length policy (no composition rules).
- `ra_password_hash(out: CrPwHash*, pw: string, preset: int32) -> int32` Hashes a password for storage: Argon2id, random salt, self-describing text.
- `ra_password_verify(h: CrPwHash*, pw: string) -> bool` Verifies a password against a stored hash, in constant time.
- `ra_password_needs_rehash(h: CrPwHash*, preset: int32) -> bool` Says whether a stored hash is weaker than a preset and should be replaced (call after a successful verify, then hash the password again).
- `ra_password_text(h: CrPwHash*) -> string` Views a hash as the text to store (an "$argon2id$..." string).
- `ra_password_from_text(out: CrPwHash*, text: string) -> int32` Loads a stored hash text.

## status

- `ra_status_text(code: int32) -> string` Names a status in a few words, for logs and error messages.

## store

- `ra_store_cred_complete(s: RaCredStore*) -> bool` Says whether a credential store has both functions set.
- `ra_store_ctr_complete(s: RaCounterStore*) -> bool` Says whether a counter store has all four functions set.
- `ra_store_tok_complete(s: RaTokenStore*) -> bool` Says whether a token store has all five functions set.
- `ra_token_scope(t: RaToken*) -> string` Views a token's scope as a string.
- `ra_token_set_scope(t: RaToken*, scope: string) -> int32` Sets a token's scope.
- `ra_token_label(t: RaToken*) -> string` Views a token's label as a string.
- `ra_token_set_label(t: RaToken*, label: string) -> int32` Sets a token's label.
- `ra_store_cred_get(s: RaCredStore*, login: string, out: RaCredential*) -> int32` Reads a user's credential by login.
- `ra_store_cred_set_hash(s: RaCredStore*, owner: int64, h: CrPwHash*) -> int32` Replaces a user's password hash (after sign-up, a password change, or a rehash at a higher cost).
- `ra_store_ctr_get(s: RaCounterStore*, key: uint8*, out: RaCounter*) -> int32` Fetches a lockout counter by key.
- `ra_store_ctr_put(s: RaCounterStore*, c: RaCounter*) -> int32` Stores (inserts or replaces by key) a lockout counter.
- `ra_store_ctr_del(s: RaCounterStore*, key: uint8*) -> int32` Deletes a lockout counter by key.
- `ra_store_ctr_prune(s: RaCounterStore*, now: int64, before: int64) -> int32` Removes unlocked counters whose window began before `before`.
- `ra_store_tok_put(s: RaTokenStore*, t: RaToken*) -> int32` Stores (inserts or replaces by key) a token.
- `ra_store_tok_get(s: RaTokenStore*, key: uint8*, out: RaToken*) -> int32` Fetches a token by key.
- `ra_store_tok_del(s: RaTokenStore*, key: uint8*) -> int32` Deletes a token by key.
- `ra_store_tok_list(s: RaTokenStore*, owner: int64, skip: int64, out: RaToken*, cap: int32) -> int32` Lists one owner's tokens, a page at a time.
- `ra_store_tok_prune(s: RaTokenStore*, now: int64) -> int32` Removes revoked and expired tokens.
