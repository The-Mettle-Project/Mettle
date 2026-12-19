# dbus

A D-Bus library in pure Mettle for the session and system bus: one-line method calls,
portal requests, signals, exported objects and file descriptor passing. Calls block, and
`dbus_bus_fd` with `dbus_dispatch` fit a program's own poll loop. Linux only.

## Add it

```bash
mbuild get dbus
```

Then `import "dbus/dbus";`.

## Example

Ask the desktop portal for a screen stream with the cursor as metadata, then print the
PipeWire fd and node id.

```mettle
import "std/io";
import "std/core";
import "dbus/dbus";

const CAST: string = "org.freedesktop.portal.ScreenCast";
const MONITOR_AND_WINDOW: uint32 = 3;
const CURSOR_AS_METADATA: uint32 = 4;

fn open_stream(c: DbusConn*, node: uint32*) -> Result<int64, DbusError> {
  var s: DbusValue* = try dbus_portal_call(c, CAST, "CreateSession", dbus_dict());
  var session: DbusArg = dbus_path(dbus_dict_str(s, "session_handle"));
  var types: DbusArg = dbus_kv("types", dbus_u32(MONITOR_AND_WINDOW));
  var cursor: DbusArg = dbus_kv("cursor_mode", dbus_u32(CURSOR_AS_METADATA));

  dbus_free(try dbus_portal_call(c, CAST, "SelectSources", session, dbus_dict(types, cursor)));
  var st: DbusValue* = try dbus_portal_call(c, CAST, "Start", session, dbus_str(""), dbus_dict());

  *node = dbus_as_u32(dbus_at(dbus_at(dbus_get(st, "streams"), 0), 0));
  var r: DbusValue* = try dbus_call(c, DBUS_PORTAL, DBUS_PORTAL_PATH, CAST, "OpenPipeWireRemote", session, dbus_dict());

  return Ok(dbus_as_fd(dbus_at(r, 0)));
}

fn main() -> int32 {
  var c: DbusConn* = match (dbus_session()) {
    case Ok(v): v,
    case Err(e): return 1,
  };

  var node: uint32 = 0;
  match (open_stream(c, &node)) {
    case Ok(fd): { println("pipewire fd {fd} node {node}"); }
    case Err(e): { println("{e.name}: {e.text}"); }
  }

  return 0;
}
```

## API

See [docs/api.md](docs/api.md).

## License

Apache-2.0. See [LICENSE](LICENSE).
