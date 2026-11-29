# raize_core API

Exported functions by module. Import a module as `import "raize_core/<path>";`, or everything with `import "raize_core/core";`.

## config/config

- `rz_config_set(c: RzConfig*, key: string, value: string) -> int32` The explicit program call.
- `rz_config_set_e(c: RzConfig*, key: string, value: string, e: RzConfigErrors*) -> int32` Like rz_config_set, recording the message (naming the key) in `e` when non-null.
- `rz_config_load_defaults_env(c: RzConfig*, e: RzConfigErrors*) -> int32` Defaults, environment overlay and validation in one call.
- `rz_config_to_opts(c: RzConfig*, opts: RzServerOpts*) -> int32` Fills every field of the server options.

## config/env

- `rz_config_env_test_begin()`
- `rz_config_env_test_set(name: string, value: string)`
- `rz_config_env_test_end()`
- `rz_config_apply(c: RzConfig*, label: string, key: string, value: string, e: RzConfigErrors*) -> int32`
- `rz_config_from_env(c: RzConfig*, e: RzConfigErrors*) -> int32` 0 when every variable present parsed in range, -1 when an error was recorded.
- `rz_config_from_env_code(c: RzConfig*) -> int32` Code-only variant.

## config/types

- `rz_cfg_copy(dst: uint8*, cap: int32, lenp: int32*, s: string) -> bool`
- `rz_cfg_view(buf: uint8*, len: int32) -> string`
- `rz_cfg_parse_digits(s: string, out: int64*) -> bool` Digits only.
- `rz_config_default() -> RzConfig`
- `rz_config_port(c: RzConfig*) -> int32`
- `rz_config_workers(c: RzConfig*) -> int32`
- `rz_config_read_timeout_ms(c: RzConfig*) -> int32`
- `rz_config_keepalive(c: RzConfig*) -> int32`
- `rz_config_max_body(c: RzConfig*) -> int64`
- `rz_config_max_header_bytes(c: RzConfig*) -> int64`
- `rz_config_cache_max_age(c: RzConfig*) -> int32`
- `rz_config_allow_origin(c: RzConfig*) -> string`
- `rz_config_trusted_proxy(c: RzConfig*) -> string`
- `rz_config_env(c: RzConfig*) -> string`
- `rz_config_buf_cap(c: RzConfig*) -> int64` At least max_header_bytes + 8192 so a full request head fits beside slack, clamped to the server's 64 KiB receive buffer.
- `rz_config_freeze(c: RzConfig*) -> int32` Marks the end of startup.
- `rz_config_frozen(c: RzConfig*) -> bool`
- `rz_config_errors_reset(e: RzConfigErrors*)`
- `rz_config_error_count(e: RzConfigErrors*) -> int32`
- `rz_config_error_field(e: RzConfigErrors*, i: int32) -> string`
- `rz_config_error_text(e: RzConfigErrors*, i: int32) -> string`
- `rz_cfg_err_new(e: RzConfigErrors*, field: string) -> int32` 0 added, -1 no list or full.
- `rz_cfg_err_add(e: RzConfigErrors*, i: int32, s: string)`
- `rz_cfg_err_add_int(e: RzConfigErrors*, i: int32, n: int64)`
- `rz_cfg_err_add_quoted(e: RzConfigErrors*, i: int32, s: string)`
- `rz_config_strerror(code: int32) -> string`

## config/validate

- `rz_config_validate(c: RzConfig*, e: RzConfigErrors*) -> int32` Fills the error list with every failure without resetting it, so env and validation errors share one report.
- `rz_config_validate_code(c: RzConfig*) -> int32` First failing code, or RZ_CFG_OK.

## context/arena

