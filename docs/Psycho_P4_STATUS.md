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
| S107 cache | **memory tier built and tested; not used by the browser, no disk tier** | `platform/Psycho_cache.*`: RFC 9111 for a private cache; freshness by max-age, Expires (an unreadable one means expired), and a capped 10% heuristic; Age and Date correction; no-store, no-cache, private, must-revalidate, immutable, stale-while-revalidate; request `max-age`, `min-fresh`, `max-stale`, `no-cache`, `Pragma`; Vary with one entry per combination; storable statuses (302/307 only with explicit freshness); conditional requests and 304 merging with a strong-validator mismatch refused; unsafe-method invalidation limited to the same origin; partitioned by top-level site; bounded with least-recently-used eviction; JSON round trip; HTTP-date in all three formats; 54 checks | the browser's fetches do not go through it yet (WinHTTP has its own cache behaviour on the direct path); the disk tier is only `to_json`/`from_json` (nothing writes it); no range requests or 206 storage; no `Cache-Control` extensions beyond those listed; no automatic background revalidation task |
| S109 proxy | **audited and extended; mostly existing code, now tested** | `platform/Psycho_proxy.*`: before this the PAC helpers were only lightly tested. Now 62 checks: every PAC helper (plain host, domain, local host, glob, domain levels, DNS, in-net), the date and time helpers I added (`weekdayRange`, `timeRange`, `dateRange`, all argument forms, wrapping ranges, GMT and a local offset) against a fixed clock, a runaway script stopped, syntax errors and a missing function reported, the 256 KB limit; PAC result parsing (a digit-only port; SOCKS4 skipped, never read as SOCKS5); fixed-server routing by scheme with the fallback; bypass lists (`<local>`, `.domain`, glob, CIDR, exact, loopback including IPv6, malformed rules matching nothing); fail-closed for fixed servers and PAC; configuration validation and a JSON round trip. Changed: a PAC script now gets **no DNS** when the configuration is fail-closed (it could make this machine look names up, which a VPN exists to prevent), and its clock and resolver are seams | PAC is re-run for every request (no caching or compiled-script reuse); only the first usable server in a PAC list is tried, with no failover to the next; proxy authentication challenges (407) are handled by the tunnel only for Basic, with stored credentials and no prompt; `Mode::System` is a pass-through that still resolves nothing itself; the PAC `dnsResolve` for an enabled (not fail-closed) config still uses the system resolver, synchronously |
| S105, S110, S112, S113 | not started | | |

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

## First live-internet run (Windows run 46559546164, commit 4e6956e)

`pv-net` fetched real sites through my own DNS policy, sockets, Schannel TLS, HTTP client, redirects and
decoders, twice each. What worked: `http://example.com/`, `https://example.com/`, `https://www.iana.org/` and
`https://httpbin.org/gzip` (status 200, gzip undone, the second fetch **reused the connection**), and
`https://httpbin.org/redirect/3` (three hops followed, then 200). The loopback suite (13 tests) also passed on
Windows.

What it found, and the change made for each (re-run to confirm is pending):

| Finding | Cause | Change |
|---|---|---|
| `en.wikipedia.org` and `www.wikipedia.org` failed at once with `0x80090308` (invalid token) | The TLS handshake loop **discarded the bytes it held when the provider said the server's message was incomplete**, so the next call received a torn message. It also asked for the unused-bytes buffer in the wrong slot, so bytes bundled after the handshake were lost | Keep and extend the held bytes on `SEC_E_INCOMPLETE_MESSAGE`; pass two input buffers and read the leftover from the second |
| `expired.badssl.com` was reported as "does not chain to a root I trust", and three of the badssl fetches took 7-27 seconds | Expiry was lumped in with the untrusted-root check; the chain check **fetched revocation data over the network** (slow, and it tells a certificate authority which sites I visit) | Expiry has its own message and code; revocation now uses only what Windows already has (cache only), like a browser that does not do live OCSP |
| `wrong.host.badssl.com` and others said "my proxy did not answer in time" | A socket-level message written for the proxy path was used for every connection | Reworded; classified as a timeout |
| A name mismatch was classified as an untrusted root | `classify_message` looked for the word "name", which the real message does not contain | Classifies "is not for"; one new test per certificate message |

