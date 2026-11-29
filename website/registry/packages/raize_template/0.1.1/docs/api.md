# raize_template API

Exported functions by module. Import a module as `import "raize_template/<module>";`.

## compile

- `rz_template_init(t: RzTemplate*)` Zeroes a fresh template.
- `rz_template_compile(t: RzTemplate*, src: string, decls: RzVarMap*) -> int32` Compiles `src` into `t`, replacing anything previously compiled.

## escape

- `rz_html_entity(c: int32) -> string` The entity for one byte, or an empty view when the byte needs no escaping.
- `rz_html_escape(out: RzBuf*, s: string)` Appends `s` to `out` with the table above applied.
- `rz_html_append_raw(out: RzBuf*, s: string)` Raw append, named so a reader sees the dangerous path at the call site.

## template

- `rz_template_new() -> RzTemplate*`
- `rz_template_free(t: RzTemplate*)`
- `rz_template_error(t: RzTemplate*) -> int32`
- `rz_template_error_at(t: RzTemplate*) -> int64`
- `rz_template_src_len(t: RzTemplate*) -> int64`
- `rz_template_report_undeclared(t: RzTemplate*)` One startup report, idempotent: the second call is a no-op.
- `rz_template_load(t: RzTemplate*, path: string, decls: RzVarMap*) -> int32` Reads `path` (capped) and compiles it.
- `rz_template_from_string(t: RzTemplate*, src: string, decls: RzVarMap*) -> int32` Compile an in-memory source (tests, generated pages).
- `rz_template_render_into(t: RzTemplate*, vars: RzVarMap*, out: RzBuf*) -> int32`
- `rz_template_render(t: RzTemplate*, vars: RzVarMap*) -> string` Owned result: free exactly once with rz_str_free.

## types

- `rz_template_release(t: RzTemplate*)` Frees the two owned buffers but leaves `error`/`error_at` intact, so a failed compile can still be reported with its offset.
- `rz_template_reset(t: RzTemplate*)`
- `rz_template_strerror(code: int32) -> string`
- `rz_template_ok(t: RzTemplate*) -> bool`

## vars

- `rz_vars_init(m: RzVarMap*)`
- `rz_vars_set(m: RzVarMap*, name: string, value: string) -> int32` 0 stored or replaced, -1 bad name, -2 full.
- `rz_vars_get(m: RzVarMap*, name: string) -> string` Empty view when absent.
- `rz_vars_has(m: RzVarMap*, name: string) -> bool`
- `rz_vars_count(m: RzVarMap*) -> int32`
- `rz_vars_clear(m: RzVarMap*)`