- `rz_arena_new() -> RzArena*`
- `rz_arena_alloc(a: RzArena*, n: int64) -> uint8*` Bytes are zeroed before handout so a failed parse never leaves a header list pointing at stack garbage.
- `rz_arena_alloc_zeroed(a: RzArena*, n: int64) -> uint8*`
- `rz_arena_bytes(a: RzArena*, p: uint8*, n: int64) -> string` Copies bytes without a NUL terminator.
- `rz_arena_str(a: RzArena*, s: string) -> string`
- `rz_arena_cstr(a: RzArena*, s: string) -> cstring`
- `rz_arena_reset(a: RzArena*)` Frees every block but the first.
- `rz_arena_free(a: RzArena*)`
- `rz_arena_used(a: RzArena*) -> int64`
- `rz_arena_ok(a: RzArena*) -> bool`

## context/conn

- `rz__conn_from_ctx(ctx: RzContext*) -> RzConn*` Deep-copies what a socket keeps from its upgrade request, after guards ran.
- `rz__conn_set_path(c: RzConn*, path: string)` Records the page path (already normalized).
- `rz__conn_free(c: RzConn*)` Frees a connection copy.
- `rz_conn_cookie(c: RzConn*, name: string) -> string` A cookie sent with the request that opened this socket, "" when absent.
- `rz_conn_user(c: RzConn*) -> rawptr` The user a guard attached with rz_ctx_set_user, or 0.
- `rz_conn_peer(c: RzConn*) -> string` The client address as "a.b.c.d" (rz_ctx_peer rules), "" when unknown.
- `rz_conn_path(c: RzConn*) -> string` The page path a Signal socket was opened for (`?path=` on /signal/websocket), "" for a channel socket.

## context/context

- `rz_ctx_init(ctx: RzContext*, req: RzRequest*, resp: RzResponse*, arena: RzArena*)` Binds a context to a request/response pair.
- `rz_ctx_text(ctx: RzContext*, status: int32, body: string) -> int32`
- `rz_ctx_html(ctx: RzContext*, status: int32, body: string) -> int32`
- `rz_ctx_json(ctx: RzContext*, status: int32, body: string) -> int32`
- `rz_ctx_bytes(ctx: RzContext*, status: int32, ct: string, body: string) -> int32`
- `rz_ctx_empty(ctx: RzContext*, status: int32) -> int32`
- `rz_ctx_redirect(ctx: RzContext*, status: int32, location: string) -> int32`
- `rz_ctx_not_found(ctx: RzContext*) -> int32`
- `rz_ctx_abort(ctx: RzContext*, status: int32) -> int32` Aborting makes the server skip the handler but still write the response built so far.
- `rz_ctx_is_json(ctx: RzContext*) -> bool`
- `rz_ctx_query(ctx: RzContext*, name: string) -> string`
- `rz_ctx_query_int(ctx: RzContext*, name: string, out: int64*) -> bool` Strict int64 parse of a query parameter.
- `rz_ctx_set_user(ctx: RzContext*, user: rawptr)` Attaches a per-request principal (0 clears).
- `rz_ctx_user(ctx: RzContext*) -> rawptr`
- `rz_ctx_header(ctx: RzContext*, name: string) -> string` First matching header, case-insensitive and trimmed.
- `rz_ctx_set_header(ctx: RzContext*, name: string, value: string) -> int32` Sets or replaces a response header, copied into the request arena.
- `rz_ctx_form(ctx: RzContext*, name: string, out: string*) -> bool` Decoded field of a urlencoded form body, "" when absent.

## context/cookie

- `rz_cookie_defaults() -> RzCookie` The safe defaults.
- `rz__cookie_find(header: string, name: string, out: string*) -> bool` Finds a cookie in a Cookie header value, stripping surrounding quotes.
- `rz_ctx_cookie(ctx: RzContext*, name: string) -> string` First cookie of that name (browsers send the most specific path first), "" when absent.
- `rz_ctx_set_cookie(ctx: RzContext*, name: string, value: string, opts: RzCookie) -> int32` One Set-Cookie line per call.
- `rz_ctx_clear_cookie(ctx: RzContext*, name: string) -> int32` Expires a cookie that was set with the default Path=/.

