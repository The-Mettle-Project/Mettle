# raize_telemetry API

Exported functions by module. Import a module as `import "raize_telemetry/<module>";`.

## core

- `tm_init() -> int32` Main thread, before any other tm_ call and before starting threads.
- `tm_shutdown()` After every thread has stopped calling tm_.
- `tm_event(name: string) -> int32` The id for a dotted event name, registering it on first use.
- `tm_attach_many(handler_id: string, prefixes: string*, n: int32, f: fn(TmEvent*, rawptr) -> void, cfg: rawptr) -> int32` Attaches f under every prefix in prefixes[0..n).
- `tm_attach(handler_id: string, prefix: string, f: fn(TmEvent*, rawptr) -> void, cfg: rawptr) -> int32`
- `tm_detach(handler_id: string) -> int32` Removes every prefix attached under handler_id.
- `tm_has_handlers(id: int32) -> bool` True if at least one handler is attached to id.
- `tm_execute(id: int32, meas: TmKV*, n_meas: int32, meta: TmKV*, n_meta: int32)` Calls every handler attached to id, in attach order, on this thread.

## span

- `tm_span_events(prefix: string) -> TmSpanEvents` Registers prefix.start, prefix.stop and prefix.exception.
- `tm_span_start(ev: TmSpanEvents*, meta: TmKV*, n_meta: int32) -> TmSpan`
- `tm_span_stop(s: TmSpan*, meas: TmKV*, n_meas: int32, meta: TmKV*, n_meta: int32)`
- `tm_span_exception(s: TmSpan*, kind: string, reason: string, meas: TmKV*, n_meas: int32, meta: TmKV*, n_meta: int32)`

## sys/clock

- `tm_monotonic_ns() -> int64` CLOCK_MONOTONIC: for durations.
- `tm_system_time_ns() -> int64` CLOCK_REALTIME: nanoseconds since the Unix epoch, for timestamps only.

## value

- `tm_int(key: string, v: int64) -> TmKV`
- `tm_f64(key: string, v: float64) -> TmKV`
- `tm_bool(key: string, v: bool) -> TmKV`
- `tm_str(key: string, v: string) -> TmKV`
- `tm_kv_find(kvs: TmKV*, n: int32, key: string) -> TmKV*` The first entry with this key, or 0 if there is none.
