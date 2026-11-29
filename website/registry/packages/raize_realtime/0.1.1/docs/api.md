# raize_realtime API

Exported functions by module. Import a module as `import "raize_realtime/<module>";`.

## channel/channel

- `rz_chan_router_new(hub: RzHub*, max_members: int32) -> RzChanRouter*` Creates a channel router on `hub`.
- `rz_chan_router_free(r: RzChanRouter*)` Frees the router.
- `rz_chan_define(r: RzChanRouter*, pattern: string, join: fn(RzChanCtx*, string) -> int32, handle_in: fn(RzChanCtx*, string, string) -> int32, leave: fn(RzChanCtx*) -> void) -> int32` Declares a channel for a topic pattern ("room:*" or an exact topic).
- `rz_chan_upgrade(ctx: RzContext*, r: RzChanRouter*) -> int32` Route handler body for the channel socket endpoint.
- `rz__chan_upgrade_at(ctx: RzContext*, r: RzChanRouter*, path: string) -> int32` app (the Signal socket, DECISIONS F5).

## channel/members

- `rz_chan_find(r: RzChanRouter*, sock: int64, topic: string) -> int32`
- `rz_chan_free_slot(r: RzChanRouter*) -> int32`
- `rz_chan_ctx(r: RzChanRouter*, sock: int64, topic: string, join_ref: string, state: rawptr) -> RzChanCtx` A context for member `i` (or for a not-yet-joined slot when `i` < 0).
- `rz_chan_remove(r: RzChanRouter*, i: int32)` Calls leave and frees the member's strings.
- `rz_chan_conn(ctx: RzChanCtx*) -> RzConn*` The request that opened this member's socket: cookies, peer address and the user a guard set, copied on the worker at upgrade time.
- `rz_chan_reply_json(ctx: RzChanCtx*, json: string)` Sets the JSON body of the reply to the event being handled (join or handle_in).
- `rz_chan_push(ctx: RzChanCtx*, event: string, payload: string) -> int32` Pushes an event to this member only.
- `rz_chan_broadcast(r: RzChanRouter*, topic: string, event: string, payload: string) -> int32` Broadcasts to every member of `topic` (hub thread).
- `rz_chan_broadcast_from(ctx: RzChanCtx*, event: string, payload: string) -> int32` Broadcasts to every member of the context's topic except the sender.
- `rz_chan_post_broadcast(r: RzChanRouter*, topic: string, event: string, payload: string) -> bool` Broadcast from any thread: copies the strings and runs on the hub thread.

## channel/wire

- `rz_chan_decode(text: string, arena: RzArena*, out: RzChanMsg*) -> bool` Decodes one message.
- `rz_chan_encode(b: RzBuf*, join_ref: string, ref: string, topic: string, event: string, payload: string)` Appends [join_ref, ref, topic, event, payload].
- `rz_chan_reply(b: RzBuf*, m: RzChanMsg*, status: string, response: string)` Appends the reply to `m`: status "ok" or "error", response a raw JSON value (empty means {}).

## hub/hub