## context/date

- `rz_time_epoch() -> int64`
- `rz_http_date(buf: uint8*, cap: int64, now_secs: int64) -> string` Writes "Sun, 06 Nov 1994 08:49:37 GMT" into buf (29 bytes + NUL).

## context/header

- `rz_char_is_tchar(c: int32) -> bool` tchar from RFC 9110 §5.6.2.
- `rz_header_name_ok(name: string) -> bool`
- `rz_header_value_ok(value: string) -> bool` A field value may not contain CR, LF or NUL.
- `rz_header_trim(value: string) -> string` Trims only SP and HTAB.
- `rz_header_get(items: RzHeader*, count: int32, name: string) -> string`
- `rz_header_has(items: RzHeader*, count: int32, name: string) -> bool`
- `rz_header_count_named(items: RzHeader*, count: int32, name: string) -> int32`
- `rz_header_has_token(value: string, token: string) -> bool` Case-insensitive token match in a comma-separated value.
- `rz_header_pair_ok(name: string, value: string) -> bool`

## context/json

- `rz_json_find(body: string, key: string) -> int64`
- `rz_json_array_at(body: string, index: int32, out: string*) -> bool` Raw bytes of element `index` of a top-level array (a Phoenix channel message).
- `rz_json_has(body: string, key: string) -> bool`
- `rz_json_raw(body: string, key: string) -> string` The value exactly as written, a view into `body`.
- `rz_json_get_raw(body: string, key: string, out: string*) -> bool`
- `rz_json_is_null(body: string, key: string) -> bool`
- `rz_json_unescape(inner: string, arena: RzArena*) -> string` Decodes a JSON string body into the arena.
- `rz_json_get_str(body: string, key: string, out: string*, arena: RzArena*) -> bool`
- `rz_json_get_int(body: string, key: string, out: int64*) -> bool`
- `rz_json_get_bool(body: string, key: string, out: bool*) -> bool`
- `rz_json_escape_into(buf: RzBuf*, s: string)` Escapes `s` into `buf` without the surrounding quotes.

## context/peer

- `rz__ipv4_parse(s: string, out: uint32*) -> bool` Parses a dotted quad into bytes a.b.c.d in memory order.
- `rz__ipv4_format(ip: uint32, arena: RzArena*) -> string` Formats a.b.c.d into the arena.
- `rz__peer_set_trusted(ip: uint32)` Sets the trusted proxy.
- `rz_ctx_peer(ctx: RzContext*) -> string` The client's IPv4 as "a.b.c.d".

## context/query

- `rz_pct_decode(s: string, plus_as_space: bool, arena: RzArena*) -> string` Decoded copy in the arena, or the input view when there is nothing to decode.
- `rz_query_count(q: string) -> int32` Count of non-empty '&' separated fields.
- `rz_query_at(q: string, i: int32, arena: RzArena*, out_name: string*, out_value: string*) -> bool` The i-th name[=value] pair decoded into the arena.
- `rz_query_find(q: string, name: string, arena: RzArena*, out_value: string*) -> bool` Finds a field by name.
- `rz_query_get(q: string, name: string, arena: RzArena*) -> string`
- `rz_path_normalize(raw: string, arena: RzArena*) -> string` Percent-decode then textually normalize.

## context/request