Not yet known: whether Wikipedia now completes (needs the next run), and whether a hostile page can still
make the TLS layer slow, since the handshake has no overall deadline of its own beyond the socket timeout.

## Second and third live runs (46563954553, 46567044571)

The first fix (46563954553) got Wikipedia past the handshake, but turning off live revocation made Windows answer
"revocation could not be checked" for every certificate and my code reported that as a name mismatch, so every
https site failed. The correction (commit 2c3641a, run **46567044571**) maps each Windows answer to its own verdict
(tested on Linux) and accepts "no revocation information". Result of that run, all through my own stack on a
GitHub-hosted Windows runner:

| Fetch | Result |
|---|---|
| `http://example.com/`, `https://example.com/` | 200, gzip undone, second fetch on the same connection |
| `https://www.iana.org/`, `https://www.wikipedia.org/` | 200, gzip, connection reused |
| `https://en.wikipedia.org/` | 200 after one redirect, gzip (this failed outright before the handshake fix) |
| `https://httpbin.org/gzip`, `/redirect/3` | 200; three redirects followed |
| `expired.badssl.com` | refused, `tls.cert-expired` |
| `wrong.host.badssl.com` | refused, `tls.cert-name` |
| `self-signed.badssl.com` | refused, `tls.cert-untrusted` |

Honest limits: the three badssl.com fetches took 0.3-16 seconds, which I attribute to that site (its two
fetches of one URL differed by a factor of ten) but have not proven; the run is one runner on one day; HTTP/2 is
not implemented, so a server that insists on it would fail (none of these did); **the browser itself still
fetches through WinHTTP on the direct path** - this stack is exercised by `pv-net`, not by a page load.

## The browser's direct path on my own stack (commit c83f008 onward; Windows run 46574915077)

`platform/Psycho_own_fetch.*` is the browser's direct request path on my own DNS policy, sockets, TLS, HTTP client,
redirect follower and decoders, under the same `NetworkPolicy` the WinHTTP path obeys: the policy check on every
hop (a blocked host is refused in the middle of a redirect), https upgrades, cookies stored from every answer
including redirects and sent per hop, the referrer rule, Do-Not-Track, Strict-Transport-Security, `HTTP 404`-style
errors, the 5-redirect cap, and a POST becoming a GET where a redirect says so (the WinHTTP loop never did that).
It is **off by default**; `--own-net` turns it on for the process.

Evidence: 18 real-socket tests (Linux locally, Windows in CI) including cookies set on a 302 and sent on the next
hop, headers, blocking mid-redirect and error formats; and a CI step that runs the app's address-bar-to-fetched-page
flow with `--own-net`: the page and its image loaded (run 46574915077, green). That step now also requires the
report to show the stack was on and carried at least two requests, so a silent fallback to WinHTTP cannot pass.

A Windows-only defect found on the way: a refused connection waited out the whole timeout, because a failed
non-blocking connect is reported in the *except* set of the socket wait and only the write set was waited on. It
also made the proxy connect and the badssl.com pages slow. Fixed; a test pins "a refusal answers in under 6 s"
(the loopback suite went from 24 s to 5 s on Windows).

Not done: making it the default (it has had one page and a handful of sites, not a week of browsing); HTTP/2; the
proxy path through the new client; WebSocket upgrade; a certificate-error page with an override (S110); the disk
cache tier and wiring the cache in (S107); brotli (blocked on the dictionary).

## The cache on my own stack (S107, wired)

`own_fetch` now reads and fills the HTTP cache (`platform/Psycho_cache.*`, memory only, nothing written to disk) for
plain GETs: a fresh entry answers without a request, a stale one with a validator is revalidated with
`If-None-Match` / `If-Modified-Since` and a 304 reuses the stored body, `no-store` is never kept, `Vary` (including
`Vary: Cookie`, judged against the headers actually sent) keeps answers apart, and entries are keyed by the page on
top so one site cannot probe another's cache. A **reload** (F5, Ctrl+R, the reload button, the palette) bypasses
the cache for everything that load fetches and refreshes the entries; "site data" clearing and clear-on-exit empty
it; the diagnostics page shows hits, revalidations and entries kept.

