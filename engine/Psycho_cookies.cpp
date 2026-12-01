// PsychoVault original source. My cookie jar follows the matching rules I rely
// on: host and domain matching, path prefixes, expiry and HttpOnly.
#include "Psycho_cookies.hpp"
#include <algorithm>
#include <cctype>

namespace pv {
namespace {
std::string lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(),
                 [](unsigned char c) { return char(std::tolower(c)); });
  return text;
}
std::string trim(const std::string &text) {
  size_t begin = 0, end = text.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])))
    ++begin;
  while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
    --end;
  return text.substr(begin, end - begin);
}
std::vector<std::string> split(const std::string &text, char separator) {
  std::vector<std::string> out;
  std::string current;
  for (char c : text) {
    if (c == separator) {
      out.push_back(current);
      current.clear();
    } else
      current += c;
  }
  out.push_back(current);
  return out;
}
int month_from(const std::string &name) {
  static const char *months[] = {"jan", "feb", "mar", "apr", "may", "jun",
                                 "jul", "aug", "sep", "oct", "nov", "dec"};
  auto low = lower(name.substr(0, 3));
  for (int i = 0; i < 12; ++i)
    if (low == months[i])
      return i;
  return -1;
}
// I turn a civil date into seconds since the epoch so expiry needs no library.
double days_from_civil(int year, int month, int day) {
  year -= month <= 2;
  int era = (year >= 0 ? year : year - 399) / 400;
  unsigned yoe = unsigned(year - era * 400);
  unsigned doy = unsigned((153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1);
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return double(era * 146097 + int(doe) - 719468) * 86400.0;
}
} // namespace

std::string CookieJar::normalize_path(const std::string &path) {
  if (path.empty())
    return "/";
  auto slash = path.find('?');
  std::string clean = slash == std::string::npos ? path : path.substr(0, slash);
  if (clean.empty() || clean[0] != '/')
    clean = "/" + clean;
  // A default path is everything up to the last slash.
  auto last = clean.rfind('/');
  if (last == std::string::npos || last == 0)
    return "/";
  return clean.substr(0, last);
}

double CookieJar::parse_date(const std::string &text) {
  // I read the common cookie date forms: "Wed, 21 Oct 2015 07:28:00 GMT" and
  // "21-Oct-2015 07:28:00".
  std::string cleaned;
  for (char c : text) {
    if (c == ',' || c == '-')
      cleaned += ' ';
    else
      cleaned += c;
  }
  auto parts = split(cleaned, ' ');
  std::vector<std::string> words;
  for (auto &part : parts) {
    auto value = trim(part);
    if (!value.empty())
      words.push_back(value);
  }
  int day = -1, month = -1, year = -1, hour = 0, minute = 0, second = 0;
  for (auto &word : words) {
    if (month < 0 && month_from(word) >= 0 && word.size() >= 3) {
      month = month_from(word);
      continue;
    }
    if (word.find(':') != std::string::npos) {
      auto clock = split(word, ':');
      if (clock.size() == 3) {
        hour = std::atoi(clock[0].c_str());
        minute = std::atoi(clock[1].c_str());
        second = std::atoi(clock[2].c_str());
      }
      continue;
    }
    if (word.size() == 4 && std::all_of(word.begin(), word.end(), [](unsigned char c) {
          return std::isdigit(c) != 0;
        })) {
      year = std::atoi(word.c_str());
      continue;
    }
    if (day < 0 && !word.empty() &&
        std::all_of(word.begin(), word.end(),
                    [](unsigned char c) { return std::isdigit(c) != 0; }))
      day = std::atoi(word.c_str());
  }
  if (day < 1 || day > 31 || month < 0 || year < 1601)
    return -1;
  return days_from_civil(year, month + 1, day) + hour * 3600 + minute * 60 + second;
}

std::string CookieJar::key_for(const StoredCookie &cookie) {
  return lower(cookie.domain) + "|" + cookie.path + "|" + cookie.name;
}

bool CookieJar::domain_matches(const StoredCookie &cookie, const std::string &host) {
  auto target = lower(host), domain = lower(cookie.domain);
  if (cookie.host_only)
    return target == domain;
  if (target == domain)
    return true;
  // A domain cookie matches a subdomain, and never a bare suffix that is not a
  // label boundary.
  if (target.size() <= domain.size() + 1)
    return false;
  return target.compare(target.size() - domain.size(), domain.size(), domain) == 0 &&
         target[target.size() - domain.size() - 1] == '.';
}

