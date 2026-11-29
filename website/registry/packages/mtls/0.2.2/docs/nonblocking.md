# Non-blocking use

`MtlsConn` never touches a socket. It holds a queue of bytes received and a queue of bytes to send, and your event loop moves them between the queues and the socket.

| Step | Call |
|---|---|
| What does the connection need? | `mtls_conn_wants(c)`: `MTLS_WANT_READ`, `MTLS_WANT_WRITE`, both, or 0 |
| Socket readable | `mtls_conn_in_space(c, &p)` gives room; read into it; `mtls_conn_in_commit(c, n)` |
| Socket writable | `mtls_conn_out_peek(c, &p)` gives bytes; write some; `mtls_conn_out_done(c, n)` |
| Handshake finished? | `mtls_conn_handshaking(c)` is false and `mtls_conn_error(c)` is 0 |
| Application data in | `mtls_conn_read(c, buf, cap)`: count, 0 at a clean end, `MTLS_E_WANT_IO` for "wait" |
| Application data out | `mtls_conn_write(c, p, n)`, then flush when writable |
| Close | `mtls_conn_close(c)`, flush, `mtls_conn_free(c)` |

`mtls_conn_feed(c, p, n)` and `mtls_conn_take_out(c, buf, cap)` copy instead.

A connection that holds unread application data stops taking input until you read it.

## MtlsNb

`MtlsNb` (src/tls/nb.mettle) does the moving for you on a non-blocking socket; its calls are listed in [API.md](API.md). `MTLS_NB_READ` is 1 and `MTLS_NB_WRITE` is 4, the same as `ALPH_IO_IN` and `ALPH_IO_OUT`, `ALPH_RX_READ` and `ALPH_RX_WRITE`, and `EPOLLIN` and `EPOLLOUT`, so the mask goes straight into those APIs. An `MtlsNb` belongs to one thread or one actor at a time.

## With alph actors

Run each connection in its own session actor and set an exit hook so a session that stops early frees its TLS state. alph owns the socket (`owns_fd` stays false) and closes it after the hook. [examples/alph_echo](../examples/alph_echo) is the complete program.

```mettle
struct Session { h: int64; tls: MtlsNb; started: bool; }

fn session_exit(ctx: AlphCtx*, reason: int64) -> int64 {
  var s: Session* = (Session*)ctx->state;
  if (s->started) { mtls_nb_close(&s->tls); }   // runs on every exit, crash included
  return 0;
}

fn session(ctx: AlphCtx*, m: AlphMsg*) -> int64 {
  var s: Session* = (Session*)ctx->state;
  if (m->tag == ALPH_TAG_IO_GIVEN) {
    s->h = m->ref;
    alph_on_exit(ctx, &session_exit);
    if (mtls_nb_server(&s->tls, alph_io_fd(ctx, s->h), &g_cfg) != MTLS_OK) { return alph_stop(ctx, ALPH_NORMAL); }
    s->started = true;
    alph_io_arm(ctx, s->h, mtls_nb_wants(&s->tls));
    return ALPH_CONTINUE;
  }
  if (m->tag != ALPH_TAG_IO) { return ALPH_CONTINUE; }
  if (mtls_nb_pump(&s->tls) != MTLS_OK) { return alph_stop(ctx, ALPH_NORMAL); }
  if (!mtls_nb_handshaking(&s->tls)) {
    // mtls_nb_read until MTLS_E_WANT_IO; answer with mtls_nb_write
  }
  var ev: int64 = mtls_nb_wants(&s->tls);
  if (ev == 0) { return alph_stop(ctx, ALPH_NORMAL); }
  alph_io_arm(ctx, s->h, ev);
  return ALPH_CONTINUE;
}
```

## With alph/sched/exec tasks

A task waits for its socket with `alph_task_on_ready` and continues in a new task when it is ready:

```mettle
fn tls_step(tc: AlphTaskCtx*, arg: int64) -> int64 {
  var s: Session* = (Session*)arg;
  if (mtls_nb_pump(&s->tls) == MTLS_OK) {
    // read and write as above
    var ev: int64 = mtls_nb_wants(&s->tls);
    if (ev != 0) {
      alph_task_on_ready(tc, s->tls.fd, ev, arg, &tls_step);
      return 0;
    }
  }
  alph_rx_remove(alph_task_reactor(tc), s->tls.fd);   // before the socket closes
  s->tls.owns_fd = true;
  mtls_nb_close(&s->tls);
  free(s);
  return 0;
}
```

mtls calls use only the effects alph handlers and tasks allow (`with alloc, syscall, asm`).
