// PsychoVault original source. See Psycho_dns.hpp.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "Psycho_dns.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <sstream>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#endif

namespace pv {
namespace {

std::string lower_ascii(std::string text) {
  for (char &c : text) c = char(std::tolower((unsigned char)c));
  return text;
}

bool parse_v4(const std::string &text, IpAddress &out) {
  int parts[4];
  size_t at = 0;
  for (int i = 0; i < 4; ++i) {
    if (at >= text.size() || !std::isdigit((unsigned char)text[at])) return false;
    size_t digits = 0;
    int value = 0;
    while (at < text.size() && std::isdigit((unsigned char)text[at])) {
      value = value * 10 + (text[at] - '0');
      ++at;
      if (++digits > 3 || value > 255) return false;
    }
    if (digits > 1 && text[at - digits] == '0') return false;  // no leading zeros: 010 is ambiguous (octal)
    parts[i] = value;
    if (i < 3) {
      if (at >= text.size() || text[at] != '.') return false;
      ++at;
    }
  }
  if (at != text.size()) return false;
  out.v6 = false;
  out.text = std::to_string(parts[0]) + "." + std::to_string(parts[1]) + "." + std::to_string(parts[2]) + "." + std::to_string(parts[3]);
  return true;
}

// One side of an IPv6 address: groups of 1-4 hex digits separated by ':'. A dotted IPv4 may end the last side.
bool v6_groups(const std::string &side, bool may_end_in_v4, std::vector<uint16_t> &out) {
  if (side.empty()) return true;
  size_t at = 0;
  while (at <= side.size()) {
    size_t end = side.find(':', at);
    const bool last = end == std::string::npos;
    const std::string group = side.substr(at, last ? std::string::npos : end - at);
    if (group.empty()) return false;
    if (group.find('.') != std::string::npos) {
      IpAddress v4;
      if (!last || !may_end_in_v4 || !parse_v4(group, v4)) return false;
      unsigned a, b, c, d;
      if (std::sscanf(v4.text.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return false;
      out.push_back(uint16_t(a << 8 | b));
      out.push_back(uint16_t(c << 8 | d));
      return true;
    }
    if (group.size() > 4) return false;
    uint32_t value = 0;
    for (char c : group) {
      if (!std::isxdigit((unsigned char)c)) return false;
      value = value * 16 + uint32_t(std::isdigit((unsigned char)c) ? c - '0' : std::tolower((unsigned char)c) - 'a' + 10);
    }
    out.push_back(uint16_t(value));
    if (last) return true;
    at = end + 1;
  }
  return true;
}

bool parse_v6(const std::string &text, IpAddress &out) {
  if (text.find(':') == std::string::npos) return false;
  const size_t gap_at = text.find("::");
  std::vector<uint16_t> head, tail;
  bool gap = gap_at != std::string::npos;
  if (gap) {
    if (text.find("::", gap_at + 1) != std::string::npos) return false;  // ":::" or a second "::"
    if (!v6_groups(text.substr(0, gap_at), false, head) || !v6_groups(text.substr(gap_at + 2), true, tail)) return false;
  } else if (!v6_groups(text, true, head)) {
    return false;
  }
  const size_t total = head.size() + tail.size();
  if (gap ? total > 7 : total != 8) return false;
  std::vector<uint16_t> groups = head;
  if (gap) groups.insert(groups.end(), 8 - total, uint16_t(0));
  groups.insert(groups.end(), tail.begin(), tail.end());
  // Canonical text: lowercase hex, no leading zeros, the longest run (>= 2) of zero groups becomes "::".
  size_t best_at = 8, best_len = 0;
  for (size_t i = 0; i < 8;) {
    if (groups[i] != 0) { ++i; continue; }
    size_t j = i;
    while (j < 8 && groups[j] == 0) ++j;
    if (j - i > best_len) { best_len = j - i; best_at = i; }
    i = j;
  }
  if (best_len < 2) best_at = 8;
  std::string result;
  static const char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < 8; ++i) {
    if (i == best_at) {
      result += "::";
      i += best_len - 1;
      continue;
    }
    if (!result.empty() && result.back() != ':') result += ':';
    std::string hex;
    for (int shift = 12; shift >= 0; shift -= 4) {
      const int nibble = (groups[i] >> shift) & 15;
      if (nibble || !hex.empty() || shift == 0) hex += digits[nibble];
    }
    result += hex;
  }
  out.v6 = true;
  out.text = result;
  return true;
}

} // namespace

bool parse_ip_literal(const std::string &text, IpAddress &out) {
  std::string body = text;
  if (body.size() >= 2 && body.front() == '[' && body.back() == ']') body = body.substr(1, body.size() - 2);
  if (body.find('%') != std::string::npos) return false;  // a zone id is machine-local, never a web address
  return parse_v4(body, out) || parse_v6(body, out);
}

bool valid_host_name(const std::string &name, std::string &why) {
  std::string host = name;
  if (!host.empty() && host.back() == '.') host.pop_back();
  if (host.empty()) { why = "the name is empty"; return false; }
  if (host.size() > 253) { why = "the name is longer than 253 characters"; return false; }
  size_t label = 0;
  for (size_t i = 0; i <= host.size(); ++i) {
    if (i == host.size() || host[i] == '.') {
      if (label == 0) { why = "the name has an empty label"; return false; }
      if (label > 63) { why = "a label is longer than 63 characters"; return false; }
      if (host[i - 1] == '-' || host[i - label] == '-') { why = "a label starts or ends with a hyphen"; return false; }
      label = 0;
      continue;
    }
    const unsigned char c = (unsigned char)host[i];
    if (!(std::isalnum(c) || c == '-' || c == '_')) { why = "the name has a character a host name cannot have"; return false; }
    ++label;
  }
  return true;
}

void HostsFile::parse(const std::string &text) {
  names_.clear();
  std::istringstream lines(text);
  std::string line;
  while (std::getline(lines, line)) {
    const size_t hash = line.find('#');
    if (hash != std::string::npos) line.resize(hash);
    std::istringstream words(line);
    std::string address, name;
    if (!(words >> address)) continue;
    IpAddress ip;
    if (!parse_ip_literal(address, ip)) continue;
    while (words >> name) {
      std::string why;
      if (!valid_host_name(name, why)) continue;
      auto &list = names_[lower_ascii(name)];
      if (std::find(list.begin(), list.end(), ip) == list.end()) list.push_back(ip);
    }
  }
}

std::vector<IpAddress> HostsFile::lookup(const std::string &name) const {
  std::string key = lower_ascii(name);
  if (!key.empty() && key.back() == '.') key.pop_back();
  const auto found = names_.find(key);
  return found == names_.end() ? std::vector<IpAddress>{} : found->second;
}

void DnsResolver::set_hosts(HostsFile hosts) {
  std::lock_guard<std::mutex> lock(mutex_);
  hosts_ = std::move(hosts);
}

void DnsResolver::set_policy(DnsPolicy policy) {
  std::lock_guard<std::mutex> lock(mutex_);
  policy_ = policy;
  cache_.clear();
}

void DnsResolver::flush() {
  std::lock_guard<std::mutex> lock(mutex_);
  cache_.clear();
}

size_t DnsResolver::cached() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return cache_.size();
}

void DnsResolver::order(std::vector<IpAddress> &addresses) const {
  std::vector<IpAddress> v4, v6;
  for (const auto &address : addresses) (address.v6 ? v6 : v4).push_back(address);
  switch (policy_.preference) {
    case AddressPreference::IPv4Only: addresses = v4; return;
    case AddressPreference::IPv6Only: addresses = v6; return;
    default: break;
  }
  const bool v6_first = policy_.preference == AddressPreference::PreferIPv6 ||
                        (policy_.preference == AddressPreference::Any && !addresses.empty() && addresses.front().v6);
  const auto &first = v6_first ? v6 : v4;
  const auto &second = v6_first ? v4 : v6;
  addresses.clear();
  if (policy_.preference == AddressPreference::Any) {
    // Alternate the families so one dead family costs a single attempt.
    for (size_t i = 0; i < (std::max)(first.size(), second.size()); ++i) {
      if (i < first.size()) addresses.push_back(first[i]);
      if (i < second.size()) addresses.push_back(second[i]);
    }
  } else {
    addresses = first;
    addresses.insert(addresses.end(), second.begin(), second.end());
  }
}

bool DnsResolver::resolve(const std::string &name, std::vector<IpAddress> &out, DnsFailure &failure) {
  out.clear();
  failure = {};
  IpAddress literal;
  if (parse_ip_literal(name, literal)) {
    std::lock_guard<std::mutex> lock(mutex_);
    out = {literal};
    order(out);
    if (out.empty()) { failure = {"dns.no-address", "that address is not in a family this browser is set to use"}; return false; }
    return true;
  }
  std::string why;
  if (!valid_host_name(name, why)) {
    failure = {"dns.invalid-name", "not a host name I can look up: " + why};
    return false;
  }
  std::string key = lower_ascii(name);
  if (key.back() == '.') key.pop_back();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto hosted = hosts_.lookup(key);
    if (!hosted.empty()) {
      out = std::move(hosted);
      order(out);
      if (out.empty()) { failure = {"dns.no-address", "the hosts file has no address in a family this browser is set to use"}; return false; }
      return true;
    }
    const auto found = cache_.find(key);
    if (found != cache_.end() && found->second.expires > now()) {
      if (!found->second.ok) { failure = found->second.failure; return false; }
      out = found->second.addresses;
      order(out);
      if (out.empty()) { failure = {"dns.no-address", "no address in a family this browser is set to use"}; return false; }
      return true;
    }
  }
  std::vector<IpAddress> answer;
  DnsFailure lookup_failure;
  const bool ok = seams_.system && seams_.system(key, answer, lookup_failure);
  if (!seams_.system) lookup_failure = {"dns.refused", "there is no resolver"};
  std::lock_guard<std::mutex> lock(mutex_);
  if (cache_.size() >= policy_.max_entries) {
    // Drop the entry closest to expiry; the cache is a bound, not a promise.
    auto oldest = cache_.begin();
    for (auto it = cache_.begin(); it != cache_.end(); ++it) if (it->second.expires < oldest->second.expires) oldest = it;
    cache_.erase(oldest);
  }
  Entry entry;
  entry.ok = ok && !answer.empty();
  entry.addresses = answer;
  entry.failure = ok && answer.empty() ? DnsFailure{"dns.not-found", "that name has no addresses"} : lookup_failure;
  entry.stored = now();
  // A timeout says nothing about the name, so it is not remembered as a failure.
  const bool remember = entry.ok || entry.failure.code != "dns.timeout";
  entry.expires = now() + uint64_t(entry.ok ? policy_.ttl_seconds : policy_.negative_ttl_seconds) * 1000;
  if (remember) cache_[key] = entry;
  if (!entry.ok) { failure = entry.failure; return false; }
  out = answer;
  order(out);
  if (out.empty()) { failure = {"dns.no-address", "no address in a family this browser is set to use"}; return false; }
  return true;
}

