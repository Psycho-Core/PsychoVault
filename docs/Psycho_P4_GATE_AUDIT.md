# P4 gate audit (2026-12-02)

Written after the last P4 build step, against the P4 section of `Psycho_MASTER-PLAN.md`. Per-step detail and the
history of defects is in `Psycho_P4_STATUS.md`. Everything marked "Windows" was run on a GitHub-hosted Windows runner,
not on a person's machine.

## Verdict

**The exit gate as written is met on the CI runner. P4 as a whole is not complete**: two steps are blocked on data I
cannot obtain here (HTTP/2's Huffman table and brotli's dictionary) and several others are partial. I have **not**
made the scoping call; it is the owner's (see "Decision needed").

## The exit gate

> `psychovault://nettest` passes every stage against the real internet on my machine, and a real page renders from the live network.

| Clause | Evidence | Limits |
|---|---|---|
| nettest passes every stage against the real internet | Windows run 46872361677: a **strict** CI step ran all six stages (dns, tcp, tls, http, proxy, dns-leak) against `https://example.com/` and `https://www.wikipedia.org/` over real DNS and Schannel; both passed on the first attempt (example.com: DNS 6 ms, TCP 18 ms, TLS 81 ms with a certificate Windows trusts, GET 200 / 577 bytes in 124 ms, "my own stack") | It ran through `pv-net --nettest`, which calls the same probe functions as the page; the **page inside the running app was not looked at**, and the adapter that feeds probes to it is compile-checked only. "On my machine" means the owner's machine: **not yet run there**. With no proxy configured the proxy and dns-leak stages pass by saying nothing was tested; they were exercised with a real SOCKS5 proxy only in Linux unit tests |
| a real page renders from the live network | Windows run 46875579208: the running app, on my own stack (`--own-net`), opened `https://example.com/` in a second tab and rendered "Example Domain" (no load error, 2 requests carried by my stack, 2 cache entries stored), first attempt | One small page. No images, no scripts that matter, no login. The app uses WinHTTP unless the switch is on |

## Steps

| Step | State | Evidence | Open |
|---|---|---|---|
| S100 DNS | policy module + DNS over HTTPS built and in use by my stack | unit tests (parsing, hosts, TTL and negative cache, family order, `dns.remote` for proxied names); DoH wire format against RFC 8484's example and 16 independent packets; DoH through Cloudflare and Google on Windows | the OS hosts file is not read; WinHTTP keeps the system resolver; DoH has no POST, no TTL-based caching |
| S101 HTTP/1.1 | built; used by my stack | pool, validation, deadline, cancel, retry; 36 real-socket tests; 32 of 40 popular sites on Windows, the other 8 identical to Windows' own client | no per-host concurrency cap; no `Expect: 100-continue`; WebSocket upgrade not built |
| S102 decoding | gzip, deflate, zlib | vectors made by Python's zlib, checksums, size limit, truncation at every length | **brotli: blocked** (needs RFC 7932's dictionary); charset detection not built |
| S103 redirects, auth | redirects and Basic/Digest built | RFC 2617/7616 worked examples; every redirect rule | no `Retry-After`/503 retry; no proxy auth prompt; NTLM/Negotiate not attempted |
| S104 TLS | Schannel with TLS 1.2 floor, shared credentials, hard handshake deadline | tls-v1-0 and tls-v1-1 refused, tls-v1-2 accepted (badssl.com, Windows) | **ALPN not built** (needed for HTTP/2); session resumption **not measured**; no pinning hooks |
| S105 HTTP/2 | **not started: blocked** | | needs RFC 7541 Appendix B (257 Huffman codes), which I will not write from memory |
| S106 cookies | rules built and tested | public suffixes (short list), prefixes, Secure/HttpOnly protection, limits, order, SameSite, Partitioned | **SameSite is not applied to live requests** (the network layer cannot yet say navigation from subresource) |
| S107 cache | wired into my stack; memory and disk tiers | freshness, validators, Vary, partition, reload bypass; two-process disk test | no range requests; no size shown to the person |
| S108 headers | decisions built and tested | CSP, Referrer-Policy, CORP/COEP/COOP | **the page loader does not consult them**; nothing upgrades http subresources |
| S109 proxy | PAC helpers, routing, bypass, fail-closed tested; own stack never takes a proxied request | 62 + 8 checks | the proxy path does not use the new client or the cache; PAC is re-run per request; only the first PAC server is tried |
| S110 certificate UI | dialog with a certificate-specific, session-only override | Windows tests with a real self-signed certificate: refused, allowed by exact exception, refused for other fingerprint/verdict/host; never for HSTS hosts or revoked certificates | the dialog and reload were **not exercised**; no "not secure" mark on the address bar |
| S111 error taxonomy | 29 codes, in the failure card and the dialog | unit tests | the card's layout was not looked at |
| S112 real-network rig | `pv-net` plus loopback servers, a 40-site run, a control run | | |
| S113 tests | loopback suite (36), live reports, two strict gates | | live runs depend on the internet |

## Defects the real-network work found (all fixed)

The engine dropped every URL's trailing slash; the TLS handshake discarded half of a split message; revocation lookups
stalled pages and leaked sites; "no revocation information" was read as a wrong name; expired certificates were
reported as untrusted roots; a refused connection waited out the whole timeout on Windows; my stack would have
bypassed a configured proxy or VPN; a dead DoH server consumed a request's whole time limit; two Windows macro
collisions broke the build.

## Not verified / open

- Not run on the owner's machine; one runner, one day, 40 sites.
- Two **unexplained** intermittent Windows failures: a `0xC0000005` at exit of the settings smoke (once), and a
  15-minute hang at one site in one 40-site run (did not recur). Guards are in place; causes are unknown.
- My stack is **off by default**. Turning it on is a Settings > Performance switch; making it the default needs far
  more than this evidence.

## Decision needed

1. **HTTP/2 and brotli.** They need data from `www.rfc-editor.org`, which this session cannot reach. Either
   (a) approve a one-host network allowance (or supply the two RFC texts) and I finish both, or (b) record them as
   excluded from P4 with this reasoning (every site tested works over HTTP/1.1 with gzip) and carry them to a later phase.
2. **Closing P4.** Under (b) the exit gate is met and the remaining items above are listed with owners; I would
   still not call P4 "complete" without that being written down as a scoping decision.
