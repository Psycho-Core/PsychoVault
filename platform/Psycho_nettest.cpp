// PsychoVault original source. See Psycho_nettest.hpp.
#include "Psycho_nettest.hpp"
#include "Psycho_dns.hpp"
#include "Psycho_own_fetch.hpp"
#include "Psycho_tls_policy.hpp"
#include "Psycho_transport.hpp"
#include <chrono>
#include <cstdio>

namespace pv {
namespace {

uint64_t tick() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
std::string ms(uint64_t started) { return std::to_string(tick() - started) + " ms"; }

Url target_url(const NettestTarget &t) {
  Url u;
  u.scheme = t.scheme;
  u.host = t.host;
  u.port = (t.port == (t.scheme == "https" ? 443 : 80)) ? std::string() : std::to_string(t.port);
  u.path = t.path;
  u.valid = true;
  return u;
}

// Whether a proxy is meant to carry traffic to this target (so names and connections are the proxy's business).
bool proxied(const NetworkPolicy &policy, const NettestTarget &target, ProxyServer &server, std::string &reason) {
  server = ProxyServer{};
  reason.clear();
  if (!policy.proxy.active()) return false;
  if (!policy.proxy.route(target_url(target), server, reason)) return true;   // refused (fail-closed): not direct either
  return !server.empty();
}

// Connects the way a page load does: each address in the order the resolver gave, a few seconds for every one but the
// last. `used` is the address that answered, `tried` how many were attempted, `error` the last refusal.
bool connect_in_order(const std::vector<IpAddress> &addresses, int port, int timeout_ms, Socket &socket, std::string &used,
                      size_t &tried, std::string &error) {
  tried = 0;
  for (size_t i = 0; i < addresses.size(); ++i) {
    ++tried;
    const int attempt_ms = i + 1 < addresses.size() ? (std::min)(timeout_ms, 4000) : timeout_ms;
    Socket candidate;
    if (candidate.connect_to(addresses[i].text, port, attempt_ms, error, "that server")) {
      socket = std::move(candidate);
      used = addresses[i].text;
      return true;
    }
  }
  return false;
}

} // namespace

ProbeOutcome nettest_dns(const NetworkPolicy &policy, const NettestTarget &target) {
  ProbeOutcome out;
  ProxyServer server;
  std::string reason;
  if (proxied(policy, target, server, reason)) {
    out.ok = true;
    out.detail = "A proxy is configured for " + target.host + ", so the proxy looks the name up and this computer does not (nothing to measure here).";
    return out;
  }
  const uint64_t started = tick();
  std::vector<IpAddress> addresses;
  DnsFailure failure;
  const bool found = own_stack_resolve(target.host, addresses, failure);
  if (!found) {
    out.detail = target.host + " did not resolve through " + own_stack_dns_description() + " after " + ms(started) + ": " + failure.message + " (" + failure.code + ")";
    return out;
  }
  std::string list;
  for (size_t i = 0; i < addresses.size() && i < 4; ++i) list += (list.empty() ? "" : ", ") + addresses[i].text;
  if (addresses.size() > 4) list += ", ... (" + std::to_string(addresses.size()) + " in all)";
  out.ok = true;
  out.detail = target.host + " -> " + list + " through " + own_stack_dns_description() + " in " + ms(started);
  return out;
}

ProbeOutcome nettest_tcp(const NetworkPolicy &policy, const NettestTarget &target) {
  ProbeOutcome out;
  ProxyServer server;
  std::string reason;
  std::string host = target.host;
  int port = target.port;
  std::string what = target.host + ":" + std::to_string(target.port);
  if (proxied(policy, target, server, reason)) {
    if (server.empty()) { out.detail = reason.empty() ? "the proxy configuration refused this destination" : reason; return out; }
    host = server.host;
    port = server.port;
    what = "your proxy " + server.authority();
    const uint64_t started = tick();
    Socket socket;
    std::string error;
    if (!socket.connect_to(host, port, (std::min)(target.timeout_ms, 8000), error, "your proxy")) {
      out.detail = "no TCP connection to " + what + " after " + ms(started) + ": " + error;
      return out;
    }
    out.ok = true;
    out.detail = "TCP connected to " + what + " in " + ms(started);
    return out;
  }
  std::vector<IpAddress> addresses;
  DnsFailure failure;
  if (!own_stack_resolve(target.host, addresses, failure)) { out.detail = "could not resolve " + target.host + " to connect: " + failure.message; return out; }
  const uint64_t started = tick();
  Socket socket;
  std::string error, used;
  size_t tried = 0;
  if (!connect_in_order(addresses, port, (std::min)(target.timeout_ms, 8000), socket, used, tried, error)) {
    out.detail = "no TCP connection to " + what + " after " + ms(started) + " (" + std::to_string(tried) + " address(es) tried): " + error;
    return out;
  }
  out.ok = true;
  out.detail = "TCP connected to " + what + " at " + used + (tried > 1 ? " (after " + std::to_string(tried - 1) + " other address(es) did not answer)" : "") + " in " + ms(started);
  return out;
}

ProbeOutcome nettest_tls(const NetworkPolicy &policy, const NettestTarget &target) {
  ProbeOutcome out;
  if (target.scheme != "https") { out.ok = true; out.detail = "This test target is plain http, so there is no TLS to test."; return out; }
  ProxyServer server;
  std::string reason;
  if (proxied(policy, target, server, reason)) {
    out.ok = true;
    out.detail = "Through a proxy the encrypted connection is made inside the tunnel; the http stage below tests it end to end.";
    return out;
  }
  std::vector<IpAddress> addresses;
  DnsFailure failure;
  if (!own_stack_resolve(target.host, addresses, failure)) { out.detail = "could not resolve " + target.host + " to start TLS: " + failure.message; return out; }
  const uint64_t started = tick();
  Socket socket;
  std::string error, used;
  size_t tried = 0;
  if (!connect_in_order(addresses, target.port, (std::min)(target.timeout_ms, 8000), socket, used, tried, error)) {
    out.detail = "no TCP connection for TLS: " + error;
    return out;
  }
  SocketStream stream(std::move(socket));
  auto tls = TlsStream::open(stream, target.host, error, (std::min)(target.timeout_ms, 8000));
  if (!tls) {
    if (error.find("no TLS provider") != std::string::npos) { out.unavailable = error; return out; }
    const NetErrorInfo info = describe_net_error("", error, target.host);
    out.detail = "TLS to " + target.host + " failed after " + ms(started) + ": " + error + " [" + info.code + "]";
    return out;
  }
  out.ok = true;
  out.detail = "TLS to " + target.host + " in " + ms(started) + ": certificate issued to \"" + tls->peer_subject() + "\" and trusted by Windows; TLS 1.2 or newer" +
               (tls->peer_overridden() ? "; NOTE a certificate failure was overridden for this connection" : "");
  return out;
}

ProbeOutcome nettest_http(const NetworkPolicy &policy, const NettestTarget &target) {
  ProbeOutcome out;
  const uint64_t started = tick();
  // The browser's own request path: my stack when it is on and may carry this request, WinHTTP (or a proxy tunnel)
  // otherwise. Going to own_fetch directly keeps this probe meaningful on a build that has no WinHTTP.
  const Url url = target_url(target);
  const Resource got = own_stack_enabled() && own_stack_may_carry(policy.proxy, url)
      ? own_fetch(url, policy, RequestOptions{}, target.timeout_ms, 1024u * 1024u)
      : fetch_url(url, policy, target.timeout_ms, 1024u * 1024u);
  const std::string stack = own_stack_enabled() ? "my own stack" : "WinHTTP";
  if (!got.ok) {
    out.detail = "GET " + target_url(target).href() + " failed after " + ms(started) + " (" + stack + "): " + got.error;
    return out;
  }
  out.ok = got.status >= 200 && got.status < 400;
  out.detail = "GET " + got.url + " answered " + std::to_string(got.status) + ", " + std::to_string(got.bytes.size()) + " bytes, in " + ms(started) + " (" + stack + ")";
  return out;
}

ProbeOutcome nettest_proxy(const NetworkPolicy &policy, const NettestTarget &target) {
  ProbeOutcome out;
  ProxyServer server;
  std::string reason;
  if (!policy.proxy.active()) {
    out.ok = true;
    out.detail = "No proxy or VPN is configured, so connections go straight out. (Nothing here was tested; there is nothing to test.)";
    return out;
  }
  if (!proxied(policy, target, server, reason)) {
    out.ok = true;
    out.detail = "A proxy is configured but its rules send " + target.host + " straight out (a bypass or a DIRECT answer).";
    return out;
  }
  if (server.empty()) { out.detail = reason.empty() ? "the proxy rules refuse this destination" : reason; return out; }
  const TunnelProbe probe = probe_tunnel(policy, target_url(target).href(), (std::min)(target.timeout_ms, 15000));
  out.ok = probe.ok;
  out.detail = "Through " + server.scheme + " proxy " + server.authority() + ": " + probe.detail;
  return out;
}

ProbeOutcome nettest_dns_leak(const NetworkPolicy &policy, const NettestTarget &target) {
  ProbeOutcome out;
  ProxyServer server;
  std::string reason;
  if (!proxied(policy, target, server, reason) || server.empty()) {
    out.ok = true;
    out.detail = "No proxy is carrying this traffic, so there is no proxied name to leak. Names are looked up by " + own_stack_dns_description() + ".";
    return out;
  }
  // A name that exists nowhere: if this browser itself asked the operating system about it, it leaked locally.
  static std::atomic<uint64_t> counter{0};
  NettestTarget probe = target;
  probe.host = "leak-" + std::to_string(++counter) + "-" + std::to_string(tick() % 100000) + ".psychovault-leak-test.invalid";
  probe.timeout_ms = 6000;
  const uint64_t before = system_dns_lookups();
  (void)fetch_url(target_url(probe), policy, probe.timeout_ms, 64u * 1024u);
  const uint64_t made = system_dns_lookups() - before;
  out.ok = made == 0;
  out.detail = made == 0
      ? "A request for an invented name through the proxy made 0 name lookups in this browser. This checks only what this browser does: it cannot see what your proxy or your network's resolvers do, so it is not proof against a leak elsewhere."
      : "A request for an invented name through the proxy made " + std::to_string(made) + " local name lookup(s): this browser asked the operating system about a name that only the proxy should see.";
  return out;
}

} // namespace pv
