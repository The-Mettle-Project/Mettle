# The client

```mettle
import "fetch/fetch";
```

## FetchClient

```mettle
var c: FetchClient;
fetch_client_init(&c);
// set fields
fetch_client_free(&c);
```

| Field | Default | Meaning |
|---|---|---|
| `timeout_ms` | 30000 | The most one request may take, redirects included. 0 means no limit. |
| `max_body` | 64 MiB | The most body bytes taken. It applies to the bytes on the wire and again to the decoded bytes. |
| `max_redirects` | 10 | How many redirects to follow. 0 follows none. |
| `allow_downgrade` | 0 | 1 lets a redirect go from https to http. |
| `decompress` | 1 | 1 asks for gzip and deflate and decodes them. |
| `keep_alive` | 1 | 1 keeps connections for reuse. |
| `jar` | none | An `FetchCookieJar*`. When set, cookies are stored and sent. |
| `pool` | | Limits of the idle pool, below. |
| `tls` | | https settings, below. |

Counters you can read: `dials` (connections opened), `reuses` (requests sent on a kept connection) and `retries`.

## Requests

```mettle
fetch_client_get(c, arena, url) -> Result<FetchReply*, string>
fetch_client_request(c, arena, verb, url, headers, nheaders, body) -> Result<FetchReply*, string>
```

The URL is `http://` or `https://`. `headers` are extra request headers (`HttpHeader` from `std/http`). The client adds `Host`, `Content-Length`, `Accept-Encoding` and `Cookie`; a header of yours with the same name replaces the client's. Passing `Content-Length`, `Transfer-Encoding` or `Connection` is an error.

The error is a short message. For a failed connection or handshake it ends with the reason.

```mettle
export struct FetchReply {
  status: int32;
  nheaders: int32;
  reason: string;
  headers: HttpHeader*;
  body: string;       // a zero byte follows it, not counted in the length
  url: string;        // the URL that answered, after redirects
  redirects: int32;   // how many were followed
  reused: int32;      // 1 when a kept connection carried the final request
}
```

Look headers up with `http_header` and `http_header_find` from `std/http`.

## Connection reuse

After a response the connection goes back to the pool when HTTP/1.1 allows it. The pool is keyed by scheme, host and port.

| `c.pool` field | Default | Meaning |
|---|---|---|
| `max_idle_per_host` | 4 | Idle connections per scheme, host and port. The oldest goes first. |
| `max_idle_total` | 32 | Idle connections in all. The oldest goes first. |
| `idle_timeout_ms` | 30000 | An idle connection older than this is closed. |

`fetch_client_prune(&c)` closes the old idle connections without sending a request, and `fetch_client_free` closes them all. When a kept connection is closed by the server before any byte of the answer arrives, GET, HEAD, PUT, DELETE, OPTIONS and TRACE are sent once more on a new connection.

## Redirects

A response with status 301, 302, 303, 307 or 308 and a `Location` is followed up to `max_redirects`; more is the error `too many redirects`.

| Status | The next request |
|---|---|
| 303 | GET with no body (HEAD stays HEAD) |
| 301, 302 | GET with no body if it was a POST; otherwise the same method and body |
| 307, 308 | the same method and body |

When the body is dropped, `Content-Type`, `Content-Encoding` and `Content-Language` go with it. `Authorization`, `Proxy-Authorization` and a `Cookie` header you passed are not sent when the host or port changes. A redirect from https to http is an error unless `allow_downgrade` is 1. `fetch_url_resolve` in `fetch/redirect` resolves a `Location` against the request URL.

## gzip and deflate

With `decompress` on, the request carries `Accept-Encoding: gzip, deflate` and a gzip or deflate response is decoded. The decoded body may not pass `max_body` (`body too large`). Other codings are returned as they came, and so is any response to a request with your own `Accept-Encoding`.

## https

`https://` URLs use mtls: the certificate is checked and the URL's host is the name checked and the SNI sent. ALPN offers `http/1.1`.

| `c.tls` field | Default | Meaning |
|---|---|---|
| `roots` | system | An `MtlsRoots*` to trust instead of the system's store. |
| `insecure` | 0 | 1 turns every certificate check off. For tests only. |

Set both before the first https request.

## Error codes

`fetch/error` adds these to the `HTTP_ERR_*` codes of `std/http`. `fetch_client_error_text(code)` gives the words.

| Code | Text |
|---|---|
| `FETCH_CLIENT_ERR_REDIRECTS` | too many redirects |
| `FETCH_CLIENT_ERR_DOWNGRADE` | redirect from https to http refused |
| `FETCH_CLIENT_ERR_LOCATION` | bad redirect location |
| `FETCH_CLIENT_ERR_ENCODING` | bad gzip or deflate data |
| `FETCH_CLIENT_ERR_SCHEME` | not an http URL |
| `FETCH_CLIENT_ERR_HANDSHAKE` | TLS handshake failed |
| `FETCH_CLIENT_ERR_CERT` | certificate refused |

## FetchStream

`fetch/stream` defines `FetchStream`: a context pointer, read, write and close functions, and a socket to poll (`fd`, or -1). `read` and `write` return a count, 0 at the end of the stream, or a negative error. `fetch_stream_plain(fd)` wraps a socket.
