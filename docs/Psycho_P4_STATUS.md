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
| S100 DNS | **started: the policy module, not yet in the request path** | `platform/Psycho_dns.*`, 34 checks with a fake system resolver: IPv4/IPv6 literal parsing and canonical text (compression, embedded IPv4, every malformed form I could think of), host-name validation, hosts-file parsing, literal and hosts answers that never reach the system resolver, TTL cache, negative cache, timeouts not cached, family alternation and preferences, a cache bound, and `dns.remote` for proxied names | nothing calls it yet: the tunnel path resolves only the proxy, through `getaddrinfo` in `Socket::connect_to`, and the direct path is WinHTTP, which resolves for itself. It becomes live when S101 builds my own direct client. The real hosts file is not read yet; no Windows test of the system seam |
| S101 HTTP/1.1 | **started: client, pool, checks, retry, deadline (not yet used by the browser)** | `platform/Psycho_http_client.*` and a patched `http_exchange`; 38 checks with scripted connections: request validation (method, path, header injection, owned headers), keep-alive over three requests on one connection, connection ends on `Connection: close`, HTTP/1.0 and bytes beyond the body, chunked with trailers, 100/103 interim answers skipped, a GET retried once on a stale pooled connection and a POST not, dead and expired idle connections, per-host and total idle caps, a whole-exchange deadline, cancel | nothing in the browser calls the client yet (the direct path is still WinHTTP); no concurrency cap per host (only idle caps); the real connector (DNS, socket, TLS) is compiled, never run; 'Expect: 100-continue' on uploads is not sent; HTTP/1.0 request-line and obs-fold headers are not handled; found and fixed here: interim 1xx answers were treated as the final response |
| S102 decoding | **started: gzip, deflate, zlib** | `engine/Psycho_encoding.*`, 31 checks with vectors made by Python's zlib (stored, fixed, dynamic, multi-member, empty, damaged, truncated at six points, a 229-byte 200 KB bomb); four checks through the real tunnel transport | brotli; charset detection; the direct (WinHTTP) path still sends `identity` |
| S103 redirects, retries, auth | **started: redirect and auth follower (not yet used by the browser)** | `platform/Psycho_redirect.*`, `platform/Psycho_auth.*`; 48 checks: MD5 (RFC 1321 vectors) and SHA-256, Digest against the RFC 2617 and RFC 7616 worked examples (MD5 and SHA-256, qop=auth, the no-qop form, `auth-int` refused, unknown algorithms refused), challenge parsing (quoted commas, escaped quotes, several schemes in one field, token68, garbage), strongest-scheme choice; redirects: 301/302/303 turn POST into GET, 307/308 keep method and body, HEAD stays HEAD, Authorization/Cookie/Proxy-Authorization and listed headers stripped across origins (including a port change), https-to-http flagged, loops, a 20-hop cap, `javascript:`/`data:`/`file:`/`ftp:` targets refused, a 3xx with no Location shown as sent; auth: Basic once with a prompt, rejected credentials reported, no prompt wired or declined leaves the 401, Basic over http refused unless allowed, Digest with a fixed client nonce, a stale nonce answered without asking again, Negotiate-only left alone, credentials not carried to another origin | no proxy authentication yet (S109); no auth cache across requests (every protected URL asks again); no `Retry-After`/503 retry; NTLM and Negotiate are not attempted; a Digest `userhash` and `-sess` algorithms are refused; found and fixed: a test held pointers to streams that had already been destroyed |
| S104 TLS (Schannel) | existing code, not audited | handshake with SNI and certificate checking in `platform/Psycho_tls.cpp` (Windows only; Linux builds refuse https) | ALPN, session reuse, pinning hooks, the error taxonomy from the handshake (needs `tls.*` codes produced), a TLS version floor |
| S111 error taxonomy | **done as a module; not yet shown to the user** | `platform/Psycho_net_errors.*`; 28 codes each with a stage, title, plain sentence (host named, stage named) and whether a reload can help; free-text transport errors classified onto the same codes; 94 checks | the error page does not call it yet; the network layer does not yet produce every code (`tls.*`, `proxy.auth`, `net.offline`, `net.blocked` have no producer) |
| S106 cookies | **rules built and tested; two of them not yet fed by the network layer** | `engine/Psycho_cookies.*`; 50 checks: public-suffix claims refused (a short built-in list), Secure only from https, `SameSite=None` needs Secure, `__Secure-`/`__Host-` prefixes (case-insensitive), an http page cannot overwrite or delete a Secure cookie, script cannot replace or delete an HttpOnly cookie, 4096-byte and 1024-byte limits, control characters, a 400-day expiry cap, 180 per domain and 3000 total with oldest evicted, header order (longer path, then oldest; an overwrite keeps its age), SameSite Lax/Strict/None by request context, Partitioned cookies bound to the top-level site, persistence of the new fields, the renderer's merged state re-validated and unable to change SameSite or partition, two jars independent | **the network layer still calls the older `header_for`, which does not apply SameSite** (it does not know whether a request is a navigation or a subresource), so SameSite is built but not enforced in the running browser; the public-suffix list is a few dozen entries, not the full list; no `Set-Cookie` from cross-site Strict contexts; the older `block_third_party` switch is unchanged |
| S108 HSTS, CSP, referrer, isolation headers | **parsers and decisions built and tested; not yet consulted by the browser** | `engine/Psycho_headers.*`: CSP (the usual directives, the CSP3 fallback chains, host/scheme/port/path/wildcard sources with the https-upgrade rule for `'self'`, nonces and hashes with the "a nonce turns unsafe-inline off" rule, `'unsafe-eval'`, `frame-ancestors`, `form-action`, several policies in one header, report-only, repeated directives, both mixed-content flags); Referrer-Policy (all eight values against same-origin, cross-origin and downgrade navigations, last-known-token-wins); CORP, COEP (`require-corp`, `credentialless`), COOP; 70 checks. Also found and fixed in the existing HSTS store: a Strict-Transport-Security header from an IP address pinned that address (RFC 6797 forbids it) | the page loader does not read any of these headers yet, so none of it protects a real page; `strict-dynamic`, `unsafe-hashes`, `trusted-types`, `sandbox`, `report-uri` delivery and `require-trusted-types-for` are not handled; the same-site test inside CORP is a two-label approximation (the cookie module has the better one); no HSTS preload list (no data to build it from); `upgrade-insecure-requests` is parsed, but nothing rewrites http subresources to https yet |
| S105, S107, S109, S110, S112, S113 | not started | | |

