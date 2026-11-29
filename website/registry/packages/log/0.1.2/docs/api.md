# API

`import "log/log";` brings in every module below. Exported names start with `log_`, `Log` or `LOG_`.

## Levels (log/level)

Level numbers are OpenTelemetry severity numbers. Each name starts a range of four, so 1 to 24 are all valid.

- `LOG_TRACE` 1, `LOG_DEBUG` 5, `LOG_INFO` 9, `LOG_WARN` 13, `LOG_ERROR` 17, `LOG_FATAL` 21, `LOG_OFF` 25 (nothing passes).
- `log_level_name(l) -> string`: `"INFO"`.
- `log_level_key(l) -> string`: `"info"`.
- `log_level_base(l) -> int32`: the named level that `l` falls in.
- `log_level_parse(s) -> int32`: a name in any case or a number 1..25; -1 otherwise.
- `log_level_syslog(l) -> int32`: the RFC 5424 severity.

## Fields (log/field)

Fields are borrowed for the call. `log_with` copies the fields it is given.

- `log_int(key, int64)`, `log_uint(key, uint64)`, `log_f64(key, float64)`, `log_bool(key, bool)`, `log_str(key, string)`: one field each.
- `log_dur(key, ns)`: a duration; text shows `1.5ms`, JSON the nanoseconds.
- `log_err(msg)`: `log_str("error", msg)`.
- `LogRecord`: `level`, `target`, `msg`, `ctx`/`n_ctx` (the logger's fields), `fields`/`n_fields` (the call's), `time_ns` (unix nanoseconds), `thread`.

Kinds 0 to 3 match telemetry's `TmKV`, so a `TmKV*` array can be cast and passed to `log_emit`.

## Loggers (log/logger)

- `log_logger(target) -> LogLogger*`: a logger for a target such as `"net/http"`; never freed.
- `log_root() -> LogLogger*`: the logger with no target.
- `log_with(lg, fields...) -> LogLogger*`: a child that adds fields to every record.
- `log_on(lg, level) -> bool`: whether a record at `level` would be kept.
- `log_trace`, `log_debug`, `log_info`, `log_warn`, `log_error`, `log_fatal` `(lg, msg, fields...)`: log at that level. `log_fatal` waits for async sinks and does not exit.
- `log_at(lg, level, msg, fields...)`: log at any level.
- `log_emit(lg, level, msg, fields*, n)`: send to the sinks without checking the filter.

## Setup

- `log_init()`: set up from the environment now; the first log call does it otherwise.
- `log_set_filter(spec) -> int32`: replace the filter; returns how many directives were unreadable.
- `log_add_sink(s) -> bool`: add a sink, up to `LOG_MAX_SINKS` (16). The first one added replaces the default stderr sink.
- `log_flush()`: wait until async sinks have written everything so far.
- `log_shutdown()`: flush and close every sink; call it last.

Environment: `METTLE_LOG` (filter, default `info`), `METTLE_LOG_FORMAT` (`text`, `logfmt`, `json`), `METTLE_LOG_STYLE` (`auto`, `always`, `never`). `NO_COLOR`, `CLICOLOR_FORCE` and `TERM=dumb` are honoured when the style is `auto`.

## Filters (log/filter)

A spec is a comma-separated list of `LEVEL`, `TARGET` or `TARGET=LEVEL`, for example `warn,app=debug,app/db=trace,noisy=off`. A directive covers a target equal to it or starting with it followed by `/`, `.` or `:`. The longest match wins.

- `log_filter_parse(spec, f*)`: bad directives are counted in `f.bad` and skipped.
- `log_filter_level(f*, target) -> int32`: the lowest level that passes.
- `log_filter_free(f*)`.
- `log_target_matches(directive, target) -> bool`.

## Formats (log/format)

- `LOG_FMT_TEXT`, `LOG_FMT_LOGFMT`, `LOG_FMT_JSON`, `LOG_FMT_SYSLOG`, `LOG_FMT_RFC5424`, `LOG_FMT_JOURNAL`.
- Flags: `LOG_COLOR` (ANSI colours in text), `LOG_NO_TIME`, `LOG_THREAD`, `LOG_NO_TARGET`.
- `log_format(fmt*, record*, buf*)`: format one record into a Codec `CodecBuf`.
- `log_put_time(buf*, ns)`: write an RFC 3339 UTC timestamp with microseconds.

Every format escapes control characters, so one record is one line.

## Sinks (log/sink)

- `log_sink_stderr(kind, flags)`: stderr, with `LOG_COLOR` added to text when `log_color_auto(2)`.
- `log_sink_fd(fd, kind, flags)`: any descriptor.
- `log_sink_file(path, kind, flags, max_bytes, keep)`: append; rotate to `path.1` .. `path.keep` when a record would pass `max_bytes` (0 never rotates).
- `log_sink_file_daily(path, kind, flags)`: rotate at UTC midnight to `path.YYYY-MM-DD`.
- `log_sink_syslog(tag, facility)`: `/dev/log`; facility is `LOG_FAC_USER`, `LOG_FAC_DAEMON`, `LOG_FAC_LOCAL0` and so on (0..23).
- `log_sink_journal(tag)`: `/run/systemd/journal/socket`, fields kept as journal fields.
- `log_sink_unix(path, kind, tag)`: datagrams to a Unix socket.
- `log_sink_memory(kind, flags)`: keep output in memory; read it with `log_sink_text(s)`, clear it with `log_sink_clear(s)`.
- `log_sink_callback(fn(rawptr, LogRecord*) -> int32 with alloc, syscall, ctx)`: receive each record unformatted.
- `log_sink_new(kind, flags)`: a bare sink; set `write` and `ctx` for your own writer.
- `log_sink_level(s, level)`: skip records below `level`.
- `log_sink_async(s, capacity, policy) -> bool`: write from a background thread through a bounded queue. `LOG_BLOCK` makes a full queue wait; `LOG_DROP` drops records below ERROR and reports the count with a WARN record.
- `log_sink_flush(s, timeout_ms) -> bool`: wait for an async sink to catch up.
- `log_sink_dropped(s) -> int32`: drops not yet reported.
- `log_sink_close(s)`: flush, stop the thread, close the file or socket.
- `log_color_auto(fd) -> bool`: the colour decision for `fd`.

File and socket sinks return 0 when they cannot be opened. A writer is `fn(ctx: rawptr, bytes: uint8*, n: int64) -> int64 with alloc, syscall` and may use no other effect. It must be safe to call from several threads unless the sink is async.

## Standards

- Level numbers: OpenTelemetry Logs Data Model, SeverityNumber.
- Syslog: RFC 5424; RFC 3164 section 4.1 for the local socket form.
- Journald: systemd Native Journal Protocol.
- JSON: RFC 8259, one object per line. logfmt: brandur.org/logfmt.
- Timestamps: RFC 3339. Log injection: CWE-117.