Evidence: 5 new real-socket tests (hit, revalidate-with-304, no-store plus a reload that must reach the server
with a control run that must not, the switch off, and Vary on Cookie), 23 in all. Not tested: reload from the
shell's buttons (the plumbing is a flag and a thread-local; I checked it by reading and the mingw compile, and the
CI app-flow step reports `ownCacheStored` without gating on it), and a private window (its own process, so its own
empty cache, which dies with it - by construction, not by test).

Still open: a disk tier (nothing persists), cache size shown to the person, "Clear cached files" as its own action,
`Cache-Control` extensions beyond the usual set, and range requests.

## The 40-site run (Windows run 46583698932, commit 9c11c26) and the bug it found

One fetch of each of 40 popular sites through my own stack on a GitHub-hosted Windows runner, with the minimal
`pv-net` request headers (no cookie jar): **30 loaded**, 10 did not.

- **2 were a real bug of mine, in the engine's URL code, present since early in the project:** `developer.mozilla.org`
  and `docs.python.org/3/` ended in "keeps sending me back". The cause was `remove_dots` in `engine/Psycho_base.cpp`:
  a flag that records "the path ended in a slash" was cleared by the empty segment that a final `/` produces, so
  **every URL lost its trailing slash** (`/dir/` became `/dir`). A server that canonicalises `/dir` to `/dir/` then
  looped, and relative links on a directory page resolved against the wrong directory. Fixed; 41 checks for the
  RFC 3986 section 5.4 table plus the slash cases; the whole existing suite (5134 unit checks, 18 + 28 goldens, every
  P2 contract and UI suite) still passes, so nothing had encoded the bug; a real-socket regression test pins it.
- **6 answered 403** (reddit, nytimes, stackoverflow, npmjs, medium, ebay) and **2 never connected within 15 s**
  (gnu.org, neverssl.com). I have **not** shown that these are the servers refusing a datacenter address or an unknown
  program: that is the likely reading, since the other 30 worked with the same code, but I could not look from here
  (this session's network blocks those hosts). A real browser sends a fuller set of headers than `pv-net` does, and
  the browser's own user agent names itself honestly, so some sites may block it too. To check: the same sites with
  the browser's headers, and from a non-datacenter address (a person's machine).
- What the 30 show: HTTPS with gzip, redirects (up to 3 hops), keep-alive, both Wikipedia hosts, Google, GitHub,
  Cloudflare, Amazon, YouTube, X, LinkedIn, Netflix, PayPal and others, each in 34-780 ms.

## Re-run after the slash fix and the deadline change (Windows run 46593608938, commit 044e7f6)

**32 of 40 loaded** (it was 30). `developer.mozilla.org` and `docs.python.org/3/` now load (the slash bug). The same
8 as before did not: six 403s (reddit, nytimes, stackoverflow, npmjs, medium, ebay) and two connections that never
completed in 15 s (gnu.org, neverssl.com). A control step now fetches those 8 with Windows' own `Invoke-WebRequest`
from the same runner, to show whether this is the runner's address or the sites rather than my stack.

**Open and unexplained:** the previous run of this step (46588201127) sat at `www.microsoft.com` until the job's own
limit cancelled it, 15 minutes, though that site loaded in 122 ms in the run before and the run after. I could not
reproduce it. Two changes guard against a repeat: reads wait at most a second at a time with the request's deadline
checked between waits (tested against a server that stalls mid-body and one that drips a byte every 300 ms), and
`pv-net` has a watchdog that, 10 seconds past a URL's limit, prints the URL and the stage it was in (name lookup,
connecting, TLS handshake, sending, reading the head, reading the body) and exits. If the hang recurs, that line
will say where.

