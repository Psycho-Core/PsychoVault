// PsychoVault original source. P4/S100: name resolution as a policy I own. The system resolver is one seam;
// everything around it (a hosts file, literal addresses, a cache with TTLs, a negative cache, IPv4/IPv6
// ordering, name validation, and the rule that a proxied name is never resolved here) is mine and testable.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace pv {

struct IpAddress {
  bool v6 = false;
  std::string text;  // canonical text form
  bool operator==(const IpAddress &other) const { return v6 == other.v6 && text == other.text; }
};

// Parses an IPv4 dotted quad or an IPv6 literal (with :: compression, an embedded IPv4 tail, and an optional
// zone is refused). Returns false for anything else; never resolves a name.
bool parse_ip_literal(const std::string &text, IpAddress &out);
// RFC 1035 host-name checks: total length, label length, characters. Trailing dot allowed; IDNs must arrive
// already punycoded (xn--).
bool valid_host_name(const std::string &name, std::string &why);

// /etc/hosts or Windows hosts: "address name [name...]" per line, # comments, case-insensitive names.
class HostsFile {
public:
  void parse(const std::string &text);
  std::vector<IpAddress> lookup(const std::string &name) const;
  size_t size() const { return names_.size(); }

private:
  std::map<std::string, std::vector<IpAddress>> names_;
};

enum class AddressPreference { Any, PreferIPv6, PreferIPv4, IPv4Only, IPv6Only };

struct DnsPolicy {
  AddressPreference preference = AddressPreference::Any;
  uint32_t ttl_seconds = 60;       // how long a good answer is reused
  uint32_t negative_ttl_seconds = 10;  // how long a failure is remembered (so a dead name is not hammered)
  size_t max_entries = 512;
};

struct DnsFailure {
  std::string code;     // dns.invalid-name, dns.not-found, dns.no-address, dns.timeout, dns.refused, dns.remote
  std::string message;
};

class DnsResolver {
public:
  struct Seams {
    // The operating system's resolver. Returns false and sets `failure` when the lookup fails.
    std::function<bool(const std::string &name, std::vector<IpAddress> &out, DnsFailure &failure)> system = {};
    std::function<uint64_t()> now_ms = {};
  };
  DnsResolver(Seams seams, DnsPolicy policy = {}) : seams_(std::move(seams)), policy_(policy) {}

  void set_hosts(HostsFile hosts);
  void set_policy(DnsPolicy policy);
  // Addresses in the order to try them. A literal address and a hosts entry never reach the system resolver.
  // With the two families present and no hard preference, the order alternates (first family first) so a
  // dead family costs one attempt, not all of them.
  bool resolve(const std::string &name, std::vector<IpAddress> &out, DnsFailure &failure);
  // A name that will be sent to a proxy is the proxy's to resolve: this fails with dns.remote and touches
  // nothing, so no lookup of it can leak from this machine.
  bool resolve_for_connection(const std::string &name, bool via_proxy, std::vector<IpAddress> &out,
                              DnsFailure &failure);
  void flush();
  size_t cached() const;

private:
  struct Entry {
    std::vector<IpAddress> addresses;
    DnsFailure failure;
    bool ok = false;
    uint64_t expires = 0, stored = 0;
  };
  void order(std::vector<IpAddress> &addresses) const;
  uint64_t now() const { return seams_.now_ms ? seams_.now_ms() : 0; }

  Seams seams_;
  DnsPolicy policy_;
  HostsFile hosts_;
  mutable std::mutex mutex_;
  std::map<std::string, Entry> cache_;
};

// The system resolver on this platform (getaddrinfo). Maps the platform's failures onto my codes.
DnsResolver::Seams system_dns_seams();
// How many names the operating system's resolver has been asked to look up by this process through those seams.
uint64_t system_dns_lookups();

} // namespace pv
