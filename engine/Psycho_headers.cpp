// PsychoVault original source. See Psycho_headers.hpp.
#include "Psycho_headers.hpp"
#include <algorithm>
#include <cctype>

namespace pv {
namespace {

std::string lowered(std::string s) {
  for (char &c : s) c = char(std::tolower((unsigned char)c));
  return s;
}
std::string trimmed(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace((unsigned char)s[a])) ++a;
  while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
  return s.substr(a, b - a);
}
std::vector<std::string> words(const std::string &s) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && std::isspace((unsigned char)s[i])) ++i;
    size_t j = i;
    while (j < s.size() && !std::isspace((unsigned char)s[j])) ++j;
    if (j > i) out.push_back(s.substr(i, j - i));
    i = j;
  }
  return out;
}
std::string site_of(const std::string &host_in) {
  // Same-site comparison needs a registrable domain; the cookie module owns that rule, but the engine layer
  // cannot depend on it, so two hosts are "same site" here when they share their last two labels.
  std::string host = lowered(host_in);
  size_t last = host.rfind('.');
  if (last == std::string::npos) return host;
  size_t prev = host.rfind('.', last - 1);
  return prev == std::string::npos ? host : host.substr(prev + 1);
}
bool same_origin(const Url &a, const Url &b) {
  return a.scheme == b.scheme && lowered(a.host) == lowered(b.host) && a.effective_port() == b.effective_port();
}
bool is_secure_scheme(const std::string &scheme) { return scheme == "https" || scheme == "wss"; }

} // namespace

// ---- CSP

std::vector<CspPolicy> CspPolicy::parse(const std::string &header_value, bool report_only) {
  std::vector<CspPolicy> out;
  size_t start = 0;
  while (start <= header_value.size()) {
    size_t comma = header_value.find(',', start);
    if (comma == std::string::npos) comma = header_value.size();
    const std::string one = header_value.substr(start, comma - start);
    start = comma + 1;
    if (trimmed(one).empty()) continue;
    CspPolicy policy;
    policy.report_only_ = report_only;
    size_t at = 0;
    while (at <= one.size()) {
      size_t semi = one.find(';', at);
      if (semi == std::string::npos) semi = one.size();
      auto parts = words(one.substr(at, semi - at));
      at = semi + 1;
      if (parts.empty()) continue;
      CspDirective directive;
      directive.name = lowered(parts[0]);
      // A repeated directive keeps its first occurrence, as the specification says.
      bool seen = std::any_of(policy.directives_.begin(), policy.directives_.end(), [&](const CspDirective &d) { return d.name == directive.name; });
      if (seen) continue;
      for (size_t i = 1; i < parts.size(); ++i) {
        const std::string &p = parts[i];
        const std::string low = lowered(p);
        directive.sources.push_back(low.rfind("'nonce-", 0) == 0 || low.rfind("'sha", 0) == 0 ? p : low);
      }
      if (directive.name == "upgrade-insecure-requests") policy.upgrade_ = true;
      if (directive.name == "block-all-mixed-content") policy.block_mixed_ = true;
      policy.directives_.push_back(std::move(directive));
    }
    out.push_back(std::move(policy));
  }
  return out;
}

bool CspPolicy::has(const std::string &directive) const {
  return std::any_of(directives_.begin(), directives_.end(), [&](const CspDirective &d) { return d.name == directive; });
}

