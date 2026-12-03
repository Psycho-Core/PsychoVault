# PsychoVault 0.13.0 - Windows x64 development preview

I build my own browser engine. This is a development preview for you to test, not a finished browser. Extract the whole ZIP and run `PsychoVault.exe`.

## What is new

- **My own network stack (P4), switchable.** DNS policy and cache, DNS over HTTPS (Off / Automatic / Secure), my HTTP/1.1 client with a connection pool, redirects, cookies with public-suffix and SameSite rules, an RFC 9111 cache, Basic and Digest authentication, and Schannel TLS with a TLS 1.2 floor. It is **off by default**; turn it on with the Performance switch in Settings, or start the app with `--own-net`. A proxy or VPN always wins: with one configured, the own stack steps aside rather than bypass it.
- **Certificate failures are handled deliberately.** A failed certificate shows a plain-language card and a certificate-specific override that is never offered for HSTS hosts or revoked certificates.
- **Brotli (`Content-Encoding: br`)**, written from RFC 7932. Its dictionary and tables come from the RFC text and are checked against the lengths and CRC-32 values the RFC prints. It is offered in `Accept-Encoding` on my own stack.
- **HTTP/2 engine (HPACK and frames, RFC 7541 / RFC 9113)** is in the build and unit-tested, but **not yet connected to the live network path**, so it does nothing in this build.
- **A network test page**, `psychovault://nettest`, runs six real probes: DNS, TCP, TLS, HTTP, proxy and DNS leak.
- A fix in my URL code: a trailing slash was dropped from every path (found by loading 40 real sites).

## What I checked

- C++ suite: 5,912 checks pass on Linux, including 40+ HTTP/2 and HPACK checks built from the RFC 7541 Appendix C examples.
- Brotli: 768 streams made by Node's reference encoder (qualities 0-11, window sizes 10-24, three modes) decode byte-exact; 40,000 deliberately corrupted streams ran clean under ASAN and UBSAN.
- Windows CI (hosted runner): the nettest gate passes, a live https page renders on my own stack, and 32 of 40 popular sites load on it (the other 8 fail the same way through Windows' own HTTP client from that runner).

## What I have not checked, and what is not done

- **I have not run this on your machine.** Please run `psychovault://nettest` with the Performance switch on and tell me what each stage says.
- HTTP/2 is not wired in; brotli has been tested against an encoder and on the CI runner's page loads, not across a wide range of real `br` responses.
- SameSite is not yet applied to live requests, the security headers (CSP and friends) are not consulted by the page loader, the proxy path does not use the new client or cache, and `Retry-After` is not honoured.
- Two unexplained intermittent Windows exits (`0xC0000005` once, `0xC0000142` once) and one 15-minute hang on one site have not been reproduced.
- Not a signed installer; this is a ZIP for testing.
