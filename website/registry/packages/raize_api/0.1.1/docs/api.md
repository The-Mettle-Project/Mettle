# raize_api API

Exported functions by module. Import a module as `import "raize_api/<path>";`, or everything with `import "raize_api/raize_api";`.

## auth/auth

- `rapi_has_scope(r: RapiReq*, scope: string) -> bool`
- `rapi_bearer_token(raw: string, out: string*) -> int32` Reads an Authorization header value for a Bearer credential (RFC 6750 section 2.1).
- `rapi_use_bearer(api: RapiApi*, realm: string, verify: fn(RapiReq*, string) -> bool)` Turns on Bearer token authentication (RFC 6750) and lists it in the OpenAPI document as "bearerAuth".
- `rapi_use_api_key(api: RapiApi*, header: string, verify: fn(RapiReq*, string) -> bool)`
- `rapi_policy(op: RapiOp*, check: fn(RapiReq*) -> bool, why: string)`

## cache/cache

- `rapi_etag_of(body: string, arena: RzArena*) -> string` It is a hash of the bytes, not a cryptographic digest.
- `rapi_require_if_match(op: RapiOp*)`
- `rapi_if_match(r: RapiReq*, current: string) -> int32`
- `rapi_use_etags(api: RapiApi*)` A handler that sets its own ETag header (for example a version number) keeps it.

## cors/cors

- `rapi_vary_add(ctx: RzContext*, token: string)`
- `rapi_use_cors(api: RapiApi*, origins: string, credentials: bool, max_age: int64)` With credentials the request's origin is always echoed, never "*".

## idempotency/idempotency

- `rapi_idem_parse(raw: string, arena: RzArena*, out: string*) -> bool` returns: false when the value is not a valid key
- `rapi_use_idempotency(api: RapiApi*, ttl_secs: int64, capacity: int32)` ttl_secs  how long a finished response is kept (seconds, at least 1)
- `rapi_idempotent(op: RapiOp*, required: bool)`
- `rapi_idem_clock(api: RapiApi*, clock: fn() -> int64)` Replaces the store's clock, which returns milliseconds (for tests).
- `rapi_idem_count(api: RapiApi*) -> int32`

## negotiate/negotiate

- `rapi_accept_q(accept: string, media: string) -> int32` The quality, 0 to 1000, that an Accept header gives `media` (RFC 9110 section 12.5.1).
- `rapi_encoding_q(ae: string, coding: string) -> int32`
- `rapi_use_negotiation(api: RapiApi*)` A request without Accept is never refused.
- `rapi_use_compression(api: RapiApi*, min_bytes: int64)` api: the API.

## openapi/openapi

- `rapi_openapi_path(op: RapiOp*) -> string`
- `rapi_openapi_write(api: RapiApi*, b: CodecBuf*, indent: int32) -> int32`
- `rapi_openapi_send(api: RapiApi*, ctx: RzContext*) -> int32`
- `rapi_docs_cdn(api: RapiApi*, url: string)`
- `rapi_docs_send(api: RapiApi*, ctx: RzContext*) -> int32`

## problem/problem

- `rapi_errors_clear(e: RapiErrors*)`
- `rapi_errors_count(e: RapiErrors*) -> int32` Number of errors in `e` (0 when e is 0).
- `rapi_errors_body(e: RapiErrors*, pointer: string, detail: string)` Adds a body error at JSON Pointer `pointer` ("#/items/0/name").
- `rapi_errors_param(e: RapiErrors*, loc: string, name: string, detail: string)` Adds an error for parameter `name` found in `loc` ("path", "query", "header").
- `rapi_problem_write(p: RapiProblem*, b: CodecBuf*) -> int32`
- `rapi_problem_send(ctx: RzContext*, p: RapiProblem*) -> int32` Sends `p` as the response.
- `rapi_problem(ctx: RzContext*, status: int32, detail: string) -> int32`
- `rapi_problem_typed(ctx: RzContext*, status: int32, type_uri: string, title: string, detail: string) -> int32` Sends a problem with a type URI and title of your own.
- `rapi_problem_errors(ctx: RzContext*, status: int32, detail: string, e: RapiErrors*) -> int32`

