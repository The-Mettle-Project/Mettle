# dbus API

Import `dbus/dbus`. Every name starts with `dbus_`, `Dbus` or `DBUS_`.

## Who frees what

- `dbus_call`, `dbus_portal` and `dbus_args` return a `DbusValue*`. `dbus_free` on any node
  of it frees the whole tree. Strings read from it stay valid until then.
- A `DbusArg` is freed by the call it is passed to. A scalar one such as `dbus_path(p)` can
  go to several calls; one with items (`dbus_dict`, `dbus_array`, `dbus_struct`,
  `dbus_var`) goes to one call only.
- `dbus_send`, `dbus_call_msg` and `dbus_call_async` take the `DbusMsg*` and free it, on
  error too. Every other `DbusMsg*` you make is yours to free with `dbus_msg_free`.
- A message or value passed to a handler is freed after the handler returns.
- `DbusError.name` and `.text` stay valid until the next call on the same connection.
- `dbus_fd`, `dbus_dict_fd` and `dbus_get_fd` return a new descriptor that the caller closes.

## Connecting

| Function | |
|---|---|
| `dbus_session() -> Result<DbusConn*, string>` | Connects to the session bus from `DBUS_SESSION_BUS_ADDRESS`, else `$XDG_RUNTIME_DIR/bus`. |
| `dbus_system() -> Result<DbusConn*, string>` | Connects to the system bus from `DBUS_SYSTEM_BUS_ADDRESS`, else `/var/run/dbus/system_bus_socket`. |
| `dbus_connect(address: string) -> Result<DbusConn*, string>` | Connects to a `unix:path=` or `unix:abstract=` address, authenticates and says Hello. |
| `dbus_disconnect(c: DbusConn*)` | Closes the socket and frees the connection. |
| `dbus_unique_name(c: DbusConn*) -> string` | The name the bus gave this connection, such as `:1.42`. |
| `dbus_connected(c: DbusConn*) -> bool` | False once the bus has closed the connection. |

## Calling

| Function | |
|---|---|
| `dbus_call(c: DbusConn*, dest: string, path: string, iface: string, member: string, args: DbusArg[..]) -> Result<DbusValue*, DbusError>` | Calls a method and waits up to 25 s; the reply's arguments come back as a struct value. |
| `dbus_portal_call(c: DbusConn*, iface: string, member: string, args: DbusArg[..]) -> Result<DbusValue*, DbusError>` | Calls a portal method on `DBUS_PORTAL`, waits for its Response signal and returns the results dict. |
| `dbus_emit(c: DbusConn*, path: string, iface: string, member: string, args: DbusArg[..]) -> Result<uint32, DbusError>` | Sends a signal. |
| `dbus_request_name(c: DbusConn*, name: string, flags: uint32) -> Result<uint32, DbusError>` | Asks for a well-known name; returns a `DBUS_NAME_PRIMARY`..`DBUS_NAME_ALREADY_OWNER` code. |
| `dbus_release_name(c: DbusConn*, name: string) -> Result<uint32, DbusError>` | Gives a well-known name back. |

`dbus_portal` adds `handle_token` to the options dict, and `session_handle_token` for
`CreateSession`. It dispatches other messages while it waits. A response of 1 or 2 comes
back as `org.freedesktop.portal.Error.Cancelled` or `.Failed`. Local failures use
`org.freedesktop.DBus.Error.Disconnected`, `.NoReply` and `.InvalidArgs`.

## Arguments

Each function makes one argument, and the call derives the signature from them.

| Function | |
|---|---|
| `dbus_u8(v: uint8) -> DbusArg` | A byte. |
| `dbus_bool(v: bool) -> DbusArg` | A boolean. |
| `dbus_i16(v: int16) -> DbusArg` | An `int16`. |
| `dbus_u16(v: uint16) -> DbusArg` | A `uint16`. |
| `dbus_i32(v: int32) -> DbusArg` | An `int32`. |
| `dbus_u32(v: uint32) -> DbusArg` | A `uint32`. |
| `dbus_i64(v: int64) -> DbusArg` | An `int64`. |
| `dbus_u64(v: uint64) -> DbusArg` | A `uint64`. |
| `dbus_f64(v: float64) -> DbusArg` | A `float64`. |
| `dbus_str(v: string) -> DbusArg` | A string. |
| `dbus_path(v: string) -> DbusArg` | An object path. |
| `dbus_sig(v: string) -> DbusArg` | A signature. |
| `dbus_fd(fd: int64) -> DbusArg` | A file descriptor; a duplicate is sent and the caller keeps its own. |
| `dbus_var(value: DbusArg) -> DbusArg` | A variant holding `value`. |
| `dbus_struct(items: DbusArg[..]) -> DbusArg` | A struct. |
| `dbus_array(elem: string, items: DbusArg[..]) -> DbusArg` | An array; `elem` is the element signature, or `""` to take it from the first item. |
| `dbus_strs(items: string[]) -> DbusArg` | An array of strings. |
| `dbus_dict(entries: DbusArg[..]) -> DbusArg` | An `a{sv}` dict of `dbus_kv` entries. |
| `dbus_kv(key: string, value: DbusArg) -> DbusArg` | One dict entry; the value goes in a variant. |