## Decisions

- The tunnel path now asks for `gzip, deflate` and undoes the encoding itself, against the same size limit
  as any body. A body it cannot undo (including `br`, which it does not offer) fails the request with the
  encoding named. Nothing is passed through still compressed.
- The WinHTTP path keeps `identity` until its decompression has a Windows test; the decoder is shared and
  tested, but I will not change a path I cannot run here without a run that proves it.

## Blocked item

**Brotli (S102).** My decoder needs the RFC 7932 static dictionary (122,784 bytes) and real encoded vectors.
Neither can be written from memory, and the only sources in reach are a package (`pip install brotli`, which
was refused by this session's permission check) or the RFC text. I did not try another way around that.
Until it is decided, the transport does not offer `br`, so no server will send it.

## Open: an intermittent crash at exit in the Windows settings smoke

Run 46427776240 (commit `e11ff87`) failed once in "Press a real settings switch and check the saved profile":
the smoke wrote `"result":"passed"` and then the process exited with `0xC0000005` (access violation). The same
job passed on re-run (attempt 2) and on the three runs before it. The commit changed no code the shell runs,
so I cannot tie the crash to it, but I have **not found the cause**. Earlier in P3 a different step failed once
with `0xC0000142` and also passed on re-run. Two unexplained exit-time failures are a pattern worth a look:
the teardown order of the browser, its sessions, the settings hub and the renderer farm is the first place to
read. If it recurs, the next step is to capture a crash dump in CI rather than re-run.
