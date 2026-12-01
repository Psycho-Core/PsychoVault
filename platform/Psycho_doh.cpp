// PsychoVault original source. See Psycho_doh.hpp.
#include "Psycho_doh.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <memory>
#include <set>

namespace pv {
namespace {

std::string lowered(std::string s) {
  for (char &c : s) c = char(std::tolower((unsigned char)c));
  return s;
}

uint16_t u16(const std::string &w, size_t at) { return uint16_t((uint8_t(w[at]) << 8) | uint8_t(w[at + 1])); }
uint32_t u32(const std::string &w, size_t at) {
  return (uint32_t(uint8_t(w[at])) << 24) | (uint32_t(uint8_t(w[at + 1])) << 16) | (uint32_t(uint8_t(w[at + 2])) << 8) | uint8_t(w[at + 3]);
}

// A name at `at`, with compression pointers followed (at most 64 jumps, only backwards or to earlier bytes).
// `next` is where the name ends in the original position.
bool read_name(const std::string &w, size_t at, std::string &name, size_t &next) {
  name.clear();
  size_t pos = at;
  bool jumped = false;
  int jumps = 0;
  size_t total = 0;
  for (;;) {
    if (pos >= w.size()) return false;
    const uint8_t len = uint8_t(w[pos]);
    if ((len & 0xC0) == 0xC0) {
      if (pos + 1 >= w.size()) return false;
      const size_t target = size_t(((len & 0x3F) << 8) | uint8_t(w[pos + 1]));
      if (!jumped) next = pos + 2;
      jumped = true;
      if (++jumps > 64 || target >= w.size()) return false;
      pos = target;
      continue;
    }
    if (len & 0xC0) return false;  // the 01 and 10 label types are not in use
    if (len == 0) {
      if (!jumped) next = pos + 1;
      return true;
    }
    if (pos + 1 + len > w.size()) return false;
    total += size_t(len) + 1;
    if (total > 255) return false;
    if (!name.empty()) name.push_back('.');
    name.append(w, pos + 1, len);
    pos += 1 + len;
  }
}

std::string ip_text_from_bytes(const std::string &w, size_t at, bool v6) {
  if (!v6) return std::to_string(uint8_t(w[at])) + "." + std::to_string(uint8_t(w[at + 1])) + "." + std::to_string(uint8_t(w[at + 2])) + "." + std::to_string(uint8_t(w[at + 3]));
  static const char digits[] = "0123456789abcdef";
  std::string text;
  for (int g = 0; g < 8; ++g) {
    if (g) text.push_back(':');
    const uint16_t v = u16(w, at + size_t(g) * 2);
    text.push_back(digits[v >> 12]); text.push_back(digits[(v >> 8) & 15]); text.push_back(digits[(v >> 4) & 15]); text.push_back(digits[v & 15]);
  }
  return text;
}

bool fail(DnsFailure &failure, const char *code, const std::string &message) {
  failure = {code, message};
  return false;
}

bool loopback_http(const std::string &url) {
  return url.rfind("http://127.0.0.1", 0) == 0 || url.rfind("http://localhost", 0) == 0 || url.rfind("http://[::1]", 0) == 0;
}

} // namespace

std::string base64url_unpadded(const std::string &bytes) {
  static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  size_t i = 0;
  while (i + 2 < bytes.size()) {
    const uint32_t v = (uint32_t(uint8_t(bytes[i])) << 16) | (uint32_t(uint8_t(bytes[i + 1])) << 8) | uint8_t(bytes[i + 2]);
    out.push_back(table[v >> 18]); out.push_back(table[(v >> 12) & 63]); out.push_back(table[(v >> 6) & 63]); out.push_back(table[v & 63]);
    i += 3;
  }
  if (i + 1 == bytes.size()) {
    const uint32_t v = uint32_t(uint8_t(bytes[i])) << 16;
    out.push_back(table[v >> 18]); out.push_back(table[(v >> 12) & 63]);
  } else if (i + 2 == bytes.size()) {
    const uint32_t v = (uint32_t(uint8_t(bytes[i])) << 16) | (uint32_t(uint8_t(bytes[i + 1])) << 8);
    out.push_back(table[v >> 18]); out.push_back(table[(v >> 12) & 63]); out.push_back(table[(v >> 6) & 63]);
  }
  return out;
}

std::string dns_build_query(const std::string &name, uint16_t type, uint16_t id) {
  std::string q;
  q.push_back(char(id >> 8)); q.push_back(char(id & 255));
  q.push_back(1); q.push_back(0);           // flags: recursion desired
  q.push_back(0); q.push_back(1);           // one question
  q.append(6, '\0');                        // no answer, authority or additional records
  std::string host = name;
  if (!host.empty() && host.back() == '.') host.pop_back();
  size_t start = 0;
  while (start <= host.size()) {
    size_t dot = host.find('.', start);
    if (dot == std::string::npos) dot = host.size();
    const size_t len = dot - start;
    if (len == 0 || len > 63) return {};   // a name that cannot be a question
    q.push_back(char(len));
    q.append(host, start, len);
    start = dot + 1;
  }
  q.push_back(0);
  q.push_back(char(type >> 8)); q.push_back(char(type & 255));
  q.push_back(0); q.push_back(1);           // class IN
  return q;
}

bool dns_parse_response(const std::string &w, const std::string &name, uint16_t type, uint16_t expect_id, DnsAnswer &out,
                        DnsFailure &failure) {
  out = DnsAnswer{};
  failure = {};
  if (w.size() < 12) return fail(failure, "dns.refused", "the DNS answer is too short to be one");
  if (u16(w, 0) != expect_id) return fail(failure, "dns.refused", "the DNS answer is for another question");
  const uint16_t flags = u16(w, 2);
  if (!(flags & 0x8000)) return fail(failure, "dns.refused", "that was a question, not an answer");
  if (flags & 0x0200) return fail(failure, "dns.refused", "the DNS answer was cut short (truncated)");
  const int rcode = flags & 15;
  if (rcode == 3) return fail(failure, "dns.not-found", "that name does not exist");
  if (rcode != 0) return fail(failure, "dns.refused", "the DNS server answered with error " + std::to_string(rcode));
  const uint16_t questions = u16(w, 4), answers = u16(w, 6);
  size_t at = 12;
  for (uint16_t i = 0; i < questions; ++i) {
    std::string skipped;
    if (!read_name(w, at, skipped, at) || at + 4 > w.size()) return fail(failure, "dns.refused", "the DNS answer's question is damaged");
    at += 4;
  }
  std::set<std::string> wanted{lowered(name.size() && name.back() == '.' ? name.substr(0, name.size() - 1) : name)};
  struct Record { std::string owner; uint16_t type; uint32_t ttl; size_t data; uint16_t length; };
  std::vector<Record> records;
  for (uint16_t i = 0; i < answers; ++i) {
    std::string owner;
    if (!read_name(w, at, owner, at) || at + 10 > w.size()) return fail(failure, "dns.refused", "a DNS record is damaged");
    const uint16_t rtype = u16(w, at), rclass = u16(w, at + 2), length = u16(w, at + 8);
    const uint32_t ttl = u32(w, at + 4);
    at += 10;
    if (at + length > w.size()) return fail(failure, "dns.refused", "a DNS record runs past the end of the answer");
    if (rclass == 1) records.push_back({lowered(owner), rtype, ttl, at, length});
    at += length;
  }
  // Follow CNAMEs: an address counts when its owner is the name asked for or anything a CNAME led to.
  for (int round = 0; round < 8; ++round) {
    bool grew = false;
    for (const Record &r : records) {
      if (r.type != 5 || !wanted.count(r.owner)) continue;
      std::string target;
      size_t unused = 0;
      if (!read_name(w, r.data, target, unused)) return fail(failure, "dns.refused", "a CNAME record is damaged");
      if (wanted.insert(lowered(target)).second) grew = true;
    }
    if (!grew) break;
  }
  uint32_t smallest = 0xFFFFFFFFu;
  for (const Record &r : records) {
    if (r.type != type || !wanted.count(r.owner)) continue;
    if (type == 1 && r.length == 4) out.addresses.push_back({false, ip_text_from_bytes(w, r.data, false)});
    else if (type == 28 && r.length == 16) {
      IpAddress ip;
      if (parse_ip_literal(ip_text_from_bytes(w, r.data, true), ip)) out.addresses.push_back(ip);
    } else continue;
    smallest = std::min(smallest, r.ttl);
  }
  if (out.addresses.empty()) return fail(failure, "dns.not-found", "that name has no addresses of the kind asked for");
  out.ttl = smallest == 0xFFFFFFFFu ? 0 : smallest;
  return true;
}

DohMode parse_doh_mode(const std::string &text) {
  const std::string t = lowered(text);
  return t == "automatic" ? DohMode::Automatic : t == "secure" ? DohMode::Secure : DohMode::Off;
}

std::string doh_expand_template(const DohConfig &config, const std::string &wire) {
  std::string t = config.template_url;
  const bool https = t.rfind("https://", 0) == 0;
  if (!https && !(config.allow_insecure_loopback && loopback_http(t))) return {};
  for (unsigned char c : t) if (c <= 0x20 || c == 0x7f || c == '"' || c == '<' || c == '>' || c == '\\' || c == '^' || c == '`') return {};
  const size_t scheme_end = t.find("://") + 3;
  if (scheme_end >= t.size() || t[scheme_end] == '/' ) return {};     // no host
  const std::string encoded = base64url_unpadded(wire);
  auto replace = [&](const std::string &token, const std::string &with) {
    const size_t at = t.find(token);
    if (at == std::string::npos) return false;
    t.replace(at, token.size(), with);
    return true;
  };
  if (replace("{?dns}", "?dns=" + encoded)) return t;
  if (replace("{dns}", encoded)) return t;
  if (t.find('{') != std::string::npos) return {};                      // an expression I do not understand
  return t + (t.find('?') == std::string::npos ? "?dns=" : "&dns=") + encoded;
}

DnsLookup make_doh_lookup(const DohConfig &config, DohHttpGet http_get, DnsLookup system_lookup,
                          std::function<uint64_t()> now_ms) {
  if (!now_ms) now_ms = [] {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
  };
  auto down_until = std::make_shared<std::atomic<uint64_t>>(0);
  return [config, http_get, system_lookup, now_ms, down_until](const std::string &name, std::vector<IpAddress> &out, DnsFailure &failure) {
    if (config.mode == DohMode::Off || (config.mode == DohMode::Automatic && config.template_url.empty()))
      return system_lookup(name, out, failure);
    if (config.template_url.empty()) return fail(failure, "dns.refused", "secure DNS is on but no DoH template is set");
    if (now_ms() < down_until->load()) {
      // The server was unreachable a moment ago: do not make every name wait to find that out again.
      if (config.mode == DohMode::Automatic) return system_lookup(name, out, failure);
      return fail(failure, "dns.refused", "the DoH server could not be reached a moment ago");
    }
    out.clear();
    DnsFailure last;
    bool any_answer = false, authoritative_miss = false;
    for (const uint16_t type : {uint16_t(1), uint16_t(28)}) {
      const std::string query = dns_build_query(name, type, 0);
      if (query.empty()) return fail(failure, "dns.invalid-name", "that name cannot be sent as a DNS question");
      const std::string url = doh_expand_template(config, query);
      if (url.empty()) return fail(failure, "dns.refused", "the DoH template is not usable (it must be an https address)");
      std::string body, error;
      if (!http_get || !http_get(url, body, error)) {
        // A transport failure says the server is not there; asking again for AAAA would only repeat the wait.
        last = {"dns.refused", "the DoH server could not be reached: " + error};
        down_until->store(now_ms() + 30000);
        break;
      }
      DnsAnswer answer;
      DnsFailure parse_failure;
      if (dns_parse_response(body, name, type, 0, answer, parse_failure)) {
        any_answer = true;
        for (const auto &ip : answer.addresses) if (std::find(out.begin(), out.end(), ip) == out.end()) out.push_back(ip);
      } else {
        last = parse_failure;
        if (parse_failure.code == "dns.not-found") authoritative_miss = true;
      }
    }
    if (any_answer) return true;
    // A "no such name" is an answer, so it is not retried over plain DNS; an unreachable or broken DoH server is
    // a transport problem, and only Automatic mode works around that.
    if (authoritative_miss) return fail(failure, "dns.not-found", last.message);
    if (config.mode == DohMode::Automatic) return system_lookup(name, out, failure);
    failure = last.code.empty() ? DnsFailure{"dns.refused", "the DoH server gave no answer"} : last;
    return false;
  };
}

} // namespace pv