## Reading values

Every function takes a null pointer and returns 0, `""` or null for it, so chains such as
`dbus_as_u32(dbus_at(dbus_get(d, "streams"), 0))` are safe. Variants are opened on the way,
and the integer readers accept any integer type.

| Function | |
|---|---|
| `dbus_at(v: DbusValue*, i: int64) -> DbusValue*` | Item `i` of an array, a struct or the reply's arguments. |
| `dbus_len(v: DbusValue*) -> int64` | The number of items. |
| `dbus_type(v: DbusValue*) -> int32` | The type code, such as `'u'`, `'a'` or `'('`. |
| `dbus_as_int(v: DbusValue*) -> int64` | Any integer or boolean. |
| `dbus_as_u32(v: DbusValue*) -> uint32` | An integer as `uint32`. |
| `dbus_as_i32(v: DbusValue*) -> int32` | An integer as `int32`. |
| `dbus_as_u64(v: DbusValue*) -> uint64` | An integer as `uint64`. |
| `dbus_as_bool(v: DbusValue*) -> bool` | A boolean. |
| `dbus_as_f64(v: DbusValue*) -> float64` | A `float64`, or an integer converted. |
| `dbus_as_str(v: DbusValue*) -> string` | A string, object path or signature. |
| `dbus_as_bytes(v: DbusValue*) -> string` | The bytes of an `ay`. |
| `dbus_as_strings(v: DbusValue*) -> string[]` | The strings of an `as`, as a slice that lives until `dbus_free`. |
| `dbus_as_fd(v: DbusValue*) -> int64` | A file descriptor, duplicated, or -1. |
| `dbus_get(d: DbusValue*, key: string) -> DbusValue*` | The value under a string key in a dict. |
| `dbus_has(d: DbusValue*, key: string) -> bool` | True when the dict has the key. |
| `dbus_dict_u32(d: DbusValue*, key: string) -> uint32` | `dbus_as_u32(dbus_get(d, key))`. |
| `dbus_dict_i32(d: DbusValue*, key: string) -> int32` | `dbus_as_i32(dbus_get(d, key))`. |
| `dbus_dict_u64(d: DbusValue*, key: string) -> uint64` | `dbus_as_u64(dbus_get(d, key))`. |
| `dbus_dict_bool(d: DbusValue*, key: string) -> bool` | `dbus_as_bool(dbus_get(d, key))`. |
| `dbus_dict_f64(d: DbusValue*, key: string) -> float64` | `dbus_as_f64(dbus_get(d, key))`. |
| `dbus_dict_str(d: DbusValue*, key: string) -> string` | `dbus_as_str(dbus_get(d, key))`. |
| `dbus_dict_fd(d: DbusValue*, key: string) -> int64` | `dbus_as_fd(dbus_get(d, key))`. |
| `dbus_free(v: DbusValue*)` | Frees the tree `v` belongs to. |

A reply is limited to 4 million values; a larger one gives an `InvalidArgs` error, and
`dbus_call_msg` reads it with an iterator.

## Signals and serving objects

| Function | |
|---|---|
| `dbus_on_signal(c: DbusConn*, sender: string, path: string, iface: string, member: string, handler: fn(DbusConn*, DbusValue*, rawptr) -> void, data: rawptr) -> Result<int64, DbusError>` | Calls `handler` with the arguments of each fitting signal; empty strings match anything. |
| `dbus_on_signal_msg(c: DbusConn*, sender: string, path: string, iface: string, member: string, handler: fn(DbusConn*, DbusMsg*, rawptr) -> void, data: rawptr) -> Result<int64, DbusError>` | The same, with the whole message passed to `handler`. |
| `dbus_off_signal(c: DbusConn*, id: int64)` | Removes a handler added by `dbus_on_signal`. |
| `dbus_export(c: DbusConn*, path: string, iface: string, handler: fn(DbusConn*, DbusMsg*, rawptr) -> DbusMsg*, data: rawptr) -> bool` | Routes calls to `iface` on `path` to `handler`, which returns the reply, or 0 for an unknown method. |
| `dbus_unexport(c: DbusConn*, path: string, iface: string)` | Stops serving `iface` on `path`. |
| `dbus_args(m: DbusMsg*) -> DbusValue*` | The arguments of a received message; `m` must outlive the tree. |
| `dbus_reply(call: DbusMsg*, args: DbusArg[..]) -> DbusMsg*` | A method return for `call`. |
| `dbus_new_error(call: DbusMsg*, name: string, text: string) -> DbusMsg*` | An error reply for `call`. |