## query/query

- `rapi_listing(op: RapiOp*, t: RapiType*, def_limit: int64, max_limit: int64) -> RapiListing*`
- `rapi_listing_cursor(op: RapiOp*, l: RapiListing*)`
- `rapi_listing_sort(op: RapiOp*, l: RapiListing*, names: string)` Fields (space-separated names) the caller may sort on.
- `rapi_listing_filter(op: RapiOp*, l: RapiListing*, names: string)` Fields (space-separated names) the caller may filter on.
- `rapi_listing_fields(op: RapiOp*, l: RapiListing*)` Lets the caller pick the members of each item with fields=a,b.
- `rapi_cursor_encode(after: int64, arena: RzArena*) -> string`
- `rapi_cursor_decode(s: string, out: int64*) -> bool`
- `rapi_query_parse(r: RapiReq*, q: RapiQuery*) -> int32`
- `rapi_query_apply(q: RapiQuery*, t: RapiType*, items: rawptr, n: int64, arena: RzArena*, out_items: rawptr*, out_n: int64*) -> bool` returns: false when the arena ran out
- `rapi_json_page(r: RapiReq*, q: RapiQuery*, t: RapiType*, items: rawptr, n: int64) -> int32`

## ratelimit/ratelimit

- `rapi_use_rate_limit(api: RapiApi*, limit: int64, window_secs: int64)`
- `rapi_rate_key(api: RapiApi*, key_fn: fn(RapiReq*) -> string)`
- `rapi_op_rate(op: RapiOp*, limit: int64, window_secs: int64)`
- `rapi_rate_table_size(api: RapiApi*, entries: int32)` Sets how many callers the API's limiter can remember (default 4096, at least 16).

## rest/rest

- `rapi_resource_type(def: RzResourceDef*) -> RapiType*`
- `rapi_resource(api: RapiApi*, path: string, def: RzResourceDef*, dl: RzDataLayer*) -> RapiResource*` returns: the resource, to adjust its listing (res->listing) or types

## route/api

- `rapi_error(api: RapiApi*) -> string`
- `rapi_describe_api(api: RapiApi*, desc: string)`
- `rapi_server(api: RapiApi*, url: string)`
- `rapi_max_body(api: RapiApi*, bytes: int64)` Default request body limit in bytes (1 MiB to start with).
- `rapi_docs_at(api: RapiApi*, openapi_path: string, docs_path: string)`
- `rapi_before(api: RapiApi*, hook: fn(RapiReq*) -> int32)` It returns RAPI_NEXT to go on, or the status of a response it already sent.
- `rapi_after(api: RapiApi*, hook: fn(RapiReq*, int32) -> int32)`
- `rapi_edge(api: RapiApi*, hook: fn(RapiApi*, RzContext*) -> int32)`
- `rapi_group(api: RapiApi*, prefix: string)`
- `rapi_group_tag(api: RapiApi*, tag: string)` Gives the open group's operations a default tag.
- `rapi_group_deprecate(api: RapiApi*, since: int64, sunset: int64)`
- `rapi_group_secure(api: RapiApi*, scopes: string)` The open group's operations need an authenticated caller with these scopes (space-separated, "" for any caller).
- `rapi_group_end(api: RapiApi*)`
- `rapi_op(api: RapiApi*, verb: string, path: string, handler: fn(RapiReq*) -> int32) -> RapiOp*`
- `rapi_get(api: RapiApi*, path: string, h: fn(RapiReq*) -> int32) -> RapiOp*`
- `rapi_post(api: RapiApi*, path: string, h: fn(RapiReq*) -> int32) -> RapiOp*`
- `rapi_put(api: RapiApi*, path: string, h: fn(RapiReq*) -> int32) -> RapiOp*`
- `rapi_patch(api: RapiApi*, path: string, h: fn(RapiReq*) -> int32) -> RapiOp*`
- `rapi_delete(api: RapiApi*, path: string, h: fn(RapiReq*) -> int32) -> RapiOp*`
- `rapi_op_id(op: RapiOp*, id: string)` Sets the operationId (default: verb and path in camel case, "getV1TasksId").
- `rapi_summary(op: RapiOp*, text: string)`
- `rapi_describe(op: RapiOp*, text: string)`
- `rapi_tag(op: RapiOp*, tag: string)`
- `rapi_path_param(op: RapiOp*, name: string, t: RapiType*, desc: string)`
- `rapi_query(op: RapiOp*, name: string, t: RapiType*, required: bool, desc: string)`
- `rapi_header_param(op: RapiOp*, name: string, t: RapiType*, required: bool, desc: string)`
- `rapi_param_default(op: RapiOp*, name: string, value: string)`
- `rapi_body(op: RapiOp*, t: RapiType*)`
- `rapi_body_list(op: RapiOp*, t: RapiType*)`
- `rapi_body_optional(op: RapiOp*)`
- `rapi_returns(op: RapiOp*, status: int32, t: RapiType*, desc: string)`
- `rapi_returns_list(op: RapiOp*, status: int32, t: RapiType*, desc: string)`
- `rapi_secure(op: RapiOp*, scopes: string)` The operation needs an authenticated caller holding `scopes` (space-separated; "" for any authenticated caller).
- `rapi_public(op: RapiOp*)` The operation is open to anonymous callers even inside a secured group.
- `rapi_deprecate(op: RapiOp*, since: int64, sunset: int64)`
- `rapi_cache(op: RapiOp*, value: string)` Cache-Control for the operation's successful responses ("max-age=60", "no-store").
- `rapi_op_max_body(op: RapiOp*, bytes: int64)` Body limit for this operation in bytes.
- `rapi_op_set_data(op: RapiOp*, ud: rawptr)`
- `rapi_op_data(r: RapiReq*) -> rawptr`

