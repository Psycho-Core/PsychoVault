# P4 - Network service: status

Started 2026-11-29. This file records, per step, what exists, what evidence backs it, and what is open. A
step is not "done" here unless a test says so; Windows-only behaviour is marked as such.

## What existed before P4 began (audited, not new)

HTTP/1.1 over a socket with chunked transfer, `Content-Length` checks and keep-alive framing
(`platform/Psycho_transport.cpp`), a SOCKS5 and HTTP CONNECT tunnel with a fail-closed rule, Schannel TLS
(`platform/Psycho_tls.cpp`, Windows only), WinHTTP for the direct path (`platform/Psycho_network.cpp`),
HSTS recording (`engine/Psycho_security.cpp`), a cookie jar (`engine/Psycho_cookies.cpp`), five-hop redirects
in the tunnel path. Everything the direct path fetches asked for `Accept-Encoding: identity`.

## Steps

| Step | Status | Evidence | Open |
|---|---|---|---|
| S100 DNS | not started | the tunnel path never resolves (the proxy does); WinHTTP resolves on the direct path | policy, TTL cache, IPv4/IPv6 preference, hosts file, failure modes |
| S101 HTTP/1.1 | existing code, unaudited | Linux tests for fixed, chunked, until-close and broken framing | request builder review, keep-alive pool, per-request timeouts, cancellation |
| S102 decoding | **started: gzip, deflate, zlib** | `engine/Psycho_encoding.*`, 31 checks with vectors made by Python's zlib (stored, fixed, dynamic, multi-member, empty, damaged, truncated at six points, a 229-byte 200 KB bomb); four checks through the real tunnel transport | brotli; charset detection; the direct (WinHTTP) path still sends `identity` |
| S103-S113 | not started | | |

## Decisions

- The tunnel path now asks for `gzip, deflate` and undoes the encoding itself, against the same size limit
  as any body. A body it cannot undo (including `br`, which it does not offer) fails the request with the
  encoding named. Nothing is passed through still compressed.
- The WinHTTP path keeps `identity` until its decompression has a Windows test; the decoder is shared and
  tested, but I will not change a path I cannot run here without a run that proves it.