- `rz_hub_new(opts: RzHubOpts) -> RzHub*`
- `rz_hub_start(hub: RzHub*) -> int32` Starts the hub thread.
- `rz_hub_stop(hub: RzHub*)` Closes every socket (1001), stops the thread and joins it.
- `rz_hub_free(hub: RzHub*)`
- `rz_hub_open_count(hub: RzHub*) -> int32` Number of open sockets (approximate from other threads).
- `rz_hub_upgrade(ctx: RzContext*, hub: RzHub*, handler: RzHubHandler*) -> int32` Accepts the current request as a WebSocket for `handler`, or answers the refusal (400/405/426, or 503 when the hub is full or stopped).
- `rz_hub_upgrade_with(ctx: RzContext*, hub: RzHub*, handler: RzHubHandler*, arg: rawptr, drop: fn(rawptr) -> void) -> int32` rz_hub_upgrade with a per-socket argument: on_open receives `arg` instead of the handler pointer (channels pass the socket's RzConn this way).
- `rz_hub_send(hub: RzHub*, sock: int64, text: string) -> int32`
- `rz_hub_broadcast(hub: RzHub*, text: string) -> int32`
- `rz_hub_close(hub: RzHub*, sock: int64, code: int32)`
- `rz_hub_post_send(hub: RzHub*, sock: int64, text: string) -> bool`
- `rz_hub_post_broadcast(hub: RzHub*, text: string) -> bool`
- `rz_hub_post_close(hub: RzHub*, sock: int64, code: int32) -> bool`
- `rz_hub_post_call(hub: RzHub*, fn_: fn(RzHub*, rawptr) -> void, arg: rawptr) -> bool` Runs fn_(hub, arg) on the hub thread.

## hub/loop

- `rz_hub_now_ms() -> int64` Monotonic milliseconds, for idle timeouts only.
- `rz_hub_slot_of(hub: RzHub*, sock: int64) -> RzHubSlot*`
- `rz_hub_send_op(hub: RzHub*, sock: int64, opcode: int32, payload: string) -> int32` Hub-thread send.
- `rz_hub_broadcast_op(hub: RzHub*, opcode: int32, payload: string) -> int32` Hub-thread broadcast to every open socket.
- `rz_hub_close_sock(hub: RzHub*, sock: int64, code: int32)` Hub-thread close: queue a close frame, wait for the peer's reply.
- `rz_hub_thread_main(arg: cstring) -> uint32` CreateThread entry.

## hub/types

- `rz_hub_opts_default() -> RzHubOpts`
- `rz_hub_sock_slot(sock: int64) -> int32`
- `rz__hub_drop(drop: fn(rawptr) -> void, arg: rawptr)` hub/hub, hub/loop.

## poll/poll

- `rz_poll_free(p: RzPoll*)`
- `rz_poll_new(ring_cap: int32) -> RzPoll*` Creates the poller with a mailbox of `ring_cap` messages.
- `rz_poll_add(p: RzPoll*, fd: int64, events: int32, tag: int64) -> int64` Registers fd with an event mask and a tag (> 0).
- `rz_poll_mod(p: RzPoll*, fd: int64, events: int32, tag: int64) -> int64`
- `rz_poll_del(p: RzPoll*, fd: int64) -> int64`
- `rz_poll_wait(p: RzPoll*, timeout_ms: int32) -> int32` Waits up to timeout_ms (-1 = forever).
- `rz_poll_event(p: RzPoll*, i: int32) -> RzPollEvent`
- `rz_poll_post(p: RzPoll*, msg: RzPollMsg) -> bool` Posts a message from any thread and wakes the loop.
- `rz_poll_take(p: RzPoll*, out: RzPollMsg*) -> bool` Takes the oldest message (loop thread).

## poll/sys

- `rz_sys_close(fd: int64) -> int64`
- `rz_sys_set_nonblock(fd: int64) -> int64`
- `rz_sys_accept_nb(listen_fd: int64) -> int64` Accepts one connection as a nonblocking, close-on-exec socket.
- `rz_sys_recv(fd: int64, p: uint8*, n: int64) -> int64`
- `rz_sys_send(fd: int64, p: uint8*, n: int64) -> int64` send with MSG_NOSIGNAL: a peer that went away is -EPIPE, not SIGPIPE.
- `rz_sys_epoll_create() -> int64`
- `rz_sys_get_u32(p: uint8*) -> int64`
- `rz_sys_get_u64(p: uint8*) -> int64`
- `rz_sys_epoll_ctl(ep: int64, op: int64, fd: int64, events: int32, tag: int64) -> int64`
- `rz_sys_epoll_wait(ep: int64, raw: uint8*, max: int32, timeout_ms: int32) -> int64` Waits into `raw` (max * 12 bytes).
- `rz_sys_eventfd() -> int64`
- `rz_sys_eventfd_signal(fd: int64) -> int64` Adds 1 to the eventfd counter.
- `rz_sys_eventfd_drain(fd: int64) -> int64` Resets the eventfd counter to 0 (nonblocking: -EAGAIN when already 0).

## ws/conn

- `rz_ws_conn_new(max_msg: int64, on_message: fn(rawptr, int32, string) -> int32, ctx: rawptr) -> RzWsConn*`
- `rz_ws_conn_free(c: RzWsConn*)`
- `rz_ws_conn_done(c: RzWsConn*) -> bool`
- `rz_ws_conn_close(c: RzWsConn*, code: int32, reason: string)` Server-initiated close: queue the close frame, then wait for the peer's.
- `rz_ws_conn_send(c: RzWsConn*, opcode: int32, payload: string) -> int32`
- `rz_ws_conn_send_text(c: RzWsConn*, s: string) -> int32`
- `rz_ws_conn_feed(c: RzWsConn*, p: uint8*, n: int64) -> int32` Feeds bytes read from the socket.
- `rz_ws_conn_wrote(c: RzWsConn*, n: int64)` Marks `n` bytes of c->out as written to the socket.

## ws/frame

- `rz_ws_opcode_is_control(op: int32) -> bool`
- `rz_ws_frame_parse(p: uint8*, n: int64, max_payload: int64, from_client: bool, out: RzWsFrame*) -> int32` Parses one frame header from p[0..n].
- `rz_ws_unmask(p: uint8*, n: int64, mask: uint8*, phase: int64) -> int64` XORs n bytes in place with the 4-byte key, starting at key offset `phase` (so a payload can be unmasked in pieces).
- `rz_ws_frame_head(fin: bool, opcode: int32, len: int64, out: uint8*, cap: int64) -> int64` Writes an unmasked (server) frame head for `len` payload bytes into out (RZ_WS_MAX_HEAD bytes suffice).
- `rz_ws_frame_append(b: RzBuf*, opcode: int32, payload: string) -> int64` Appends one complete, unfragmented server frame to `b`.
- `rz_ws_close_code_ok(code: int32) -> bool` A close code a peer may send (RFC 6455 §7.4): 1000-1003, 1007-1014 and the 3000-4999 registered/private ranges.
- `rz_ws_close_code(p: uint8*, n: int64) -> int32` Reads the status code from an (unmasked) close payload: 1005 when empty, -1 when malformed (one byte, or a code that is not allowed on the wire).
- `rz_ws_close_append(b: RzBuf*, code: int32, reason: string) -> int64` Appends a close frame carrying `code` and a reason (truncated so the payload stays within 125 bytes).

## ws/handshake

- `rz_ws_key_ok(key: string) -> bool` A client key is the base64 of exactly 16 bytes: 22 alphabet characters followed by "==".
- `rz_ws_accept_key(key: string, out: uint8*, cap: int64) -> string` Sec-WebSocket-Accept for `key`: base64(sha1(key + GUID)).
- `rz_ws_check_headers(verb: string, items: RzHeader*, count: int32) -> int32` Decides an upgrade from the verb and headers.
- `rz_ws_check_upgrade(req: RzRequest*) -> int32`
- `rz_ws_refuse(res: RzResponse*, status: int32) -> int32` Builds the refusal for a status from rz_ws_check_upgrade into `res`.
- `rz_ws_write_101(key: string, protocol: string, out: RzBuf*) -> int64` Appends the 101 head for `key` (already checked) to `out`.

## ws/sha1

- `rz_sha1(p: uint8*, n: int64, out: uint8*) -> int32` Hashes n bytes at p into out[0..20].

## ws/utf8

- `rz_utf8_reset(v: RzUtf8*)`
- `rz_utf8_feed(v: RzUtf8*, p: uint8*, n: int64) -> bool` Feeds n bytes.
- `rz_utf8_finish(v: RzUtf8*) -> bool` True when the input so far ended on a code point boundary.
- `rz_utf8_valid(p: uint8*, n: int64) -> bool` One-shot check of a whole buffer.
