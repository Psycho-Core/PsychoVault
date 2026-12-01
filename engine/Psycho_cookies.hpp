// PsychoVault original source. I keep cookies in my own jar so a page gets the
// cookies it set and nothing else.
#pragma once
#include "../engine/Psycho_base.hpp"
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace pv {

enum class SameSite { Lax, Strict, None };

struct StoredCookie {
  std::string name, value, domain, path = "/";
  // When the jar first stored a cookie of this name, domain and path; an overwrite keeps it. The Cookie header
  // lists older cookies first within one path length.
  double created = 0;
  // Unmarked cookies are Lax, as browsers treat them today.
  SameSite same_site = SameSite::Lax;
  // A "Partitioned" cookie belongs to one top-level site and is only sent while that site is on top
  // (empty: an ordinary cookie, shared everywhere it matches).
  std::string partition;
  // Seconds since the epoch. A negative value means this cookie lasts only as
  // long as the browser session.
  double expires = -1;
  bool secure = false, http_only = false;
  // A host-only cookie is only sent back to the exact host that set it.
  bool host_only = true;
};

// What the jar needs to know about a request to apply SameSite and partitioning.
struct CookieContext {
  // The request's site is the same site as the top-level page. A top-level navigation is same-site from the
  // address bar, and cross-site when a link on another site led here.
  bool same_site_request = true;
  bool top_level_navigation = false;  // a navigation of the top-level page (not a subresource or frame)
  bool safe_method = true;            // GET or HEAD (anything else is an unsafe method for Lax)
  std::string top_level_site;         // the page on top, for partitioned cookies
};

// The registrable domain this jar treats as a "site" for cookie purposes: the host with one label more than
// a public suffix. The suffix list here is short and conservative (see Psycho_cookies.cpp), so a host under
// a suffix it does not know is treated as its own site's parent: "co.example.uk" is not split. Exposed for tests.
std::string cookie_site_of(const std::string &host);
// True when `domain` is a public suffix (or a single label), so no site may claim it with a Domain attribute.
bool cookie_domain_is_public_suffix(const std::string &domain);

// I am the cookie jar for one profile. Every method takes the URL the cookie is
// for, because matching is done against the request and never against a guess.
class CookieJar {
public:
  // I read one Set-Cookie header value, or one document.cookie assignment.
  // Returns whether the cookie was accepted (a refused or expiring one returns false). `top_level_site` is the
  // page on top, which a Partitioned cookie is bound to.
  bool set_from_header(const Url &url, const std::string &header, double now,
                       const std::string &top_level_site = {});
  // I read a document.cookie assignment. It may carry attributes, but it can
  // never mark a cookie HttpOnly.
  void set_from_document(const Url &url, const std::string &pair, double now);
  // I build the Cookie header for a request. An empty result means no header.
  std::string header_for(const Url &url, double now, bool cross_site = false,
                         bool block_third_party = false) const;
  // The same, with SameSite and partition rules applied from the request's context. Cookies are listed
  // longest path first, then oldest first, as RFC 6265 says.
  std::string header_for(const Url &url, double now, const CookieContext &context) const;
  // I build what document.cookie should return, which never includes HttpOnly.
  std::string document_string(const Url &url, double now) const;
  void clear();
  size_t size() const;
  Json to_json() const;
  void from_json(const Json &json);
  // The renderer sees only cookies document.cookie may read for this URL.
  Json renderer_state_for(const Url &url, double now) const;
  // Merge a renderer-visible snapshot back without ever replacing HttpOnly or
  // cookies belonging to another host.
  void merge_renderer_state(const Url &url, const Json &json, double now);
  std::vector<StoredCookie> cookies() const;

private:
  mutable std::mutex mutex_;
  std::map<std::string, StoredCookie> jar_;
  bool store(const Url &url, const std::string &text, double now, bool from_document, const std::string &top_level_site);
  bool accept_locked(const Url &url, StoredCookie &cookie, bool from_document, double now);
  void evict_locked(const std::string &domain);
  static std::string key_for(const StoredCookie &cookie);
  static bool domain_matches(const StoredCookie &cookie, const std::string &host);
  static bool path_matches(const StoredCookie &cookie, const std::string &path);
  static bool fresh(const StoredCookie &cookie, double now);
  static double parse_date(const std::string &text);
  static std::string normalize_path(const std::string &path);
};
} // namespace pv
