# raize_signal API

Exported functions by module. Import a module as `import "raize_signal/<module>";`.

## html

- `rz_html_node(statics: string*, n: int32, fp: int64) -> RzHtml*` A node over `n` statics with fingerprint `fp`.
- `rz_html_slot_count(h: RzHtml*) -> int32`
- `rz_html_free(h: RzHtml*)`
- `rz_html_put_text(h: RzHtml*, i: int32, s: string)` Slot i gets `s` escaped.
- `rz_html_put_raw(h: RzHtml*, i: int32, s: string)` Slot i gets `s` as is.
- `rz_html_put_node(h: RzHtml*, i: int32, child: RzHtml*)` Slot i gets a child node (owned from now on).
- `rz_html_list(h: RzHtml*, i: int32, statics: string*, n: int32, fp: int64) -> RzHtmlList*` Slot i becomes a comprehension over the given body statics.
- `rz_html_item(l: RzHtmlList*) -> RzHtml*` Appends one entry to a comprehension and returns it for its slots.
- `rz_html_put<T: RzHtmlPut>(h: RzHtml*, i: int32, v: T)`

## inst

- `rz_signal_find_any() -> bool` True once any Signal is defined.
- `rz_signal_find(name: string) -> RzSignalDef*`
- `rz_signal_add_def(hub: RzHub*, name: string, size: int64, mount: fn(rawptr) -> void, handle: fn(rawptr, string, string) -> int32, view: fn(rawptr) -> RzHtml*, leave: fn(rawptr) -> void) -> int32` Adds a definition; the caller defines the channel on the first one.
- `rz_signal_arena() -> RzArena*`
- `rz_signal_inst_new(def: RzSignalDef*, ctx: RzChanCtx*) -> RzSignalInst*`
- `rz_signal_inst_free(inst: RzSignalInst*)`
- `rz_signal_set_current(inst: RzSignalInst*)` The instance whose mount/update is running (0 outside one).
- `rz_signal_live_count() -> int32` Number of connected Signal pages (hub thread).
- `rz_signal_subscribe(topic: string)` Subscribes the running instance to `topic`.
- `rz_signal_apply(inst: RzSignalInst*, msg: string, out: RzBuf*, changed: bool*) -> int32` Applies one message, ["Variant", value?], to an instance: decode, update, view, and append {"diff": ...} to `out`.
- `rz_signal_publish(topic: string, msg: string) -> bool` Sends an encoded message (["Variant", value]) to every instance listening on `topic`.

## render

- `rz_html_render(h: RzHtml*, out: RzBuf*)`
- `rz_html_json(h: RzHtml*, out: RzBuf*)`
- `rz_html_equal(a: RzHtml*, b: RzHtml*) -> bool` Deep equality of two renders (statics by fingerprint, slots by value).
- `rz_html_diff(prev: RzHtml*, next: RzHtml*, out: RzBuf*) -> bool` Appends the diff from `prev` to `next` as one JSON object.

## signal

- `rz_signal_arg_put_str(b: RzBuf*, s: string)`
- `rz_signal_arg_put_bool(b: RzBuf*, v: bool)`
- `rz_signal_arg_int(raw: string, out: int64*) -> bool` Reads an event argument as an int64.
- `rz_signal_arg_bool(raw: string, out: bool*) -> bool`
- `rz_signal_arg_str(raw: string, out: string*) -> bool` A JSON string payload, unescaped.
- `rz_signal_define_raw(chans: RzChanRouter*, name: string, size: int64, mount: fn(rawptr) -> void, handle: fn(rawptr, string, string) -> int32, view: fn(rawptr) -> RzHtml*, leave: fn(rawptr) -> void) -> int32` Registers a Signal (called by the rzpp-generated NameMsg__signal, before the server runs).
- `rz__signal_define(chans: RzChanRouter*, name: string, path: string, size: int64, mount: fn(rawptr, RzConn*) -> int32, handle: fn(rawptr, string, string) -> int32, view: fn(rawptr) -> RzHtml*, leave: fn(rawptr) -> void) -> int32` app/run (each <snake>_signal mount).
- `rz_signal_page(ctx: RzContext*, name: string, head: string) -> int32` The first, plain-HTML render of Signal `name` inside a minimal page, so the page works (and is indexable) before the socket connects.
- `rz_signal_js(ctx: RzContext*) -> int32` GET /rz/signal.js: the browser half (embedded at build time).