bool DnsResolver::resolve_for_connection(const std::string &name, bool via_proxy, std::vector<IpAddress> &out,
                                         DnsFailure &failure) {
  if (via_proxy) {
    out.clear();
    failure = {"dns.remote", "the proxy resolves this name; this machine does not"};
    return false;
  }
  return resolve(name, out, failure);
}

namespace {
std::atomic<uint64_t> g_system_lookups{0};
} // namespace
uint64_t system_dns_lookups() { return g_system_lookups.load(); }

DnsResolver::Seams system_dns_seams() {
  DnsResolver::Seams seams;
  seams.now_ms = [] {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
  };
  seams.system = [](const std::string &name, std::vector<IpAddress> &out, DnsFailure &failure) {
    ++g_system_lookups;
#ifdef _WIN32
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
#endif
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *list = nullptr;
    const int code = getaddrinfo(name.c_str(), nullptr, &hints, &list);
    if (code != 0 || !list) {
#ifdef _WIN32
      failure = {code == WSAHOST_NOT_FOUND || code == WSANO_DATA ? "dns.not-found" : code == WSAETIMEDOUT ? "dns.timeout" : "dns.refused",
                 "the system could not resolve that name"};
#else
      failure = {code == EAI_NONAME ? "dns.not-found" : code == EAI_AGAIN ? "dns.timeout" : "dns.refused",
                 std::string("the system could not resolve that name: ") + gai_strerror(code)};
#endif
      return false;
    }
    for (addrinfo *at = list; at; at = at->ai_next) {
      char text[INET6_ADDRSTRLEN] = {0};
      IpAddress ip;
      if (at->ai_family == AF_INET) {
        inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in *>(at->ai_addr)->sin_addr, text, sizeof text);
        ip.v6 = false;
      } else if (at->ai_family == AF_INET6) {
        inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6 *>(at->ai_addr)->sin6_addr, text, sizeof text);
        ip.v6 = true;
      } else continue;
      ip.text = text;
      if (std::find(out.begin(), out.end(), ip) == out.end()) out.push_back(ip);
    }
    freeaddrinfo(list);
    return !out.empty();
  };
  return seams;
}

} // namespace pv
