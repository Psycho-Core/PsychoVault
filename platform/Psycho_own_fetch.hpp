// PsychoVault original source. P4: the browser's direct request path on my own stack: my DNS policy, sockets,
// TLS, HTTP client, redirects and content decoding, under the same NetworkPolicy the WinHTTP path obeys (blocking
// rules, https upgrades, cookies, referrer, Do-Not-Track, Strict-Transport-Security). It is off unless asked
// for (the --own-net switch), so the browser keeps using WinHTTP until this path has earned its place.
#pragma once
#include "Psycho_cache.hpp"
#include "Psycho_dns.hpp"
#include "Psycho_network.hpp"

namespace pv {

// Turns the own-stack direct path on or off for the whole process.
void set_own_stack_enabled(bool enabled);
bool own_stack_enabled();
// How many requests my own stack has carried since the process started (diagnostics and smoke reports).
uint64_t own_stack_requests();
// The HTTP cache this stack reads and fills (memory only; nothing is written to disk). Counters are for the
// diagnostics page and the tests.
struct OwnCacheStats { uint64_t hits = 0, revalidated = 0, stored = 0, entries = 0, bytes = 0; };
OwnCacheStats own_cache_stats();
void own_cache_clear();
void own_cache_enable(bool enabled);  // on by default with the stack
// The disk tier: one JSON file. Loading ignores a missing, damaged or oversized file; saving writes atomically, keeps at most
// `max_bytes` (newest first) and nothing older than `max_age_days`. Returns the number of entries read or written.
size_t own_cache_load(const std::string &path);
// The stack's own name resolution (DoH included, as configured), for diagnostics. Bypasses the TTL cache.
bool own_stack_resolve(const std::string &name, std::vector<IpAddress> &out, DnsFailure &failure);
std::string own_stack_dns_description();   // "system DNS", "DNS over HTTPS (secure)", ...
size_t own_cache_save(const std::string &path, size_t max_bytes = 48u * 1024 * 1024, double max_age_days = 14);
// A request that must not be answered from the cache (a reload): it goes to the server and refreshes the entry.
// RequestOptions has no such field, so the switch is per call through this thread-local flag.
void own_fetch_bypass_cache(bool bypass);

// Whether my own stack may carry this request at all. It connects directly, so it must never take a request that
// a proxy or VPN is meant to carry (a leak), nor one the operating system's proxy settings would route (it does not
// read them). Only a configuration that resolves to "direct" for this very URL qualifies: no proxy, or a proxy
// whose bypass list or PAC script says DIRECT here. A refused route (fail-closed) does not qualify either.
bool own_stack_may_carry(const ProxyConfig &proxy, const Url &url);
// DNS over HTTPS for names my stack looks up: mode "off", "automatic" or "secure" and the server's template (see
// Psycho_doh.hpp). Read once, when the stack is first used, so call it at startup.
void set_own_stack_dns(const std::string &mode, const std::string &template_url, bool allow_insecure_loopback = false);

// One request, redirects included. `initial` has already passed prepare_request in the caller (policy block and
// the first https upgrade); every later hop is checked here.
Resource own_fetch(const Url &initial, const NetworkPolicy &policy, const RequestOptions &options, int timeout_ms,
                   size_t max_bytes);

} // namespace pv