const CspDirective *CspPolicy::effective(const std::string &name) const {
  auto find = [&](const char *wanted) -> const CspDirective * {
    for (const auto &d : directives_) if (d.name == wanted) return &d;
    return nullptr;
  };
  // The fallback chains of CSP3.
  static const std::map<std::string, std::vector<const char *>> chains = {
      {"script-src-elem", {"script-src-elem", "script-src", "default-src"}},
      {"script-src", {"script-src", "default-src"}},
      {"style-src-elem", {"style-src-elem", "style-src", "default-src"}},
      {"style-src", {"style-src", "default-src"}},
      {"worker-src", {"worker-src", "child-src", "script-src", "default-src"}},
      {"frame-src", {"frame-src", "child-src", "default-src"}},
      {"child-src", {"child-src", "default-src"}},
      {"img-src", {"img-src", "default-src"}},
      {"font-src", {"font-src", "default-src"}},
      {"media-src", {"media-src", "default-src"}},
      {"object-src", {"object-src", "default-src"}},
      {"connect-src", {"connect-src", "default-src"}},
      {"manifest-src", {"manifest-src", "default-src"}},
  };
  const auto chain = chains.find(name);
  if (chain == chains.end()) return find(name.c_str());  // form-action, base-uri, frame-ancestors: no fallback
  for (const char *candidate : chain->second)
    if (const CspDirective *found = find(candidate)) return found;
  return nullptr;
}

bool CspPolicy::source_matches(const std::string &source, const Url &url, const Url &self) {
  if (source == "*") return url.scheme == "http" || url.scheme == "https" || url.scheme == "ws" || url.scheme == "wss";
  if (source == "'self'") {
    if (same_origin(url, self)) return true;
    // 'self' also covers the secure upgrade of the same host and the matching websocket schemes.
    const bool upgrade = lowered(url.host) == lowered(self.host) &&
        ((self.scheme == "http" && url.scheme == "https") || (self.scheme == "http" && url.scheme == "wss") || (self.scheme == "https" && url.scheme == "wss")) &&
        url.effective_port() == (url.scheme == "https" || url.scheme == "wss" ? 443 : 80);
    return upgrade || (lowered(url.host) == lowered(self.host) && (url.scheme == "ws" || url.scheme == "wss") && url.effective_port() == self.effective_port());
  }
  if (!source.empty() && source[0] == '\'') return false;  // other keywords never match a URL
  // scheme-source: "https:" matches any https URL (and http: also matches https, ws also wss).
  if (source.back() == ':' && source.find("//") == std::string::npos) {
    const std::string scheme = source.substr(0, source.size() - 1);
    if (scheme == url.scheme) return true;
    return (scheme == "http" && url.scheme == "https") || (scheme == "ws" && (url.scheme == "wss" || url.scheme == "https" || url.scheme == "http")) ||
           (scheme == "wss" && url.scheme == "https");
  }
  // host-source: [scheme://]host[:port][/path]
  std::string rest = source, scheme;
  const size_t sep = rest.find("://");
  if (sep != std::string::npos) { scheme = rest.substr(0, sep); rest = rest.substr(sep + 3); }
  std::string path;
  const size_t slash = rest.find('/');
  if (slash != std::string::npos) { path = rest.substr(slash); rest = rest.substr(0, slash); }
  std::string port;
  const size_t colon = rest.rfind(':');
  if (colon != std::string::npos && rest.find(']') == std::string::npos) { port = rest.substr(colon + 1); rest = rest.substr(0, colon); }
  if (scheme.empty()) {
    // With no scheme the source matches the document's own scheme (and its secure upgrade).
    if (!(url.scheme == self.scheme || (self.scheme == "http" && url.scheme == "https") || (self.scheme == "ws" && url.scheme == "wss") ||
          (self.scheme == "https" && url.scheme == "wss")))
      return false;
  } else if (scheme != url.scheme && !(scheme == "http" && url.scheme == "https") && !(scheme == "ws" && url.scheme == "wss") &&
             !(scheme == "wss" && url.scheme == "wss")) {
    return false;
  }
  const std::string host = lowered(url.host);
  if (rest.rfind("*.", 0) == 0) {
    const std::string suffix = rest.substr(1);  // ".example.com"
    if (host.size() <= suffix.size() || host.compare(host.size() - suffix.size(), suffix.size(), suffix) != 0) return false;
  } else if (rest == "*") {
    // any host
  } else if (host != rest) {
    return false;
  }
  // No port in the source means the default port of the URL's own scheme.
  const int default_port = (url.scheme == "https" || url.scheme == "wss") ? 443 : 80;
  if (port.empty() ? int(url.effective_port()) != default_port : (port != "*" && std::to_string(url.effective_port()) != port)) return false;
  if (!path.empty()) {
    const std::string url_path = url.path.empty() ? "/" : url.path;
    if (path.back() == '/') { if (url_path.compare(0, path.size(), path) != 0) return false; }
    else if (url_path != path) return false;
  }
  return true;
}

