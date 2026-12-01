// PsychoVault original source. P4/S100: DNS over HTTPS (RFC 8484), with the DNS wire format (RFC 1035) written
// here. A lookup asks a DoH server for A and AAAA records through an HTTPS GET, so the question travels inside
// ordinary encrypted web traffic instead of as a plain UDP packet. Every parser refuses malformed input
// (bad compression pointers, loops, truncation, oversized labels) rather than guessing.
#pragma once
#include "Psycho_dns.hpp"
#include <functional>
#include <string>
#include <vector>

namespace pv {

// A query for one name and record type (1 = A, 28 = AAAA) with the recursion-desired bit. RFC 8484 recommends id 0.
std::string dns_build_query(const std::string &name, uint16_t type, uint16_t id = 0);
// Base64url without padding, as the "dns" parameter wants.
std::string base64url_unpadded(const std::string &bytes);

struct DnsAnswer {
  std::vector<IpAddress> addresses;
  uint32_t ttl = 0;  // the smallest TTL among the records used
};
// Reads a response to a query for `name`. Follows a CNAME chain inside the answer. `failure` carries a code from
// the same family as the resolver's: dns.not-found (NXDOMAIN or no data), dns.refused (SERVFAIL, REFUSED, bad
// packet), dns.timeout is never produced here.
bool dns_parse_response(const std::string &wire, const std::string &name, uint16_t type, uint16_t expect_id,
                        DnsAnswer &out, DnsFailure &failure);

enum class DohMode { Off, Automatic, Secure };
DohMode parse_doh_mode(const std::string &text);

struct DohConfig {
  DohMode mode = DohMode::Off;
  std::string template_url;      // e.g. https://dns.example/dns-query{?dns}
  bool allow_insecure_loopback = false;  // tests only: let the template be http://127.0.0.1:port/...
};

// Fills in the template for one query: "{?dns}" or "{dns}" become the encoded query; a template with neither gets
// "?dns=" (or "&dns=") appended. Returns "" for a template that is not usable (not https, no host, bad characters).
std::string doh_expand_template(const DohConfig &config, const std::string &query_wire);

// Does one HTTPS GET with `Accept: application/dns-message` and returns the response body.
using DohHttpGet = std::function<bool(const std::string &url, std::string &body, std::string &error)>;

// A lookup function with the signature DnsResolver wants for its system seam. Off: the system resolver alone.
// Automatic: DoH when a template is set (system DNS when it is not, since choosing a third-party server for the
// person would be a decision I will not make silently), and the system resolver if the DoH server cannot be
// reached. Secure: DoH only, and a failure is a failure (no fallback to plain DNS).
using DnsLookup = std::function<bool(const std::string &name, std::vector<IpAddress> &out, DnsFailure &failure)>;
// A DoH server that could not be reached is not asked again for 30 seconds (`now_ms` is the clock, steady by
// default), so a dead server costs one failed attempt, not two for every name: Automatic goes straight to the
// system resolver meanwhile, and Secure fails at once.
DnsLookup make_doh_lookup(const DohConfig &config, DohHttpGet http_get, DnsLookup system_lookup,
                          std::function<uint64_t()> now_ms = {});

} // namespace pv