- `rz_request_init(req: RzRequest*, arena: RzArena*) -> bool` Zeroes the request and carves its header and param arrays out of the arena, which must be reset first.
- `rz_request_reset(req: RzRequest*)` Clears parsed state but keeps the arena arrays, for a re-parse after more bytes arrive.
- `rz_req_header(req: RzRequest*, name: string) -> string`
- `rz_req_has_header(req: RzRequest*, name: string) -> bool`
- `rz_req_header_count(req: RzRequest*, name: string) -> int32`
- `rz_req_header_at(req: RzRequest*, i: int32) -> RzHeader`
- `rz_req_verb_is(req: RzRequest*, verb: string) -> bool`
- `rz_req_is_get(req: RzRequest*) -> bool`
- `rz_req_is_post(req: RzRequest*) -> bool`
- `rz_req_is_head(req: RzRequest*) -> bool`
- `rz_req_media_type(req: RzRequest*) -> string` Lowercased media type without parameters.
- `rz_req_is_json(req: RzRequest*) -> bool`
- `rz_req_param_set(req: RzRequest*, name: string, value: string) -> bool`
- `rz_req_param(req: RzRequest*, name: string) -> string`
- `rz_req_param_at(req: RzRequest*, i: int32) -> RzParam`

## context/response

- `rz_response_new() -> RzResponse*`
- `rz_response_free(r: RzResponse*)`
- `rz_response_reset(r: RzResponse*)` Keeps the body allocation so a keep-alive connection allocates nothing per request.
- `rz_resp_header_set(res: RzResponse*, name: string, value: string) -> int32` 0 stored, -1 rejected (bad name, or CR/LF/NUL in the value), -2 full.
- `rz_resp_header_get(res: RzResponse*, name: string) -> string`
- `rz_resp_header_del(res: RzResponse*, name: string) -> bool`
- `rz_resp_set_content_type(res: RzResponse*, ct: string) -> int32`
- `rz_resp_write(res: RzResponse*, s: string)`
- `rz_resp_write_bytes(res: RzResponse*, p: uint8*, n: int64)`
- `rz_resp_write_byte(res: RzResponse*, c: int32)`
- `rz_resp_write_int(res: RzResponse*, n: int64)`
- `rz_resp_body_len(res: RzResponse*) -> int64`
- `rz_resp_set_body(res: RzResponse*, s: string)` Replaces the body with a copy of `s`.
- `rz_resp_text(res: RzResponse*, status: int32, body: string) -> int32`
- `rz_resp_html(res: RzResponse*, status: int32, body: string) -> int32`
- `rz_resp_json(res: RzResponse*, status: int32, body: string) -> int32`
- `rz_resp_bytes(res: RzResponse*, status: int32, ct: string, body: string) -> int32`
- `rz_resp_empty(res: RzResponse*, status: int32) -> int32`
- `rz_resp_redirect(res: RzResponse*, status: int32, location: string) -> int32`
- `rz_status_reason(code: int32) -> string`
- `rz_status_valid(code: int32) -> bool` A code outside 100..599 is a programming error.
- `rz_resp_serialize_head(res: RzResponse*, out: RzBuf*, keepalive: bool, now_secs: int64) -> int64` Appends the status line and header block to `out` and returns the bytes appended.
- `rz_resp_status_bodyless(status: int32) -> bool`

## core/status

- `rz_status_text(code: int32) -> string` Names a status in a few words, as a static string you never free.
- `rz_status_http(code: int32) -> int32` Maps a status to the HTTP status a handler should answer with.

## middleware/auth

- `rz_auth_deny_all(ctx: RzContext*, token: string*, principal: rawptr*) -> int32` The default verifier allows nothing.
- `rz_auth_new() -> RzAuth*`
- `rz_auth_free(a: RzAuth*)`
- `rz_auth_stats(a: RzAuth*) -> RzAuthStats`
- `rz_auth_set_verifier(a: RzAuth*, v: fn(RzContext*, string*, rawptr*) -> int32) -> int32` 0 installed.
- `rz_auth_set_extractor(a: RzAuth*, e: fn(RzRequest*, string*) -> int32) -> int32`
- `rz_auth_set_realm(a: RzAuth*, realm: string) -> int32` The realm goes inside a quoted-string, so it may not contain the quote, the backslash, or a control byte.
- `rz_auth_set_scheme(a: RzAuth*, scheme: string) -> int32`
- `rz_auth_set_challenge(a: RzAuth*, on: bool) -> int32`
- `rz_auth_validate(a: RzAuth*) -> int32` 0 valid.
- `rz_auth_use(a: RzAuth*) -> int32`
- `rz_auth_status(verdict: int32) -> int32` The verifier's answer as a status.
- `rz_auth_challenge(a: RzAuth*, has_token: bool, forbidden: bool, out: uint8*, cap: int64) -> int64` Builds the WWW-Authenticate value into `out` and returns its length.
- `rz_mw_auth(ctx: RzContext*, next: fn(RzContext*) -> int32) -> int32` Allows pass through with ctx->user set.