## route/dispatch

- `rapi_new(app: RzApp*, base: string, title: string, version: string) -> RapiApi*`
- `rapi_allowed(api: RapiApi*, rel: string) -> string`
- `rapi_rel_path(api: RapiApi*, ctx: RzContext*) -> string`
- `rapi_is_json_media(media: string) -> bool` True for application/json and any +json media type (RFC 6839).
- `rapi_handle(api: RapiApi*, ctx: RzContext*) -> int32` returns: the response status

## route/request

- `rapi_parse_int(s: string, out: int64*) -> bool` Parses a whole decimal int64: an optional '-', then digits, no overflow.
- `rapi_parse_number(s: string, out: float64*) -> bool` Parses a JSON number (RFC 8259 grammar, correctly rounded).
- `rapi_query_pairs(r: RapiReq*, out: RapiPair**) -> int32`
- `rapi_has(r: RapiReq*, name: string) -> bool` True when parameter `name` was given (or has a default).
- `rapi_str(r: RapiReq*, name: string) -> string`
- `rapi_int(r: RapiReq*, name: string) -> int64`
- `rapi_float(r: RapiReq*, name: string) -> float64`
- `rapi_bool(r: RapiReq*, name: string) -> bool`
- `rapi_count(r: RapiReq*, name: string) -> int64`
- `rapi_str_at(r: RapiReq*, name: string, i: int64) -> string`
- `rapi_int_at(r: RapiReq*, name: string, i: int64) -> int64`
- `rapi_body_of(r: RapiReq*) -> rawptr` The decoded request body (cast it to your struct), or 0 when there was none.
- `rapi_body_has(r: RapiReq*, name: string) -> bool`
- `rapi_header(r: RapiReq*, name: string) -> string`

## route/respond

