# raize_session API

Exported functions by module. Import a module as `import "raize_session/<module>";`.

## api

- `rz_session_get(ctx: RzContext*, key: string) -> string` A value stored in the request's session.
- `rz_session_put(ctx: RzContext*, key: string, value: string) -> int32` Stores a value in the session, creating the session if the request has none.
- `rz_session_delete(ctx: RzContext*, key: string)` Removes a value from the session (nothing happens when absent).
- `rz_session_rotate(ctx: RzContext*) -> int32` Gives the session a new id (cookie) and a new CSRF token, keeping its values.
- `rz_session_login(ctx: RzContext*, subject: string) -> int32` Signs the session in as a user: sets its subject (the owner id the session library indexes, so ses_revoke_subject can end one user's sessions) and rotates the i
- `rz_session_drop(ctx: RzContext*)` Ends the session (logout): it is revoked in the store and the cookie is cleared.
- `rz_session_id_present(ctx: RzContext*) -> bool` Whether the request carries a live session (from its cookie, or created by this handler).
- `rz_csrf_token(ctx: RzContext*) -> string` The session's CSRF token, for a hidden `_csrf` form field or an X-CSRF-Token header (a `<meta>` tag for scripts).
- `rz_flash_put(ctx: RzContext*, kind: string, msg: string) -> int32` Queues a message for the next request of this session (after a redirect), which reads it once with rz_flash_take.
- `rz_flash_take(ctx: RzContext*, kind: string) -> string` Takes the first message of `kind` this request received (queued by the previous request); a second take of the same kind gives the next one, then "".

## conn

- `rz_conn_session_get(c: RzConn*, key: string) -> string` A session value, read from the cookie the socket's upgrade request carried.

## ses/admin

- `ses_needs_rotation(m: SesManager*, s: SesSession*, now: int64) -> bool` Reports whether the rotation policy asks for a new token: rotate_interval > 0 and at least that many seconds since the last token change.
- `ses_rotate(m: SesManager*, s: SesSession*, now: int64, tok: SesToken*) -> int32` Gives a live session a new token, keeping its subject, data, flash and expiry.
- `ses_revoke(m: SesManager*, s: SesSession*) -> int32` Revokes a live session (logout).
- `ses_revoke_token(m: SesManager*, tok: string) -> int32` Revokes the session behind a token without loading it into a SesSession (logout from a handler that has only the cookie).
- `ses_revoke_subject(m: SesManager*, subject: string) -> int32` Ends every session of a subject (password change, "log out everywhere", account lock).
- `ses_prune(m: SesManager*, now: int64) -> int32` Deletes expired and revoked sessions from the store.

## ses/config

- `ses_config_defaults(c: SesConfig*) -> int32` Fills a config with the safe defaults listed at the top of config.mettle.
- `ses_config_check(c: SesConfig*) -> int32` Checks a config for unsafe or inconsistent values.
- `ses_init(m: SesManager*, c: SesConfig*, st: SesStore*) -> int32` Initializes a manager: checks the config, copies it, checks the store and initializes the crypto library.
- `ses_close(m: SesManager*)` Wipes the manager's copy of the keys and marks it unusable.

## ses/cookie

- `ses_cookie_defaults(o: SesCookieOpts*) -> int32` Fills cookie options with safe defaults: Path=/, host-only, no Max-Age, HttpOnly, Secure, SameSite=Lax.
- `ses_cookie_name_ok(name: string) -> bool` Reports whether a string is a valid cookie name (an RFC 7230 token).
- `ses_cookie_value_ok(value: string) -> bool` Reports whether a string is a valid unquoted cookie value (0 or more cookie-octets).
- `ses_cookie_format(out: uint8*, cap: int64, out_len: int64*, name: string, value: string, o: SesCookieOpts*) -> int32` Formats a Set-Cookie header value (without the "Set-Cookie: " prefix): name=value; Path=..; Domain=..; Max-Age=N; HttpOnly; Secure; SameSite=..
- `ses_cookie_clear(out: uint8*, cap: int64, out_len: int64*, name: string, o: SesCookieOpts*) -> int32` Formats the Set-Cookie value that deletes a cookie: an empty value with Max-Age=0 and the same Path, Domain and flags (a browser only replaces a cookie whose na
- `ses_cookie_find(header: string, name: string, out: string*) -> int32` Finds one cookie in a Cookie request header value (without "Cookie: ").

## ses/csrf

- `ses_csrf_token(s: SesSession*, out: SesToken*) -> int32` Gives a live session's CSRF token, for a hidden form field or an X-CSRF-Token header.
- `ses_csrf_verify(s: SesSession*, presented: string) -> bool` Verifies a presented CSRF value against a live session, in constant time (cr_equal over the decoded 32 bytes).

## ses/data

- `ses_data_get(s: SesSession*, key: string, out: string*) -> int32` Reads a session data value.
- `ses_data_set(s: SesSession*, key: string, value: string) -> int32` Sets (inserts or replaces) a session data value; persisted by the next ses_save / ses_touch.
- `ses_data_del(s: SesSession*, key: string) -> int32` Deletes a session data key; persisted by the next ses_save / ses_touch.
- `ses_data_count(s: SesSession*) -> int32` Counts a session's data entries.
- `ses_flash_add(s: SesSession*, kind: string, text: string) -> int32` Queues a one-shot flash message: it is stored with the session (by the next ses_save / ses_touch) and handed out by the next ses_lookup only.
- `ses_flash_count(s: SesSession*) -> int32` Counts the flash messages this request received (taken by ses_lookup).
- `ses_flash_at(s: SesSession*, i: int32, kind: string*, text: string*) -> int32` Reads the i-th flash message this request received.

## ses/lifecycle

- `ses_record_deadline(m: SesManager*, r: SesRecord*) -> int64` Computes the expires field a record should carry: the earlier of its idle deadline (last_seen + idle_timeout) and its absolute deadline.
- `ses_create(m: SesManager*, subject: string, now: int64, tok: SesToken*, out: SesSession*) -> int32` Creates a session for a subject (on login) and returns its token once.
- `ses_record_expired(m: SesManager*, r: SesRecord*, now: int64) -> bool` Reports whether a record is past its idle or absolute expiry at now.
- `ses_lookup(m: SesManager*, tok: string, now: int64, out: SesSession*) -> int32` Looks up the session for a presented token (on every request).
- `ses_peek(m: SesManager*, tok: string, now: int64, out: SesSession*) -> int32` Looks up the session for a presented token for a read-only view (for example a WebSocket page reading the session's values while the user's next page request st
- `ses_subject(s: SesSession*) -> string` Views a live session's subject (the id given to ses_create).
- `ses_set_subject(m: SesManager*, s: SesSession*, subject: string) -> int32` Changes a live session's subject (the owner id), for a session that was anonymous when created and gains a user at login.
- `ses_is_live(s: SesSession*) -> bool` Reports whether a session handle is live (created or looked up, not revoked since).
- `ses_save(m: SesManager*, s: SesSession*) -> int32` Writes a live session's changes (data, flash, touch) to the store if it has any.
- `ses_touch(m: SesManager*, s: SesSession*, now: int64) -> int32` Records activity: extends the idle expiry to now + idle_timeout (never past the absolute expiry), then saves.
- `ses_max_age(m: SesManager*, s: SesSession*, now: int64) -> int64` Seconds until a live session's absolute expiry: the Max-Age for its cookie (ses_cookie_format).

## ses/sign

- `ses_sign(m: SesManager*, purpose: string, value: string, out: uint8*, cap: int64, out_len: int64*) -> int32` Signs a value: writes "value.SIG" into out.
- `ses_verify(m: SesManager*, purpose: string, signed_value: string, out_value: string*, used_prev: bool*) -> int32` Verifies a signed value in constant time and returns the value part.

## ses/status

- `ses_status_name(code: int32) -> string` Names a status code for logs.

## ses/store

- `ses_store_complete(s: SesStore*) -> bool` Checks that every function pointer of a store is set.
- `ses_store_put(s: SesStore*, r: SesRecord*) -> int32` Stores (inserts or replaces) a record through the vtable.
- `ses_store_get(s: SesStore*, hash: uint8*, out: SesRecord*) -> int32` Fetches a record by token hash through the vtable.
- `ses_store_del(s: SesStore*, hash: uint8*) -> int32` Deletes a record by token hash through the vtable.
- `ses_store_del_subject(s: SesStore*, subject: string) -> int32` Deletes every record of one subject through the vtable.
- `ses_store_prune(s: SesStore*, before: int64) -> int32` Deletes revoked records and records with expires <= before.
- `ses_record_subject(r: SesRecord*) -> string` Views a record's subject.
- `ses_record_data(r: SesRecord*) -> string` Views a record's encoded data map (opaque bytes for the store to keep).
- `ses_record_flash(r: SesRecord*) -> string` Views a record's encoded pending flash messages (opaque bytes).
- `ses_record_set_subject(r: SesRecord*, v: string) -> int32` Copies a subject into a record (for a store's get).
- `ses_record_set_data(r: SesRecord*, v: string) -> int32` Copies encoded data bytes (from ses_record_data) back into a record.
- `ses_record_set_flash(r: SesRecord*, v: string) -> int32` Copies encoded flash bytes (from ses_record_flash) back into a record.

## ses/token

- `ses_token_wipe(t: SesToken*)` Wipes a token (text and length).
- `ses_token_new(nbytes: int64, out: SesToken*, hash: CrSha256*) -> int32` Makes a fresh random token and its storage hash.
- `ses_token_hash(tok: string, hash: CrSha256*) -> int32` Validates a presented token and computes its storage hash.

## ses/types

- `ses_token_str(t: SesToken*) -> string` Views a token's text.

## state

- `rz__ses_global() -> Rz_SesGlobal*` raize_session.
- `rz__ses_publish(g: Rz_SesGlobal*)` raize_session/use.
- `rz__ses_req(ctx: RzContext*) -> Rz_SesReq*` raize_session.
- `rz__ses_ensure(ctx: RzContext*) -> Rz_SesReq*` raize_session.
- `rz__ses_status(rc: int32) -> int32` raize_session.
- `rz__ses_write_cookie(ctx: RzContext*, r: Rz_SesReq*, clear: bool) -> int32` raize_session/use.
- `rz__ses_now() -> int64` raize_session.

## use

- `rz_session_defaults() -> RzSessionConfig` The safe defaults: cookie "rz_session", 30 minutes idle, 8 hours absolute, Secure, SameSite=Lax, no store (set one).
- `rz_use_session(app: RzApp*, cfg: RzSessionConfig) -> int32` Turns on sessions: a middleware step (after the ones declared before it, before guards and handlers) loads the session from the cookie, refuses unsafe methods (
- `rz_csrf_exempt(app: RzApp*, prefix: string)` Skips the CSRF check for every route under `prefix`: for APIs authenticated by a token header (rz_use_bearer_auth), which a browser never sends on its own.
- `rz__mw_session(ctx: RzContext*, next: fn(RzContext*) -> int32) -> int32` raize_session/use (the step rz_use_session installs).