bool CookieJar::path_matches(const StoredCookie &cookie, const std::string &path) {
  if (cookie.path == "/" || cookie.path.empty())
    return true;
  if (path.compare(0, cookie.path.size(), cookie.path) != 0)
    return false;
  return path.size() == cookie.path.size() || cookie.path.back() == '/' ||
         path[cookie.path.size()] == '/';
}

bool CookieJar::fresh(const StoredCookie &cookie, double now) {
  return cookie.expires < 0 || cookie.expires > now;
}

namespace {

// A short, conservative list of public suffixes with more than one label (and a few hosting suffixes under
// which unrelated people get subdomains). The full Public Suffix List is a data file I do not carry yet, so a
// suffix missing from here is not protected from a "Domain=" claim beyond the single-label rule below.
const char *const kMultiLabelSuffixes[] = {
    "co.uk", "org.uk", "ac.uk", "gov.uk", "me.uk", "ltd.uk", "plc.uk", "net.uk", "sch.uk",
    "com.au", "net.au", "org.au", "edu.au", "gov.au", "co.nz", "org.nz", "net.nz", "govt.nz",
    "co.jp", "ne.jp", "or.jp", "ac.jp", "go.jp", "com.br", "net.br", "org.br", "com.cn", "net.cn", "org.cn",
    "com.mx", "co.in", "net.in", "org.in", "co.za", "org.za", "com.tr", "com.sg", "com.hk", "co.kr", "or.kr",
    "com.ar", "com.co", "com.tw", "com.ua", "co.il", "co.id", "com.my", "com.ph", "com.vn", "com.eg", "com.sa",
    "github.io", "gitlab.io", "herokuapp.com", "blogspot.com", "appspot.com", "netlify.app", "vercel.app",
    "pages.dev", "workers.dev", "cloudfront.net", "azurewebsites.net", "web.app", "firebaseapp.com",
    "s3.amazonaws.com", "compute.amazonaws.com", "myshopify.com", "wordpress.com", "tumblr.com"};

bool is_ip_literal(const std::string &host) {
  if (host.empty()) return false;
  if (host.find(':') != std::string::npos) return true;
  return std::all_of(host.begin(), host.end(), [](unsigned char c) { return std::isdigit(c) || c == '.'; });
}

bool has_control(const std::string &text) {
  return std::any_of(text.begin(), text.end(), [](unsigned char c) { return (c < 0x20 && c != '\t') || c == 0x7f; });
}

} // namespace

bool cookie_domain_is_public_suffix(const std::string &domain_in) {
  std::string domain = lower(domain_in);
  while (!domain.empty() && domain.back() == '.') domain.pop_back();
  if (domain.empty()) return true;
  if (domain.find('.') == std::string::npos) return true;  // a single label ("com", "localhost") is never a site
  for (const char *suffix : kMultiLabelSuffixes)
    if (domain == suffix) return true;
  return false;
}

std::string cookie_site_of(const std::string &host_in) {
  std::string host = lower(host_in);
  if (host.empty() || is_ip_literal(host)) return host;
  // The longest known suffix the host ends with; otherwise the last label.
  size_t suffix_labels = 1;
  for (const char *suffix : kMultiLabelSuffixes) {
    const std::string text = suffix;
    if (host == text) return host;
    if (host.size() > text.size() + 1 && host.compare(host.size() - text.size(), text.size(), text) == 0 &&
        host[host.size() - text.size() - 1] == '.')
      suffix_labels = std::max<size_t>(suffix_labels, size_t(std::count(text.begin(), text.end(), '.')) + 1);
  }
  std::vector<std::string> labels = split(host, '.');
  if (labels.size() <= suffix_labels) return host;
  std::string site;
  for (size_t i = labels.size() - suffix_labels - 1; i < labels.size(); ++i) site += (site.empty() ? "" : ".") + labels[i];
  return site;
}

bool CookieJar::set_from_header(const Url &url, const std::string &header, double now,
                                const std::string &top_level_site) {
  return store(url, header, now, false, top_level_site);
}

void CookieJar::set_from_document(const Url &url, const std::string &pair, double now) {
  store(url, pair, now, true, std::string());
}