bool CspPolicy::allows_url(const std::string &directive, const Url &url, const Url &self) const {
  const CspDirective *found = effective(directive);
  if (!found) return true;
  if (found->sources.empty()) return false;  // "script-src" with no value allows nothing
  for (const auto &source : found->sources) {
    if (source == "'none'") continue;
    if (source_matches(source, url, self)) return true;
  }
  return false;
}

bool CspPolicy::allows_inline(const std::string &directive, const std::string &nonce, const std::string &hash_token) const {
  const CspDirective *found = effective(directive);
  if (!found) return true;
  bool unsafe_inline = false, has_nonce_or_hash = false;
  for (const auto &source : found->sources) {
    const std::string low = lowered(source);
    if (low == "'unsafe-inline'") unsafe_inline = true;
    if (low.rfind("'nonce-", 0) == 0 || low.rfind("'sha256-", 0) == 0 || low.rfind("'sha384-", 0) == 0 || low.rfind("'sha512-", 0) == 0) has_nonce_or_hash = true;
    if (!nonce.empty() && low.rfind("'nonce-", 0) == 0 && source.substr(7, source.size() - 8) == nonce) return true;
    if (!hash_token.empty() && low.rfind("'sha", 0) == 0 && source.substr(1, source.size() - 2) == hash_token) return true;
  }
  // A nonce or hash anywhere in the list switches 'unsafe-inline' off, as the specification says.
  return unsafe_inline && !has_nonce_or_hash;
}

bool CspPolicy::allows_eval() const {
  const CspDirective *found = effective("script-src");
  if (!found) return true;
  for (const auto &source : found->sources)
    if (lowered(source) == "'unsafe-eval'") return true;
  return false;
}

bool CspPolicy::allows_navigation_target(const std::string &directive, const Url &url, const Url &self) const {
  return allows_url(directive, url, self);
}

bool CspPolicy::allows_embedder(const Url &ancestor, const Url &self) const {
  const CspDirective *found = effective("frame-ancestors");
  if (!found) return true;
  if (found->sources.empty()) return false;
  for (const auto &source : found->sources) {
    if (source == "'none'") return false;
    if (source == "'self'" ? same_origin(ancestor, self) : source_matches(source, ancestor, ancestor)) return true;
  }
  return false;
}

bool csp_all_allow_url(const std::vector<CspPolicy> &policies, const std::string &directive, const Url &url, const Url &self) {
  for (const auto &policy : policies)
    if (!policy.report_only() && !policy.allows_url(directive, url, self)) return false;
  return true;
}

// ---- Referrer-Policy

ReferrerPolicy default_referrer_policy() { return ReferrerPolicy::StrictOriginWhenCrossOrigin; }

ReferrerPolicy parse_referrer_policy(const std::string &header_value) {
  static const std::map<std::string, ReferrerPolicy> known = {
      {"no-referrer", ReferrerPolicy::NoReferrer}, {"no-referrer-when-downgrade", ReferrerPolicy::NoReferrerWhenDowngrade},
      {"same-origin", ReferrerPolicy::SameOrigin}, {"origin", ReferrerPolicy::Origin},
      {"strict-origin", ReferrerPolicy::StrictOrigin}, {"origin-when-cross-origin", ReferrerPolicy::OriginWhenCrossOrigin},
      {"strict-origin-when-cross-origin", ReferrerPolicy::StrictOriginWhenCrossOrigin}, {"unsafe-url", ReferrerPolicy::UnsafeUrl}};
  ReferrerPolicy result = default_referrer_policy();
  size_t start = 0;
  while (start <= header_value.size()) {
    size_t comma = header_value.find(',', start);
    if (comma == std::string::npos) comma = header_value.size();
    const auto found = known.find(lowered(trimmed(header_value.substr(start, comma - start))));
    if (found != known.end()) result = found->second;
    start = comma + 1;
  }
  return result;
}