## middleware/auth_token

- `rz_auth_bearer_token(req: RzRequest*, out: string*) -> int32` Authorization.

## middleware/chain

- `rz_chain_new() -> RzChain*`
- `rz_chain_free(c: RzChain*)` Unpublishes (so a test can mount the next chain) and frees.
- `rz_chain_add(c: RzChain*, name: string, h: fn(RzContext*, fn(RzContext*) -> int32) -> int32) -> int32` 0 added, -1 no chain / no step, -2 full.
- `rz_chain_set_terminal(c: RzChain*, t: fn(RzContext*) -> int32) -> int32` 0 set, -1 null.
- `rz_chain_mount(c: RzChain*) -> int32` Publishes `c` as the process chain.
- `rz_chain_mounted() -> RzChain*`
- `rz_chain_count(c: RzChain*) -> int32`
- `rz_chain_name(c: RzChain*, i: int32) -> string`
- `rz_chain_stats(c: RzChain*) -> RzChainStats`
- `rz_chain_describe(c: RzChain*, out: uint8*, cap: int64) -> int64` Writes "logging,recovery,cors,auth" into `out` and returns the bytes written.
- `rz_chain_status(ctx: RzContext*, st: int32) -> int32` The status a step should report for `st` returned by its continuation.
- `rz_chain_serve(c: RzChain*, ctx: RzContext*) -> int32` Runs the chain from step 0.
- `rz_chain_handler(c: RzChain*) -> fn(RzContext*) -> int32` Mounts `c` and returns the handler for rz_server_set_handler.

## middleware/cors

- `rz_cors_new() -> RzCors*`
- `rz_cors_free(c: RzCors*)`
- `rz_cors_stats(c: RzCors*) -> RzCorsStats`
- `rz_cors_set_origin(c: RzCors*, origin: string) -> int32`
- `rz_cors_set_methods(c: RzCors*, methods: string) -> int32`
- `rz_cors_set_headers(c: RzCors*, headers: string) -> int32`
- `rz_cors_set_max_age(c: RzCors*, seconds: int32) -> int32`
- `rz_cors_set_credentials(c: RzCors*, on: bool) -> int32`
- `rz_cors_add_origin(c: RzCors*, origin: string) -> int32` 0 added, -1 null/empty/CRLF, -2 list full.
- `rz_cors_validate(c: RzCors*) -> int32` 0 valid.
- `rz_cors_use(c: RzCors*) -> int32` Validates and publishes.
- `rz_cors_allow_origin(c: RzCors*, req_origin: string) -> string` The Access-Control-Allow-Origin value, or empty for not allowed.
- `rz_cors_is_preflight(req: RzRequest*) -> bool` An OPTIONS with Access-Control-Request-Method is a preflight.
- `rz_mw_cors(ctx: RzContext*, next: fn(RzContext*) -> int32) -> int32`

## middleware/headers