void CookieJar::evict_locked(const std::string &domain) {
  auto oldest = [&](bool only_domain) {
    auto found = jar_.end();
    for (auto it = jar_.begin(); it != jar_.end(); ++it) {
      if (only_domain && lower(it->second.domain) != domain) continue;
      if (found == jar_.end() || it->second.created < found->second.created) found = it;
    }
    return found;
  };
  size_t in_domain = 0;
  for (const auto &entry : jar_) if (lower(entry.second.domain) == domain) ++in_domain;
  while (in_domain > 180) {
    auto victim = oldest(true);
    if (victim == jar_.end()) break;
    jar_.erase(victim);
    --in_domain;
  }
  while (jar_.size() > 3000) {
    auto victim = oldest(false);
    if (victim == jar_.end()) break;
    jar_.erase(victim);
  }
}

// The rules a cookie must pass to be kept, whoever supplied it. Called with the jar locked.
bool CookieJar::accept_locked(const Url &url, StoredCookie &cookie, bool from_document, double now) {
  const bool secure_origin = url.scheme == "https";
  if (cookie.name.size() + cookie.value.size() > 4096) return false;
  if (has_control(cookie.name) || has_control(cookie.value)) return false;
  if (cookie.domain.size() > 253 || cookie.path.size() > 1024) return false;
  if (cookie.secure && !secure_origin) return false;
  if (cookie.same_site == SameSite::None && !cookie.secure) return false;
  const std::string name = lower(cookie.name);
  if (name.rfind("__secure-", 0) == 0 && !(cookie.secure && secure_origin)) return false;
  if (name.rfind("__host-", 0) == 0 && !(cookie.secure && secure_origin && cookie.host_only && cookie.path == "/")) return false;
  if (!cookie.partition.empty() && !cookie.secure) return false;
  if (cookie.expires > now + 400.0 * 86400.0) cookie.expires = now + 400.0 * 86400.0;
  for (const auto &entry : jar_) {
    const StoredCookie &old = entry.second;
    if (old.name != cookie.name) continue;
    // A script cannot replace a cookie it cannot see.
    if (from_document && old.http_only && key_for(old) == key_for(cookie)) return false;
    // A page loaded over http cannot overwrite or shadow a Secure cookie.
    if (!secure_origin && old.secure && fresh(old, now) &&
        (domain_matches(old, url.host) || domain_matches(cookie, old.domain)) && path_matches(old, cookie.path))
      return false;
  }
  return true;
}

