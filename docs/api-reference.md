# dmcurl API Reference

Declarations: `include/dmcurl.h`. libcurl names: `include/dmcurl_compat.h`.

## Results

`dmcurl_code_t` uses libcurl's `CURLcode` numbers: `OK` 0, `UNSUPPORTED_PROTOCOL` 1,
`FAILED_INIT` 2, `URL_MALFORMAT` 3, `COULDNT_CONNECT` 7, `PARTIAL_FILE` 18,
`HTTP_RETURNED_ERROR` 22, `WRITE_ERROR` 23, `OUT_OF_MEMORY` 27, `OPERATION_TIMEDOUT` 28,
`SSL_CONNECT_ERROR` 35, `ABORTED_BY_CALLBACK` 42, `BAD_FUNCTION_ARGUMENT` 43,
`TOO_MANY_REDIRECTS` 47, `UNKNOWN_OPTION` 48, `SEND_ERROR` 55, `RECV_ERROR` 56,
`PEER_FAILED_VERIFICATION` 60.

dmhttp's local errors map as: URL -> URL_MALFORMAT, TIMEOUT -> OPERATION_TIMEDOUT,
REDIRECT -> TOO_MANY_REDIRECTS, TRUNCATED -> PARTIAL_FILE, CANCELLED -> ABORTED_BY_CALLBACK,
TRANSPORT -> COULDNT_CONNECT (before a status line) or RECV_ERROR, TLS -> PEER_FAILED_VERIFICATION
(certificate, hostname or time) or SSL_CONNECT_ERROR, everything else -> RECV_ERROR.
An HTTP status of 4xx/5xx is *not* an error unless `FAILONERROR` is set; the body is delivered.

## Options (`dmcurl_easy_setopt`)

| Option | Value | Notes |
|--------|-------|-------|
| `URL` | `const char*` | copied; `http://` and `https://` only |
| `WRITEFUNCTION` | `size_t (*)(void*, size_t, size_t, void*)` | return less than given to abort (`WRITE_ERROR`) |
| `WRITEDATA` | `void*` | passed to the write function |
| `FOLLOWLOCATION` | long | 0 returns the 3xx response as is |
| `MAXREDIRS` | long | capped at 16; -1 means 16 |
| `TIMEOUT` | long seconds | whole transfer; 0 = default 300 s |
| `FAILONERROR` | long | status >= 400 -> `HTTP_RETURNED_ERROR`, body not delivered |
| `CAINFO` | `const char*` | PEM bundle for HTTPS, copied; default `DMCURL_DEFAULT_CA_FILE` |

`USERAGENT`, `NOPROGRESS`, `NOSIGNAL`, `CONNECTTIMEOUT`: accepted, ignored.

## Information (`dmcurl_easy_getinfo`)

`RESPONSE_CODE` (`long*`): the final status, 0 before a status line arrived.

## Platform (`dmcurl_set_platform`)

`dmcurl_platform_t` is dmhttp's connector contract plus an adapter lifecycle, a
blocking `wait` and an entropy callback; see the header for the exact semantics.
The scripted platform in `tests/dmcurl_test.c` is a complete minimal example.
Callback pointers stored in the structure must be GOT-safe in a module.

## Threading

A handle must not be used by two threads at once. The platform is global; do not
call `dmcurl_set_platform()` while a transfer runs (it returns `FAILED_INIT`).