- `rz_hdr_crlf_ok(v: string) -> bool` False when `v` contains CR, LF or NUL, the bytes that can end a field line or the head.
- `rz_hdr_set(resp: RzResponse*, name: string, value: string) -> int32` Sets or replaces, case-insensitive.
- `rz_hdr_get(resp: RzResponse*, name: string) -> string`
- `rz_hdr_append(resp: RzResponse*, name: string, value: string) -> int32` Adds an entry even when the name exists.
- `rz_hdr_set_default(resp: RzResponse*, name: string, value: string) -> int32` Appends `name.
- `rz_hdr_in_get(req: RzRequest*, name: string) -> string`
- `rz_hdr_in_count(req: RzRequest*, name: string) -> int32`
- `rz_hdr_in_has(req: RzRequest*, name: string) -> bool`
- `rz_hdr_in_token(req: RzRequest*, name: string, token: string) -> bool` Case-insensitive token match in a comma-separated request header.

## middleware/logging

- `rz_log_new() -> RzLog*`
- `rz_log_free(l: RzLog*)`
- `rz_log_use(l: RzLog*) -> int32` Publishes the config this middleware reads.
- `rz_log_stats(l: RzLog*) -> RzLogStats`
- `rz_log_now_us() -> int64` Monotonic microseconds.
- `rz_log_clock_ok() -> bool` True when the process has a monotonic clock.
- `rz_log_format(out: uint8*, cap: int64, ctx: RzContext*, status: int32, bytes: int64, start_us: int64, end_us: int64) -> int64` Writes one access-log line into `out` (no newline) and returns its length.
- `rz_log_recovery(ctx: RzContext*, status: int32, bytes: int64, detail: string) -> int64` The stderr line for a recovered failure.
- `rz_mw_logging(ctx: RzContext*, next: fn(RzContext*) -> int32) -> int32` Times the rest of the chain and writes one line.

## middleware/recover

- `rz_recover_new() -> RzRecover*`
- `rz_recover_free(r: RzRecover*)`
- `rz_recover_use(r: RzRecover*) -> int32`
- `rz_recover_stats(r: RzRecover*) -> RzRecoverStats`
- `rz_recover_fail(ctx: RzContext*, status: int32) -> int32` Replaces the failed handler's status, Content-Type and body with the generic 500.
- `rz_mw_recover(ctx: RzContext*, next: fn(RzContext*) -> int32) -> int32` Passes 1xx to 4xx and aborts through.

## router/group

- `rz_router_group(rt: RzRouter*, prefix: string) -> RzGroup*` A registration handle for a prefix.
- `rz_group_end(g: RzGroup*)`
- `rz_group_add(g: RzGroup*, verb: string, path: string, h: fn(RzContext*) -> int32) -> int32`

## router/match

- `rz_router_allow(mask: int32, buf: uint8*, cap: int64) -> string` The Allow header value for a registered-method bitmask, in canonical order.
- `rz_router_handle_path(rt: RzRouter*, ctx: RzContext*, raw_path: string) -> int32` The entry point for the server and middleware.
- `rz_router_handle(rt: RzRouter*, ctx: RzContext*) -> int32`

## router/router

- `rz_router_strerror(code: int32) -> string` Describes a registration detail code (rz_router_error), not a status.

## router/trie

- `rz_method_bit(m: string) -> int32`
- `rz_method_name(bit: int32) -> string`
- `rz_slot_of(bit: int32) -> int32`
- `rz_router_new() -> RzRouter*`
- `rz_router_free(rt: RzRouter*)`
- `rz_router_set_path_decoded(rt: RzRouter*, decoded: bool)` Tells the router the paths it will see are already decoded and normalized by the server's parser, so it must not decode them again.
- `rz_router_count(rt: RzRouter*) -> int32`
- `rz_router_nodes(rt: RzRouter*) -> int32`
- `rz_router_error(rt: RzRouter*) -> int32`
- `rz_router_status(detail: int32) -> int32`
- `rz_arena_dup(rt: RzRouter*, s: string, out: string*) -> bool`
- `rz_router_add(rt: RzRouter*, verb: string, pattern: string, h: fn(RzContext*) -> int32) -> int32` Registers one method+pattern pair.

## server/conn

- `rz_conn_serve(srv: RzServer*, fd: int64, peer: uint32) -> int64` Serves requests on one accepted socket until close.

## server/listener

- `rz_set_socket_timeout(fd: int64, opt: int32, ms: int32) -> int32` SO_RCVTIMEO stops one slow client pinning a worker.
- `rz_set_recv_timeout(fd: int64, ms: int32) -> int32`
- `rz_set_send_timeout(fd: int64, ms: int32) -> int32`
- `rz_listen(port: int32, backlog: int32, out_err: int32*) -> int64` Creates, binds and listens.
- `rz_listener_close(fd: int64)` Closes the listener.

## server/parse

- `rz_parse_status(code: int32) -> int32` The status line a result code turns into.
- `rz_parse(buf: uint8*, len: int64, out: RzRequest*, arena: RzArena*) -> int32` The parser proper.
- `rz_parse_pure(buf: uint8*, len: int64, out: RzRequest*) -> int32`
- `rz_parse_pure_free()`

## server/server

- `rz_server_new(opts: RzServerOpts) -> RzServer*` Creates the server.
- `rz_server_set_handler(srv: RzServer*, handler: fn(RzContext*) -> int32) -> int32` The one handler slot, `fn(ctx.
- `rz_server_free(srv: RzServer*)`
- `rz_server_listen_fd(srv: RzServer*) -> int64`
- `rz_server_stats(srv: RzServer*) -> RzServerStats`
- `rz_server_last_error(srv: RzServer*) -> int32`
- `rz_server_stop(srv: RzServer*)` Sets the stop flag and closes the listener, waking workers blocked in accept().
- `rz_worker_main(arg: cstring) -> uint32`
- `rz_server_bind(srv: RzServer*) -> int32` Binds and listens on opts.port so a bind failure shows before anything starts.
- `rz_server_serve(srv: RzServer*) -> int32` Spawns the workers on the bound socket and blocks until they are joined after rz_server_stop.
- `rz_server_run(srv: RzServer*) -> int32` Binds, spawns the workers and joins them.

## server/signals

- `rz__signals_block() -> bool` Blocks SIGTERM and SIGINT on the calling thread.
- `rz__signals_watch(w: Rz_SigWatch*) -> int64` Starts the watcher that stops `w->srv`.
- `rz__signals_watch_end(w: Rz_SigWatch*, h: int64) -> int32` Ends and joins the watcher (within 100 ms).

## server/types

- `rz_server_opts_default() -> RzServerOpts`
- `rz_server_stats_reset(s: RzServerStats*)`

## static/mime

- `rz_static_ext(path: string) -> string` Bytes after the last '.' that follows the last '/'.
- `rz_static_mime(path: string) -> string`

## static/path

- `rz_static_rel_ok(rel: string) -> bool` "." and ".." are rejected as whole segments.
- `rz_static_join(root: string, rel: string, buf: uint8*, cap: int64) -> int64` root [+ '/'] + rel + NUL into caller storage.
- `rz_static_within(root: string, resolved: string) -> bool` True when `resolved` is strictly below `root`.

## static/static

- `rz_static_new(root: string, prefix: string, max_age: int32) -> RzStatic*` Resolves `root` once at startup so every request compares against the same canonical string.
- `rz_static_free(st: RzStatic*)`
- `rz_static_cache_control(max_age: int32, buf: uint8*, cap: int64) -> string`
- `rz_static_etag(size: int64, hash: uint64, buf: uint8*, cap: int64) -> string` `"<size-hex>-<hash-hex>"` into caller storage.
- `rz_static_etag_match(header: string, etag: string) -> bool` If-None-Match is a comma list.
- `rz_static_serve(st: RzStatic*, ctx: RzContext*, rel: string) -> int32` Serves one relative path.
- `rz_static_handle(st: RzStatic*, ctx: RzContext*) -> int32` The mount-prefix entry point.

## str/str

- `rz_str_view(p: uint8*, n: int64) -> string`
- `rz_str_empty() -> string`
- `rz_str_len(s: string) -> int64`
- `rz_str_sub(s: string, start: int64, end: int64) -> string`
- `rz_str_from(s: string, start: int64) -> string`
- `rz_str_byte(s: string, i: int64) -> int32`
- `rz_str_dup(s: string) -> string` Heap copy of `s`, NUL-terminated.
- `rz_str_free(s: string)` Frees an owned string.
- `rz_str_c(s: string) -> cstring`
- `rz_str_from_c(c: cstring) -> string`
- `rz_str_eq(a: string, b: string) -> bool`
- `rz_str_eq_ci(a: string, b: string) -> bool` ASCII case-insensitive equality.
- `rz_str_cmp(a: string, b: string) -> int32`
- `rz_str_starts(s: string, prefix: string) -> bool`
- `rz_str_ends(s: string, suffix: string) -> bool`
- `rz_str_find_from(s: string, needle: string, from: int64) -> int64`
- `rz_str_find(s: string, needle: string) -> int64`
- `rz_str_contains(s: string, needle: string) -> bool`
- `rz_str_find_byte(s: string, c: int32) -> int64`
- `rz_str_find_byte_from(s: string, c: int32, from: int64) -> int64`
- `rz_str_rfind_byte(s: string, c: int32) -> int64`
- `rz_char_lower(c: int32) -> int32`
- `rz_char_upper(c: int32) -> int32`
- `rz_char_is_space(c: int32) -> bool`
- `rz_char_is_digit(c: int32) -> bool`
- `rz_char_is_alpha(c: int32) -> bool`
- `rz_char_is_hex(c: int32) -> bool`
- `rz_char_hex_value(c: int32) -> int32`
- `rz_str_trim(s: string) -> string`
- `rz_str_lower(s: string) -> string`
- `rz_str_upper(s: string) -> string`
- `rz_str_parse_int(s: string, out: int64*) -> bool` Strict decimal parser for untrusted text.
- `rz_str_to_int(s: string) -> int64` Lenient wrapper for trusted input (argv, constants).
- `rz_str_scan_int(s: string, from: int64, out: int64*) -> int64` Reads a decimal number starting at `from`, stopping at the first non-digit.
- `rz_int_buf(n: int64, buf: uint8*, cap: int64) -> string` Formats into caller storage.
- `rz_int_str(n: int64) -> string` A heap decimal string.
- `rz_hex_buf(v: uint64, buf: uint8*, cap: int64) -> string` Lowercase hex, no prefix.
- `rz_strlist_new() -> RzStrList*`
- `rz_strlist_push(l: RzStrList*, s: string)`
- `rz_strlist_get(l: RzStrList*, i: int64) -> string`
- `rz_strlist_free(l: RzStrList*)`
- `rz_str_split(s: string, sep: int32) -> RzStrList*` Split on one byte.
- `rz_str_split_str(s: string, sep: string) -> RzStrList*`
- `rz_str_fields(s: string) -> RzStrList*` Split on any run of spaces and tabs, dropping empty pieces.
- `rz_str_lines(s: string) -> RzStrList*` Lines without terminators.
- `rz_buf_new() -> RzBuf*`
- `rz_buf_new_cap(cap: int64) -> RzBuf*`
- `rz_buf_reserve(b: RzBuf*, extra: int64)`
- `rz_buf_add(b: RzBuf*, s: string)`
- `rz_buf_add_bytes(b: RzBuf*, p: uint8*, n: int64)`
- `rz_buf_add_byte(b: RzBuf*, c: int32)`
- `rz_buf_add_int(b: RzBuf*, n: int64)`
- `rz_buf_add_repeat(b: RzBuf*, c: int32, n: int64)`
- `rz_buf_str(b: RzBuf*) -> string` A view of everything written so far.
- `rz_buf_cstr(b: RzBuf*) -> cstring` NUL-terminates the contents and returns a view.
- `rz_buf_take(b: RzBuf*) -> string` Hands the bytes to the caller and the buffer is gone.
- `rz_buf_free(b: RzBuf*)`