bool CookieJar::store(const Url &url, const std::string &text, double now, bool from_document,
                      const std::string &top_level_site) {
  auto parts = split(text, ';');
  if (parts.empty())
    return false;
  auto pair = parts[0];
  auto equals = pair.find('=');
  if (equals == std::string::npos)
    return false;
  StoredCookie cookie;
  cookie.name = trim(pair.substr(0, equals));
  cookie.value = trim(pair.substr(equals + 1));
  if (cookie.name.empty())
    return false;
  const std::string host = lower(url.host);
  cookie.domain = host;
  cookie.host_only = true;
  bool default_path = true;
  bool expired = false;
  bool has_max_age = false, has_expires = false, partitioned = false;
  double expires_date = -1;
  for (size_t i = 1; i < parts.size(); ++i) {
    auto attribute = trim(parts[i]);
    auto split_at = attribute.find('=');
    auto name = lower(trim(attribute.substr(0, split_at)));
    auto value = split_at == std::string::npos ? std::string() : trim(attribute.substr(split_at + 1));
    if (value.size() > 1024) return false;
    if (name == "domain" && !value.empty()) {
      auto domain = lower(value);
      if (!domain.empty() && domain[0] == '.')
        domain = domain.substr(1);
      // A domain the host does not belong to is refused outright, and so is a public suffix (a "supercookie"),
      // unless the host is that very name, in which case the cookie simply stays host-only.
      const bool belongs = domain == host ||
          (host.size() > domain.size() && host.compare(host.size() - domain.size(), domain.size(), domain) == 0 &&
           host[host.size() - domain.size() - 1] == '.');
      if (!belongs) return false;
      if (cookie_domain_is_public_suffix(domain)) {
        if (domain != host) return false;
      } else if (is_ip_literal(host)) {
        if (domain != host) return false;
      } else {
        cookie.domain = domain;
        cookie.host_only = false;
      }
    } else if (name == "path" && !value.empty()) {
      cookie.path = value[0] == '/' ? value : "/";
      default_path = false;
    } else if (name == "expires") {
      // Max-Age wins over Expires whatever order the two appear in, so I keep
      // the date aside until I know no Max-Age was given.
      double when = parse_date(value);
      if (when > 0)
        expires_date = when;
      has_expires = when > 0;
    } else if (name == "max-age" && !has_max_age) {
      has_max_age = true;
      int seconds = std::atoi(value.c_str());
      if (seconds <= 0) {
        expired = true;
        cookie.expires = 0;
      } else
        cookie.expires = now + seconds;
    } else if (name == "secure") {
      cookie.secure = true;
    } else if (name == "httponly") {
      // A script cannot create an HttpOnly cookie, whatever it writes.
      if (!from_document)
        cookie.http_only = true;
    } else if (name == "samesite") {
      const std::string mode = lower(value);
      cookie.same_site = mode == "strict" ? SameSite::Strict : mode == "none" ? SameSite::None : SameSite::Lax;
    } else if (name == "partitioned") {
      partitioned = true;
    }
  }
  if (default_path)
    cookie.path = normalize_path(url.path);
  if (partitioned) cookie.partition = top_level_site.empty() ? cookie_site_of(host) : top_level_site;
  if (!has_max_age && has_expires) {
    cookie.expires = expires_date;
    if (expires_date <= now)
      expired = true;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  auto key = key_for(cookie);
  if (expired) {
    // An expiring Set-Cookie deletes, but only a cookie the same origin rules would have let it replace.
    auto old = jar_.find(key);
    if (old != jar_.end() && !(from_document && old->second.http_only) &&
        !(url.scheme != "https" && old->second.secure))
      jar_.erase(old);
    return false;
  }
  if (!accept_locked(url, cookie, from_document, now)) return false;
  auto existing = jar_.find(key);
  cookie.created = existing != jar_.end() ? existing->second.created : now;
  jar_[key] = cookie;
  evict_locked(lower(cookie.domain));
  return true;
}

std::string CookieJar::header_for(const Url &url, double now, bool cross_site,
                                  bool block_third_party) const {
  if (cross_site && block_third_party)
    return {};
  // The older entry point does not know what kind of request this is, so it does not apply SameSite (a
  // cross-site top-level navigation would lose its Lax cookies). It keeps partitioned cookies on their own site.
  CookieContext context;
  context.same_site_request = true;
  context.top_level_site = cross_site ? std::string("\x01cross") : cookie_site_of(url.host);
  return header_for(url, now, context);
}

std::string CookieJar::header_for(const Url &url, double now, const CookieContext &context) const {
  std::vector<const StoredCookie *> chosen;
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto &entry : jar_) {
    const auto &cookie = entry.second;
    if (!fresh(cookie, now) || !domain_matches(cookie, url.host) ||
        !path_matches(cookie, url.path.empty() ? "/" : url.path))
      continue;
    if (cookie.secure && url.scheme != "https")
      continue;
    if (!cookie.partition.empty() && cookie.partition != context.top_level_site)
      continue;
    if (!context.same_site_request) {
      if (cookie.same_site == SameSite::Strict) continue;
      if (cookie.same_site == SameSite::Lax && !(context.top_level_navigation && context.safe_method)) continue;
    }
    chosen.push_back(&cookie);
  }
  // RFC 6265 section 5.4: longer paths first, then the earlier-created.
  std::stable_sort(chosen.begin(), chosen.end(), [](const StoredCookie *a, const StoredCookie *b) {
    if (a->path.size() != b->path.size()) return a->path.size() > b->path.size();
    return a->created < b->created;
  });
  std::string header;
  for (const StoredCookie *cookie : chosen) {
    if (!header.empty()) header += "; ";
    header += cookie->name + "=" + cookie->value;
  }
  return header;
}

std::string CookieJar::document_string(const Url &url, double now) const {
  std::string header;
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto &entry : jar_) {
    const auto &cookie = entry.second;
    if (cookie.http_only || !fresh(cookie, now) || !domain_matches(cookie, url.host) ||
        !path_matches(cookie, url.path.empty() ? "/" : url.path))
      continue;
    if (cookie.secure && url.scheme != "https")
      continue;
    if (!header.empty())
      header += "; ";
    header += cookie.name + "=" + cookie.value;
  }
  return header;
}

void CookieJar::clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  jar_.clear();
}

size_t CookieJar::size() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return jar_.size();
}

std::vector<StoredCookie> CookieJar::cookies() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<StoredCookie> out;
  for (const auto &entry : jar_)
    out.push_back(entry.second);
  return out;
}