- `rapi_json(r: RapiReq*, status: int32, t: RapiType*, v: rawptr) -> int32`
- `rapi_json_list(r: RapiReq*, status: int32, t: RapiType*, items: rawptr, n: int64) -> int32`
- `rapi_json_text(r: RapiReq*, status: int32, json: string) -> int32`
- `rapi_writer_begin(b: CodecBuf*, w: CodecJson*)`
- `rapi_writer_send(r: RapiReq*, status: int32, b: CodecBuf*, w: CodecJson*) -> int32` Sends what the writer holds (and frees the buffer).
- `rapi_created(r: RapiReq*, location: string, t: RapiType*, v: rawptr) -> int32`
- `rapi_no_content(r: RapiReq*) -> int32`
- `rapi_fail(r: RapiReq*, status: int32, detail: string) -> int32`
- `rapi_set_header(r: RapiReq*, name: string, value: string)`

## types/decode

- `rapi_string_issue(t: RapiType*, s: string, arena: RzArena*) -> string`
- `rapi_int_issue(t: RapiType*, v: int64, arena: RzArena*) -> string`
- `rapi_decode(t: RapiType*, doc: string, out: rawptr, arena: RzArena*, errs: RapiErrors*, present: int64*) -> int32` Decodes `doc` into `out` (t->size bytes, zeroed or holding defaults) as type `t`.

## types/encode

- `rapi_encode_into(w: CodecJson*, t: RapiType*, src: rawptr, mask: int64)` mask: for objects, the top-level fields to write (bit i = field i); -1 for all.
- `rapi_encode_list_into(w: CodecJson*, t: RapiType*, items: rawptr, n: int64, mask: int64)`
- `rapi_encode(b: CodecBuf*, t: RapiType*, src: rawptr) -> int32`

## types/format

- `rapi_utf8_count(s: string) -> int64`
- `rapi_is_date(s: string) -> bool` RFC 3339 full-date: YYYY-MM-DD with a real day of the month.
- `rapi_is_date_time(s: string) -> bool` RFC 3339 date-time.
- `rapi_is_uuid(s: string) -> bool` RFC 9562 UUID in its text form (any version), case-insensitive.
- `rapi_is_email(s: string) -> bool`
- `rapi_is_uri(s: string) -> bool` RFC 3986 absolute URI: ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ) ":" then no spaces.
- `rapi_format_ok(format: string, s: string) -> bool` Checks `s` against `format`.

## types/type

- `rapi_string_t() -> RapiType*`
- `rapi_int64_t() -> RapiType*`
- `rapi_int32_t() -> RapiType*`
- `rapi_number_t() -> RapiType*`
- `rapi_bool_t() -> RapiType*`
- `rapi_any_t() -> RapiType*`
- `rapi_array_t(items: RapiType*) -> RapiType*`
- `rapi_object_t(name: string, size: int64) -> RapiType*`
- `rapi_field(t: RapiType*, name: string, ft: RapiType*, offset: int64, required: bool) -> RapiField*`
- `rapi_field_get(t: RapiType*, name: string) -> RapiField*` The field named `name`, or 0.
- `rapi_field_index(t: RapiType*, name: string) -> int32` Index of field `name`, or -1.
- `rapi_len(t: RapiType*, min: int64, max: int64) -> RapiType*` Strings: length limits in code points (RAPI_UNSET for no limit).
- `rapi_range(t: RapiType*, min: int64, max: int64) -> RapiType*` Integers: value limits (RAPI_UNSET for no limit).
- `rapi_items(t: RapiType*, min: int64, max: int64) -> RapiType*` Arrays: item count limits.
- `rapi_enum(t: RapiType*, value: string) -> RapiType*`
- `rapi_format(t: RapiType*, format: string) -> RapiType*`
- `rapi_desc(t: RapiType*, desc: string) -> RapiType*`
- `rapi_example(t: RapiType*, json: string) -> RapiType*`
- `rapi_nullable(t: RapiType*) -> RapiType*`
- `rapi_closed(t: RapiType*) -> RapiType*` Objects: unknown members are an error instead of being ignored.
- `rapi_require(t: RapiType*, name: string, required: bool) -> RapiType*`
- `rapi_read_only(t: RapiType*, name: string) -> RapiType*`
- `rapi_retype(t: RapiType*, name: string, ft: RapiType*) -> RapiType*`
- `rapi_field_type(t: RapiType*, name: string) -> RapiType*` The type of field `name` (to add constraints in place), or 0.