## Control result (Windows run 46595630823, commit 67795d5)

The same 8 sites through Windows' own `Invoke-WebRequest`, from the same runner: **reddit, nytimes, stackoverflow,
npmjs, medium and ebay answered 403, and gnu.org and neverssl.com timed out at 15 s** - exactly what my stack got.
So those 8 failures are this runner's address (or those sites) and say nothing against my stack. The wide run
loaded **32 of 40 again**, the same 32 as before the control step was added. On this runner, on this day, my stack
and Windows' own client agree on all 40 sites. That is evidence of parity on a sample, not proof for the web:
40 sites, one runner, one day, no logins, no WebSockets, no HTTP/2-only servers, no large downloads.

## DNS over HTTPS (S100; Settings > Privacy "DNS over HTTPS" now does something)

`platform/Psycho_doh.*`: the DNS wire format (queries, answers with compression pointers, CNAME chains, every
error class), RFC 8484 GET requests, a template expander, and a lookup that runs in three modes. **Off:** system
DNS. **Automatic:** DoH when a template is set, system DNS when it is not (I will not pick a third-party server
for anyone), and system DNS when the DoH server cannot be reached; an NXDOMAIN from the server is an answer and is
not retried. **Secure:** DoH only; an unreachable server is a failure, never a quiet fallback to plain DNS. The
DoH server's own name is found by the system resolver (there is nothing else to ask). The template is validated
when saved (https only, no spaces, only `{?dns}` or `{dns}`).

Evidence: RFC 8484's own example query reproduced byte for byte; 16 independently built DNS packets (A, AAAA,
CNAME chain, an address for an unrelated name, NXDOMAIN, SERVFAIL, no data, truncated, a query instead of an
answer, wrong id, short, record overflowing the packet, a pointer loop, a reserved label type, class CH, a wrong
record length) and truncation of a good answer at every length; mode, fallback and no-fallback rules with a fake
server; and 3 real-socket tests where a name under `.invalid` (which no system resolver can find) is fetched
through a loopback DoH server that the tests run, with secure mode refusing to fall back and automatic mode
falling back. **Not yet seen on Windows with a real provider**: a report-only CI step asks Cloudflare and Google.
Only applies to my own stack (`--own-net` or the Performance switch) and takes effect after a restart; WinHTTP
keeps using the system resolver. Not built: DoH over POST, response caching by TTL (the resolver's own TTL
applies), ECS or padding.

### DoH on Windows (run 46610626772, commit 842ab23)

Both public resolvers worked through my own TLS: with `--doh-mode secure`, names were resolved via
`https://cloudflare-dns.com/dns-query{?dns}` and again via `https://dns.google/dns-query{?dns}`, and then
`https://example.com/` (577 bytes) and `https://www.wikipedia.org/` (122,259 bytes) were fetched from the addresses
returned, each in 100-180 ms. The first Windows run of the DoH tests (46607521811) had failed one loopback test:
Windows reports a refused loopback connection after about two seconds, and automatic mode asked a dead DoH server
twice per name, which used the whole 6-second request limit before it could fall back to system DNS. Fixed by asking
an unreachable server once and then leaving it alone for 30 seconds (unit-tested with a fake clock; secure mode
fails at once in that window and never falls back to plain DNS). The 28-test loopback suite then passed on Windows
(in 15.7 s there, because the dead-server cases wait out real timeouts; 5 s on Linux).

## S110 and the TLS policy (commit following 842ab23)

**What a person sees on a failed load.** The native failure card now shows the S111 title and the plain-language
reason with its stage ("Can't find that site ... (Stage: name lookup.)"), wrapped; the WinHTTP error numbers
(12007, 12002, 12029, 12037, 12038, 12175 ...) and the redirect messages classify onto the same codes.

