# Online networking

Online play uses the phone's internet connection. The game's Windows calls are
implemented in `App/Core/TMNFWin32.c` (Winsock 2 and WinINet) with the blocking
HTTP/TLS/DNS engine in `App/Core/TMNFNet.c/.h`.

## Winsock 2 (WS2_32)

- Each Win32 socket handle owns a non-blocking BSD socket in
  `g_ws2_sockets` (64 slots, handles `0x7F00D000+`). TCP connect is
  asynchronous (`WSAEWOULDBLOCK` / `WSAEINPROGRESS`); completion is detected
  with `poll()` and `SO_ERROR` in `select`, `getsockopt(SO_ERROR)` and the
  next I/O call.
- `select` evaluates the Win32 `fd_set` layout with a zero-timeout poll and
  marks read ready (data, EOF, listener accept), write ready (connected or
  connect failed) and exception ready (connect error).
- TCP sends queue into a per-socket buffer (flushed on send and select);
  receives read straight into guest memory. UDP uses `sendto`/`recvfrom` with
  automatic ephemeral bind. `WSARecv`/`WSASend` scatter/gather the WSABUF
  list. `ioctlsocket` supports `FIONBIO` and `FIONREAD`.
- `gethostbyname` uses the system resolver through `tmnf_net_resolve_ipv4()`
  (with a small cache). `localhost` is 127.0.0.1; `tmnf` and the local host
  name resolve to the current LAN IPv4 address. `GetAdaptersInfo`,
  `GetNetworkParams` and `GetIpAddrTable` report that address from
  `getifaddrs()` (Wi-Fi/cellular interface, 127.0.0.1 fallback).
- The game polls sockets with `select` and `Sleep`; the guest thread
  scheduler yields between calls so frames keep running.

## WinINet (WININET.dll)

- Handle table `g_wininet` follows the Win32 model: session (InternetOpen),
  connect (InternetConnect), request (HttpOpenRequest / InternetOpenUrl).
  Callbacks are inherited down the parent chain or set per handle with
  InternetSetStatusCallback / INTERNET_OPTION_CALLBACK.
- `HttpOpenRequestA` queues `INTERNET_STATUS_HANDLE_CREATED` (60) when a
  callback and context are set; `HttpSendRequestA` starts the worker request
  and, in async mode (INTERNET_FLAG_ASYNC on the session or request), returns
  FALSE with `ERROR_IO_PENDING` (997). `InternetCloseHandle` queues
  `INTERNET_STATUS_HANDLE_CLOSING` (70).
- `tmnf_win32_pump_messages()` runs `wininet_pump()` before every game frame
  step: it collects finished HTTP jobs, queues
  `INTERNET_STATUS_REQUEST_COMPLETE` (100) with `INTERNET_ASYNC_RESULT`
  (`dwResult`, `dwError`) and calls the game's status callback through
  `tmnf_core_call_guest()` (5 arguments).
- `Sleep`/`SleepEx` also pump finished HTTP jobs and wait 2 ms while a request
  is still running, so an async request can complete inside a startup wait
  loop (the TMNF launcher's update check) instead of on the next frame.
- `HttpQueryInfoA/W` supports status code/text, raw headers, content type,
  length, range, location and the standard header query levels, including
  `HTTP_QUERY_FLAG_NUMBER`. `InternetReadFile`/`InternetReadFileExA/W` stream
  the response body; `InternetQueryDataAvailable` reports the remaining bytes.
- `HttpSendRequestA/W` in synchronous mode (no async flag) waits for the job
  (20 s timeout) and returns TRUE/FALSE with the HTTP result; request bodies
  are sent as `lpOptional` bytes. Response bodies are capped at 48 MB.

## HTTP/TLS worker (TMNFNet.c)

- `tmnf_net_http_start()` copies the method, URL, header block and body and
  runs the request on a detached worker thread (1 MB stack).
- Plain HTTP uses a blocking socket with 15 s send/receive timeouts. HTTPS uses
  mbedTLS 2.28.9 with `MBEDTLS_SSL_PROTO_TLS1` (minimum TLS 1.0) and no
  certificate verification, because the Nadeo master server certificates are
  self-signed and expired (2012). Entropy comes from `arc4random_buf` on Apple
  platforms.
- Requests always add `Host`, `User-Agent` (the session agent or GameBox),
  `Accept-Encoding: identity`, `Connection: close` and `Content-Length` when a
  body is present. Redirects (301/302/303/307/308) are followed up to 5 times
  unless `INTERNET_FLAG_NO_AUTO_REDIRECT` is set; 303 and 301/302 POST become
  GET. 1xx interim responses are skipped. Chunked responses are decoded.
- Jobs are reference counted: the WinINet request holds one reference and the
  worker holds one, so closing a request or resetting the Win32 state never
  frees memory still used by a worker. Results carry the status, status text,
  final URL, lower-case header list, body and a WinINet error code (12002
  timeout, 12005 bad URL, 12007 DNS, 12029 connect/TLS, 12030 empty/big
  response, 12152 malformed response).

## Build

`scripts/build_mbedtls.sh` fetches mbedTLS 2.28.9 (the same version and legacy
TLS 1.0/RC4 config as the upstream tmnf-wasm relay), builds
`NetBuild/iphoneos/libmbedtls.a` (arm64) and
`NetBuild/iphonesimulator/libmbedtls.a` (arm64 + x86_64), and copies the
headers to `NetBuild/include`. CI caches `NetBuild/` and runs the script before
`xcodegen generate`. `project.yml` adds `NetBuild/include` to the header search
path and `-lmbedtls` to `OTHER_LDFLAGS`. `NetBuild/` is generated output.

## Tests and logs

- `tmnf_win32_ws2_self_test` (AppTests/Win32Ws2Tests.swift) runs real loopback
  TCP (bind/listen/accept, non-blocking connect/select, WSASend/WSARecv,
  send/recv, peer name) and UDP (sendto/recvfrom), plus localhost/local host
  resolution and an invalid-name failure.
- `tmnf_win32_wininet_self_test` (AppTests/Win32WinInetTests.swift) runs a
  loopback HTTP server inside the test, checks async HANDLE_CREATED /
  REQUEST_COMPLETE / HANDLE_CLOSING callbacks (captured without re-entering the
  interpreter), status/header queries, reading the body in pieces, and a
  synchronous POST.
- Log lines: `WS2_32 socket/bind/listen/connect/accept/closesocket/connected`,
  DNS lookups with the resolved IP, `WS2_32 io sockets=... tx_bytes=... rx_bytes=...`
  every 5 s while data moves, and `WININET Internet...`, `WININET Http...`,
  `WININET HTTP <METHOD> <url> -> <status> (<bytes>)` or `ERR <code> <msg>`.
  Request URLs are logged without query strings; headers and bodies (which can
  contain the Nadeo account password) are never logged.
- No online server is contacted by the tests; they need only loopback.
