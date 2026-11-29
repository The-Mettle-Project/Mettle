# raize_app API

Exported functions by module. Import a module as `import "raize_app/<module>";`.

## declare

- `rz_route(app: RzApp*, verb: string, pattern: string, handler: fn(RzContext*) -> int32)` Declares a route for any verb.
- `rz_get(app: RzApp*, pattern: string, handler: fn(RzContext*) -> int32)` Declares a GET route (see rz_route).
- `rz_post(app: RzApp*, pattern: string, handler: fn(RzContext*) -> int32)` Declares a POST route (see rz_route).
- `rz_put(app: RzApp*, pattern: string, handler: fn(RzContext*) -> int32)` Declares a PUT route (see rz_route).
- `rz_patch(app: RzApp*, pattern: string, handler: fn(RzContext*) -> int32)` Declares a PATCH route (see rz_route).
- `rz_delete(app: RzApp*, pattern: string, handler: fn(RzContext*) -> int32)` Declares a DELETE route (see rz_route).
- `rz_default(app: RzApp*, key: string, value: string)` Sets a configuration default.
- `rz_mem_layer(app: RzApp*, def: RzResourceDef*, capacity: int32) -> RzDataLayer*` Makes an in-memory data layer that the app owns and frees when rz_run returns.
- `rz__app_api(app: RzApp*, base: string, dl: RzDataLayer*, def: RzResourceDef*) -> int32` generated <snake>_json_api.
- `rz__app_route(app: RzApp*, verb: string, base: string, suffix: string, handler: fn(RzContext*) -> int32)` generated <snake>_json_api.
- `rz__app_signal(app: RzApp*, name: string, path: string, head: string, size: int64, mount: fn(rawptr, RzConn*) -> int32, handle: fn(rawptr, string, string) -> int32, view: fn(rawptr) -> RzHtml*, leave: fn(rawptr) -> void)` generated <snake>_signal.
- `rz__app_signal_page(ctx: RzContext*) -> int32` app (the route of every mounted Signal).
- `rz__app_set_current(app: RzApp*)` app/run.
- `rz__app_current() -> RzApp*` app/run.

## run

- `rz_run(name: string, declare: fn(RzApp*) -> void) -> int32` Runs an app: calls `declare` to record what the app is, resolves configuration (framework defaults < rz_default < RAIZE_* < --port N), reports every mistake at 

## timer

- `rz_every(app: RzApp*, every_ms: int64, tick: fn(int64) -> void)` Calls `tick(n)` every `every_ms` milliseconds while the app serves, with n = 1, 2, 3, ...
- `rz__timers_start(app: RzApp*) -> int64` app/run.
- `rz__timers_stop(app: RzApp*, h: int64)` app/run.

## types

- `rz__app_error(app: RzApp*, text: string)` app/declare, app/run.
- `rz__app_new(name: string) -> RzApp*` app/run.
- `rz__app_free(app: RzApp*)` app/run.

## use

- `rz_use(app: RzApp*, name: string, step: fn(RzContext*, fn(RzContext*) -> int32) -> int32)` Adds a global middleware step.
- `rz_use_logging(app: RzApp*)` Logs one access line per request (verb, path, status, bytes, time) to stdout.
- `rz_use_cors(app: RzApp*, origin: string)` Answers CORS preflights (204) and adds Access-Control-Allow-Origin to responses for cross-origin requests from `origin`.
- `rz_use_headers(app: RzApp*, name: string, value: string)` Adds a header to every response (security headers, for example).
- `rz__mw_app_headers(ctx: RzContext*, next: fn(RzContext*) -> int32) -> int32` app/use (the step rz_use_headers installs).
- `rz_use_bearer_auth(app: RzApp*, verify: fn(RzContext*, string*, rawptr*) -> int32)` Requires `Authorization: Bearer <token>` on every request.
- `rz__app_build_chain(app: RzApp*, terminal: fn(RzContext*) -> int32)` app/run.

## web

- `rz_static(app: RzApp*, prefix: string, dir: string)` Serves the files under `dir` at `prefix` (GET `<prefix>/*path`; HEAD answers too), with ETag/304, Cache-Control from config `cache_max_age`, no directory listin
- `rz__app_static(ctx: RzContext*) -> int32` app (the route of every rz_static mount).
- `rz__app_derive_statics(app: RzApp*)` app/run.
- `rz_guard(app: RzApp*, prefix: string, check: fn(RzContext*) -> int32)` Protects every route under `prefix` with `check`, which runs before the handler (after global middleware, in declaration order) and also before a WebSocket upgr
- `rz__app_run_guards(ctx: RzContext*, path: string) -> int32` app/run (before the router), framework/signal and framework/channel (P3-C: run with the *page* path a shared socket route serves).
- `rz_channel(app: RzApp*, pattern: string, join: fn(RzChanCtx*, string) -> int32, handle_in: fn(RzChanCtx*, string, string) -> int32, leave: fn(RzChanCtx*) -> void)` Declares a channel topic pattern for Phoenix-protocol sockets ("room:*" matches "room:lobby"); rz_run serves every declared channel on GET /socket/websocket (ph
- `rz__app_channels(app: RzApp*, count: int32*) -> Rz_ChannelDecl*` the channel wiring in app/run.
- `rz_broadcast(topic: string, event: string, payload_json: string) -> int32` Broadcasts `event` with `payload_json` to every member of `topic`, from any thread (HTTP handlers, rz_every ticks, channel callbacks).