std::string referrer_for(ReferrerPolicy policy, const Url &from, const Url &to) {
  if (!from.network() || !to.network()) return {};
  const bool downgrade = from.scheme == "https" && to.scheme == "http";
  const bool same = same_origin(from, to);
  const std::string origin = from.origin() + "/";
  Url bare = from;
  bare.fragment.clear();
  const std::string full = bare.href(false);  // username and password are not part of an Url's href in this engine
  switch (policy) {
    case ReferrerPolicy::NoReferrer: return {};
    case ReferrerPolicy::UnsafeUrl: return full;
    case ReferrerPolicy::Origin: return origin;
    case ReferrerPolicy::SameOrigin: return same ? full : std::string();
    case ReferrerPolicy::NoReferrerWhenDowngrade: return downgrade ? std::string() : full;
    case ReferrerPolicy::StrictOrigin: return downgrade ? std::string() : origin;
    case ReferrerPolicy::OriginWhenCrossOrigin: return same ? full : origin;
    case ReferrerPolicy::StrictOriginWhenCrossOrigin: return same ? full : downgrade ? std::string() : origin;
  }
  return {};
}

// ---- Cross-origin isolation

bool corp_allows(const std::string &header_value, const Url &requester, const Url &resource) {
  const std::string value = lowered(trimmed(header_value));
  if (value.empty() || value == "cross-origin") return true;
  if (value == "same-origin") return same_origin(requester, resource);
  if (value == "same-site") return same_origin(requester, resource) || (site_of(requester.host) == site_of(resource.host) && is_secure_scheme(requester.scheme) == is_secure_scheme(resource.scheme));
  return true;  // an unknown value is ignored, as the specification says
}

Coep parse_coep(const std::string &header_value) {
  // A structured-header token with optional parameters: "require-corp; report-to=..."
  std::string value = lowered(trimmed(header_value.substr(0, header_value.find(';'))));
  if (value == "require-corp") return Coep::RequireCorp;
  if (value == "credentialless") return Coep::Credentialless;
  return Coep::UnsafeNone;
}

bool coep_allows_load(Coep coep, bool cross_origin, bool cors_mode, const std::string &corp_header, const Url &requester, const Url &resource) {
  if (coep == Coep::UnsafeNone || !cross_origin || cors_mode) return true;
  if (coep == Coep::Credentialless) return true;  // credentials are dropped instead, so no opt-in is needed
  // require-corp: the resource has to opt in with a header, and that header has to permit this requester.
  if (trimmed(corp_header).empty()) return false;
  return corp_allows(corp_header, requester, resource);
}

Coop parse_coop(const std::string &header_value) {
  std::string value = lowered(trimmed(header_value.substr(0, header_value.find(';'))));
  if (value == "same-origin") return Coop::SameOrigin;
  if (value == "same-origin-allow-popups") return Coop::SameOriginAllowPopups;
  return Coop::UnsafeNone;
}

bool coop_requires_new_group(Coop current, const Url &current_url, Coop next, const Url &next_url) {
  if (current == Coop::UnsafeNone && next == Coop::UnsafeNone) return false;
  // Both sides must agree on the same policy and be one origin to stay together.
  if (current == next && same_origin(current_url, next_url) && current != Coop::UnsafeNone) return false;
  // same-origin-allow-popups keeps opened unsafe-none popups; that case belongs to the opener side, not to a navigation.
  if (current == Coop::SameOriginAllowPopups && next == Coop::UnsafeNone) return false;
  return true;
}

} // namespace pv