Json CookieJar::to_json() const {
  Json list = Json::make_array();
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto &entry : jar_) {
    const auto &cookie = entry.second;
    Json item = Json::make_object();
    item.set("name", cookie.name);
    item.set("value", cookie.value);
    item.set("domain", cookie.domain);
    item.set("path", cookie.path);
    item.set("expires", cookie.expires);
    item.set("secure", cookie.secure);
    item.set("httpOnly", cookie.http_only);
    item.set("hostOnly", cookie.host_only);
    item.set("created", cookie.created);
    item.set("sameSite", cookie.same_site == SameSite::Strict ? "strict" : cookie.same_site == SameSite::None ? "none" : "lax");
    item.set("partition", cookie.partition);
    list.array.push_back(std::move(item));
  }
  return list;
}

void CookieJar::from_json(const Json &json) {
  if (json.type != Json::Type::Array)
    return;
  std::lock_guard<std::mutex> lock(mutex_);
  jar_.clear();
  for (const auto &item : json.array) {
    StoredCookie cookie;
    cookie.name = item.str("name");
    cookie.value = item.str("value");
    cookie.domain = item.str("domain");
    cookie.path = item.str("path", "/");
    cookie.expires = item.num("expires", -1);
    cookie.secure = item.flag("secure");
    cookie.http_only = item.flag("httpOnly");
    cookie.host_only = item.flag("hostOnly", true);
    cookie.created = item.num("created", 0);
    const std::string mode = item.str("sameSite", "lax");
    cookie.same_site = mode == "strict" ? SameSite::Strict : mode == "none" ? SameSite::None : SameSite::Lax;
    cookie.partition = item.str("partition");
    if (cookie.name.empty() || cookie.domain.empty())
      continue;
    jar_[key_for(cookie)] = cookie;
  }
}

Json CookieJar::renderer_state_for(const Url &url, double now) const {
  Json list = Json::make_array();
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto &entry : jar_) {
    const StoredCookie &cookie = entry.second;
    if (cookie.http_only || !fresh(cookie, now) ||
        !domain_matches(cookie, url.host) || !path_matches(cookie, url.path) ||
        (cookie.secure && url.scheme != "https"))
      continue;
    Json item = Json::make_object();
    item.set("name", cookie.name);
    item.set("value", cookie.value);
    item.set("domain", cookie.domain);
    item.set("path", cookie.path);
    item.set("expires", cookie.expires);
    item.set("secure", cookie.secure);
    item.set("httpOnly", false);
    item.set("hostOnly", cookie.host_only);
    list.array.push_back(std::move(item));
  }
  return list;
}

void CookieJar::merge_renderer_state(const Url &url, const Json &json, double now) {
  if (json.type != Json::Type::Array) return;
  std::lock_guard<std::mutex> lock(mutex_);
  // What was stored keeps its server-set attributes: the renderer is not trusted to say what SameSite or
  // partition a cookie has, only which script-visible cookies still exist.
  std::map<std::string, StoredCookie> before;
  for (auto it = jar_.begin(); it != jar_.end();) {
    const StoredCookie &cookie = it->second;
    if (!cookie.http_only && domain_matches(cookie, url.host) &&
        path_matches(cookie, url.path) &&
        (!cookie.secure || url.scheme == "https")) {
      before[it->first] = cookie;
      it = jar_.erase(it);
    } else
      ++it;
  }
  for (const Json &item : json.array) {
    if (item.type != Json::Type::Object || item.flag("httpOnly")) continue;
    StoredCookie cookie;
    cookie.name = item.str("name");
    cookie.value = item.str("value");
    cookie.domain = item.str("domain");
    cookie.path = normalize_path(item.str("path", "/"));
    cookie.expires = item.num("expires", -1);
    cookie.secure = item.flag("secure");
    cookie.http_only = false;
    cookie.host_only = item.flag("hostOnly", true);
    if (cookie.name.empty() || cookie.domain.empty() ||
        !domain_matches(cookie, url.host) ||
        (cookie.secure && url.scheme != "https") ||
        (cookie.expires >= 0 && cookie.expires <= now))
      continue;
    const std::string key = key_for(cookie);
    const auto known = before.find(key);
    if (known != before.end()) {
      cookie.created = known->second.created;
      cookie.same_site = known->second.same_site;
      cookie.partition = known->second.partition;
    } else {
      cookie.created = now;
    }
    if (!accept_locked(url, cookie, true, now)) continue;
    const std::string domain = lower(cookie.domain);
    jar_[key] = std::move(cookie);
    evict_locked(domain);
  }
}
} // namespace pv