Handlers run inside `dbus_dispatch`. `org.freedesktop.DBus.Peer.Ping` is answered for every
connection. A signal handler's sender filter works only with a unique name such as
`:1.42`; the bus applies a well-known one.

## In a poll loop

| Function | |
|---|---|
| `dbus_bus_fd(c: DbusConn*) -> int64` | The socket to wait on for input. |
| `dbus_dispatch(c: DbusConn*, timeout_ms: int64) -> int32` | Runs handlers for queued and new messages, waiting up to `timeout_ms` (-1 forever) when none are queued; returns the count, or -1 once disconnected. |
| `dbus_pending(c: DbusConn*) -> bool` | True while read messages wait in the queue. |

Wait on `dbus_bus_fd(c)`, then call `dbus_dispatch(c, 0)`. A blocking call can read
signals while it waits for its reply, so also dispatch while `dbus_pending(c)` is true.

## Messages and iterators

These build and read messages one value at a time, for servers and large replies.

| Function | |
|---|---|
| `dbus_new_call(dest: string, path: string, iface: string, member: string) -> DbusMsg*` | A method call. |
| `dbus_new_signal(path: string, iface: string, member: string) -> DbusMsg*` | A signal. |
| `dbus_new_return(call: DbusMsg*) -> DbusMsg*` | An empty reply to `call`. |
| `dbus_msg_free(m: DbusMsg*)` | Frees a message and closes its descriptors. |
| `dbus_send(c: DbusConn*, m: DbusMsg*) -> Result<uint32, string>` | Sends `m` and returns its serial. |
| `dbus_call_msg(c: DbusConn*, m: DbusMsg*, timeout_ms: int64) -> Result<DbusMsg*, DbusError>` | Sends `m` and waits for the reply message; -1 waits 25 s. |
| `dbus_call_async(c: DbusConn*, m: DbusMsg*, handler: fn(DbusConn*, DbusMsg*, rawptr) -> void, data: rawptr) -> Result<uint32, string>` | Sends `m`; `dbus_dispatch` passes the reply or error to `handler`. |
| `dbus_msg_encode(m: DbusMsg*, serial: uint32) -> Result<string, string>` | The message as bytes, in a block the caller frees. |
| `dbus_msg_parse(p: uint8*, n: int64) -> Result<DbusMsg*, string>` | Checks and parses one message of either byte order. |
| `dbus_put_u8(m: DbusMsg*, v: uint8)` | Appends a byte; `dbus_put_bool`, `_i16`, `_u16`, `_i32`, `_u32`, `_i64`, `_u64` and `_f64` work the same way. |
| `dbus_put_str(m: DbusMsg*, s: string)` | Appends a string; `dbus_put_path` and `dbus_put_sig` append a path and a signature. |
| `dbus_put_fd(m: DbusMsg*, fd: int64)` | Appends a duplicate of `fd`. |
| `dbus_open_array(m: DbusMsg*, elem: string)` | Starts an array of `elem`, such as `"s"` or `"{{sv}"` (a literal `{` in Mettle is `{{`). |
| `dbus_open_struct(m: DbusMsg*)` | Starts a struct. |
| `dbus_open_dict(m: DbusMsg*)` | Starts a dict entry inside an array. |
| `dbus_open_variant(m: DbusMsg*, sig: string)` | Starts a variant holding one value of type `sig`. |
| `dbus_end(m: DbusMsg*)` | Ends the innermost open container. |
| `dbus_iter(m: DbusMsg*) -> DbusIter` | A reader at the start of the body. |
| `dbus_iter_type(it: DbusIter*) -> int32` | The type code at the cursor, or 0 at the end. |
| `dbus_iter_sig(it: DbusIter*) -> string` | The complete type at the cursor, such as `"a{sv}"`. |
| `dbus_iter_ok(it: DbusIter*) -> bool` | False once a read on this message asked for the wrong type. |
| `dbus_get_u32(it: DbusIter*) -> uint32` | Reads a `uint32`; `dbus_get_u8`, `_bool`, `_i16`, `_u16`, `_i32`, `_i64`, `_u64` and `_f64` work the same way. |
| `dbus_get_str(it: DbusIter*) -> string` | Reads a string, path or signature. |
| `dbus_get_fd(it: DbusIter*) -> int64` | Reads a file descriptor, duplicated, or -1. |
| `dbus_enter(it: DbusIter*) -> DbusIter` | A reader inside the container at the cursor; the cursor moves past it. |
| `dbus_skip(it: DbusIter*)` | Moves past one value. |
| `dbus_sig_valid(s: string) -> bool` | True for a valid signature. |
| `dbus_path_valid(s: string) -> bool` | True for a valid object path. |
