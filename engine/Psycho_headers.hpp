// PsychoVault original source. P4/S108: the response headers that decide what a page may load and share.
// Content-Security-Policy (the directives a browser needs most, with fallbacks and several policies at
// once), Referrer-Policy (all eight values), and the cross-origin isolation trio (CORP, COEP, COOP). Each
// is parsed as data and asked a plain question; nothing here fetches or blocks by itself.
#pragma once
#include "Psycho_base.hpp"
#include <map>
#include <string>
#include <vector>

namespace pv {

// ---- Content-Security-Policy
struct CspSource {
  std::string text;  // as written, lower-cased except for nonce and hash payloads
};

struct CspDirective {
  std::string name;
  std::vector<std::string> sources;
};

class CspPolicy {
public:
  // One header value (several policies in one field are separated by commas and parsed as separate policies).
  // `report_only` policies are parsed but do not enforce.
  static std::vector<CspPolicy> parse(const std::string &header_value, bool report_only);
  bool report_only() const { return report_only_; }
  bool has(const std::string &directive) const;
  // Whether a load of `url` for `directive` ("script-src", "img-src", "connect-src", "style-src", "font-src",
  // "frame-src", "media-src", "object-src", "worker-src", ...) is allowed for a document at `self`. The fallback
  // chain applies (worker-src -> child-src -> script-src -> default-src, etc.). No matching directive allows.
  bool allows_url(const std::string &directive, const Url &url, const Url &self) const;
  // Inline script or style: allowed by 'unsafe-inline' (unless a nonce or hash is present, which turns it off),
  // a matching nonce, or a matching hash given as the base64 digest text "sha256-...".
  bool allows_inline(const std::string &directive, const std::string &nonce, const std::string &hash_token) const;
  bool allows_eval() const;
  // form-action, base-uri.
  bool allows_navigation_target(const std::string &directive, const Url &url, const Url &self) const;
  // frame-ancestors, asked about each ancestor's URL.
  bool allows_embedder(const Url &ancestor, const Url &self) const;
  bool upgrade_insecure_requests() const { return upgrade_; }
  bool block_all_mixed_content() const { return block_mixed_; }
  const std::vector<CspDirective> &directives() const { return directives_; }

private:
  const CspDirective *effective(const std::string &directive) const;
  static bool source_matches(const std::string &source, const Url &url, const Url &self);
  std::vector<CspDirective> directives_;
  bool report_only_ = false, upgrade_ = false, block_mixed_ = false;
};

// True when every enforcing policy in the list allows it.
bool csp_all_allow_url(const std::vector<CspPolicy> &policies, const std::string &directive, const Url &url, const Url &self);

// ---- Referrer-Policy
enum class ReferrerPolicy {
  NoReferrer, NoReferrerWhenDowngrade, SameOrigin, Origin, StrictOrigin, OriginWhenCrossOrigin,
  StrictOriginWhenCrossOrigin, UnsafeUrl
};
// The last token I recognise wins (RFC: fallbacks are written first). Unknown or empty gives the default.
ReferrerPolicy parse_referrer_policy(const std::string &header_value);
ReferrerPolicy default_referrer_policy();
// The Referer to send, or "" for none. Credentials and the fragment never travel.
std::string referrer_for(ReferrerPolicy policy, const Url &from, const Url &to);

// ---- Cross-origin isolation
// CORP: may `requester` (the document's URL) load a resource whose response carried this header?
bool corp_allows(const std::string &header_value, const Url &requester, const Url &resource);
enum class Coep { UnsafeNone, RequireCorp, Credentialless };
Coep parse_coep(const std::string &header_value);
// Under COEP require-corp (or credentialless), a cross-origin no-cors load must carry a permitting CORP
// header (credentialless relaxes this by dropping credentials, so it passes without one).
bool coep_allows_load(Coep coep, bool cross_origin, bool cors_mode, const std::string &corp_header, const Url &requester, const Url &resource);
enum class Coop { UnsafeNone, SameOriginAllowPopups, SameOrigin };
Coop parse_coop(const std::string &header_value);
// Whether a navigation between two documents must end the opener relationship (a new browsing context group).
bool coop_requires_new_group(Coop current, const Url &current_url, Coop next, const Url &next_url);

} // namespace pv