**Certificate failures.** The TLS layer now returns a *verdict* (wrong name, expired, untrusted, revoked, other)
and records what it saw (subject, issuer, validity dates, SHA-256 fingerprint). The shell shows a dialog "Your
connection is not private" with that detail and plain risk copy, and two buttons: "Back to safety" and "Proceed
to HOST (unsafe)". Proceeding adds an **exception for this host, this one certificate (by fingerprint) and this
kind of failure, held in memory until the browser quits**, then reloads. Never offered, and refused again if asked
for: a revoked certificate, an unclassified failure, and **any host that has sent Strict-Transport-Security**
(RFC 6797). A different certificate, a different host or a different kind of failure meets the refusal again.

**TLS policy.** A floor of TLS 1.2 is now explicit (SSL 3.0, TLS 1.0 and 1.1 are never offered, whatever the system
default allows). One credentials handle is shared by all connections, which is what lets Schannel resume a session
instead of repeating the whole handshake.

Evidence: 21 Linux checks of the exception and decision rules (default refusal; case-insensitive host and
fingerprint; another host, certificate or verdict refused; revoked/other/accept never storable; 256-entry bound
with the oldest evicted; the failure record per host bounded to 64) and of the new classifications; three Windows
tests that start a **local HTTPS server with a self-signed certificate** and run `pv-net` against it (refused with
`tls.cert-untrusted` and the real fingerprint, subject and dates; let through by an exception for exactly that
certificate; still refused for another fingerprint, another verdict or another host). **Not tested:** the dialog
itself and the reload after "Proceed" (shell code, compile-checked only); that Schannel actually resumes sessions
(no measurement was made); the TLS 1.2 floor against a real TLS 1.0-only server (a badssl.com check is in the
live step but unobserved until the run). The address bar shows no "not secure" mark for an overridden page yet;
the status line says so once.

## Found while closing P4: the nettest page had no probes at all

`psychovault://nettest` is named in the exit gate, and its six stages (dns, tcp, tls, http, proxy, dns-leak) had **no
probe wired in the shell**: it printed "no network adapter is wired for this stage" for every stage, with a comment
that "the real network stages arrive with P4". They are now real (`platform/Psycho_nettest.*`), run under the tab's
own network policy by the same code a page load uses, and each says what it measured and what it could not see:

- **dns:** resolves the test host through the stack's own resolver (DoH if on) and shows addresses and time; with a
  proxy configured it says the proxy does the lookup and measures nothing.
- **tcp:** connects to the first address (or to the proxy when one carries the traffic) and shows the time.
- **tls:** a real handshake with the certificate subject it trusted, or the exact failure and its code; plain-http
  targets say there is no TLS to test; a build without a TLS provider reports the stage as *unavailable*, never as a pass.
- **http:** a real GET through the browser's request path, with status, bytes, time and which stack served it.
- **proxy:** with no proxy it says so plainly (nothing tested); with one it fetches through the tunnel and reports it.
- **dns-leak:** with a proxy, requests an invented name through it and counts how many times *this browser* asked
  the operating system about that name (the detector was shown to move when a lookup is made). It says in the result
  that it cannot see what the proxy or the network's resolvers do, so it is **not proof against a leak elsewhere**.

Evidence: 8 unit checks (a real SOCKS5 proxy on loopback for the proxy and leak stages; bypass and fail-closed cases)
and 4 real-socket tests of the six stages through `pv-net --nettest` (a working server, an unresolvable name, a closed
port, a 404, TLS unavailable on Linux, and on Windows the self-signed certificate refused and then allowed). CI now has
a **strict** step: every stage against `https://example.com/` and `https://www.wikipedia.org/` over real DNS and
Schannel, three attempts each, failing the build if a target never passes all six. **Not tested:** the nettest *page*
inside the running app (the adapter that feeds these probes to the page is compile-checked only; its rendering was
not looked at).

Also in this round: the TLS handshake now has a hard overall deadline (a badssl.com handshake had overrun a 20 s
limit by three seconds); and the cache has a **disk tier** (`http-cache.json` in the profile: base64 bodies, at most
48 MB newest first, nothing older than 14 days, loaded at start and saved at exit for a normal window with my stack
on, never for a private window, deleted by clearing site data and by clear-on-exit; tested across two real
processes: the second never reached the server).
