// PsychoVault original source. See Psycho_cache.hpp.
#include "Psycho_cache.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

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

std::string header_of(const HeaderList &headers, const char *name) {
  const std::string wanted = lowered(name);
  std::string joined;
  for (const auto &entry : headers)
    if (lowered(entry.first) == wanted) joined += (joined.empty() ? "" : ", ") + trimmed(entry.second);
  return joined;
}
bool has_header(const HeaderList &headers, const char *name) {
  const std::string wanted = lowered(name);
  for (const auto &entry : headers) if (lowered(entry.first) == wanted) return true;
  return false;
}

struct Directives {
  bool no_store = false, no_cache = false, must_revalidate = false, is_public = false, is_private = false, immutable = false;
  bool has_max_age = false, has_max_stale = false, has_min_fresh = false, max_stale_any = false;
  double max_age = 0, max_stale = 0, min_fresh = 0, stale_while_revalidate = 0;
};

Directives parse_cc(const std::string &value) {
  Directives d;
  size_t start = 0;
  while (start <= value.size()) {
    size_t comma = value.find(',', start);
    if (comma == std::string::npos) comma = value.size();
    std::string part = lowered(trimmed(value.substr(start, comma - start)));
    start = comma + 1;
    if (part.empty()) continue;
    std::string name = part, arg;
    const size_t eq = part.find('=');
    if (eq != std::string::npos) { name = trimmed(part.substr(0, eq)); arg = trimmed(part.substr(eq + 1)); }
    if (!arg.empty() && arg.front() == '"' && arg.back() == '"' && arg.size() >= 2) arg = arg.substr(1, arg.size() - 2);
    auto number = [&](double &out) {
      if (arg.empty() || arg.find_first_not_of("0123456789") != std::string::npos) return false;
      out = std::strtod(arg.c_str(), nullptr);
      if (out > 2147483648.0) out = 2147483648.0;  // a huge delta-seconds is capped, as RFC 9111 says
      return true;
    };
    if (name == "no-store") d.no_store = true;
    else if (name == "no-cache") d.no_cache = true;
    else if (name == "must-revalidate" || name == "proxy-revalidate") d.must_revalidate = true;
    else if (name == "public") d.is_public = true;
    else if (name == "private") d.is_private = true;
    else if (name == "immutable") d.immutable = true;
    else if (name == "max-age") d.has_max_age = number(d.max_age);
    else if (name == "stale-while-revalidate") number(d.stale_while_revalidate);
    else if (name == "min-fresh") d.has_min_fresh = number(d.min_fresh);
    else if (name == "max-stale") { if (arg.empty()) d.max_stale_any = true; else d.has_max_stale = number(d.max_stale); }
  }
  return d;
}

int64_t days_from_civil_local(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = unsigned(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + int64_t(doe) - 719468;
}

bool cacheable_by_default(int status) {
  switch (status) {
    case 200: case 203: case 204: case 300: case 301: case 308: case 404: case 405: case 410: case 414: case 501: return true;
    default: return false;
  }
}

// The response headers that must not be taken from a 304 or kept as validators of the body.
bool hop_by_hop(const std::string &name) {
  static const char *const names[] = {"connection", "keep-alive", "proxy-authenticate", "proxy-authorization", "te", "trailer", "transfer-encoding", "upgrade", "content-length", "content-encoding"};
  for (const char *n : names) if (name == n) return true;
  return false;
}

// Seconds the response stays fresh, or -1 when it carries no freshness information at all.
double freshness_lifetime(const CacheEntry &entry, const Directives &cc, bool &explicit_freshness) {
  explicit_freshness = true;
  if (cc.has_max_age) return cc.max_age;
  const double date = parse_http_date(header_of(entry.headers, "Date"));
  const std::string expires_text = header_of(entry.headers, "Expires");
  if (!expires_text.empty()) {
    const double expires = parse_http_date(expires_text);
    const double base = date >= 0 ? date : entry.response_time;
    return expires < 0 ? 0 : std::max(0.0, expires - base);  // an invalid Expires means already expired
  }
  explicit_freshness = false;
  const double modified = parse_http_date(header_of(entry.headers, "Last-Modified"));
  if (modified >= 0 && cacheable_by_default(entry.status)) {
    const double base = date >= 0 ? date : entry.response_time;
    if (base > modified) return std::min((base - modified) * 0.1, 86400.0);
  }
  return -1;
}

double current_age(const CacheEntry &entry, double now) {
  const double date = parse_http_date(header_of(entry.headers, "Date"));
  const double apparent = date >= 0 ? std::max(0.0, entry.response_time - date) : 0.0;
  double age_value = 0;
  const std::string age_text = header_of(entry.headers, "Age");
  if (!age_text.empty() && age_text.find_first_not_of("0123456789") == std::string::npos) age_value = std::strtod(age_text.c_str(), nullptr);
  const double corrected = age_value + std::max(0.0, entry.response_time - entry.request_time);
  const double initial = std::max(apparent, corrected);
  return initial + std::max(0.0, now - entry.response_time);
}

HeaderList vary_snapshot(const HeaderList &request_headers, const std::string &vary) {
  HeaderList snapshot;
  size_t start = 0;
  while (start <= vary.size()) {
    size_t comma = vary.find(',', start);
    if (comma == std::string::npos) comma = vary.size();
    const std::string name = lowered(trimmed(vary.substr(start, comma - start)));
    start = comma + 1;
    if (name.empty()) continue;
    std::string value = header_of(request_headers, name.c_str());
    snapshot.emplace_back(name, value);
  }
  return snapshot;
}

} // namespace

double parse_http_date(const std::string &text_in) {
  static const char *const months[] = {"jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec"};
  std::string text = lowered(trimmed(text_in));
  if (text.empty()) return -1;
  // Pull out the numbers and the month name wherever the three formats put them.
  int day = -1, month = -1, year = -1, hour = -1, minute = -1, second = -1;
  std::vector<std::string> tokens;
  std::string current;
  for (char c : text) {
    if (std::isalnum((unsigned char)c) || c == ':') current.push_back(c);
    else if (!current.empty()) { tokens.push_back(current); current.clear(); }
  }
  if (!current.empty()) tokens.push_back(current);
  for (const std::string &token : tokens) {
    if (token.find(':') != std::string::npos) {
      if (std::sscanf(token.c_str(), "%d:%d:%d", &hour, &minute, &second) != 3) return -1;
      continue;
    }
    bool numeric = std::all_of(token.begin(), token.end(), [](unsigned char c) { return std::isdigit(c); });
    if (numeric) {
      const int value = std::atoi(token.c_str());
      if (token.size() <= 2 && day < 0) day = value;
      else if (token.size() == 4 || (token.size() == 2 && day >= 0)) year = token.size() == 2 ? (value < 70 ? 2000 + value : 1900 + value) : value;
      continue;
    }
    for (int i = 0; i < 12; ++i) if (token.compare(0, 3, months[i]) == 0 && token.size() >= 3 && month < 0) { month = i; }
  }
  if (day < 1 || day > 31 || month < 0 || year < 1970 || hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 60) return -1;
  return double(days_from_civil_local(year, unsigned(month + 1), unsigned(day))) * 86400.0 + hour * 3600 + minute * 60 + second;
}

std::string HttpCache::key_of(const std::string &partition, const Url &url) {
  return partition + "|" + url.href(false);
}

size_t HttpCache::entries() const {
  size_t n = 0;
  for (const auto &e : store_) n += e.second.size();
  return n;
}

void HttpCache::clear() {
  store_.clear();
  bytes_ = 0;
}

void HttpCache::evict_to_fit(size_t incoming) {
  auto size_of = [](const CacheEntry &e) {
    size_t n = e.body.size() + e.key.size() + 64;
    for (const auto &h : e.headers) n += h.first.size() + h.second.size();
    return n;
  };
  auto total = [&] {
    size_t n = 0;
    for (const auto &bucket : store_) for (const auto &e : bucket.second) n += size_of(e);
    return n;
  };
  bytes_ = total();
  while (bytes_ + incoming > limits_.memory_bytes && !store_.empty()) {
    auto victim_bucket = store_.end();
    size_t victim_index = 0;
    for (auto it = store_.begin(); it != store_.end(); ++it)
      for (size_t i = 0; i < it->second.size(); ++i)
        if (victim_bucket == store_.end() || it->second[i].last_used < victim_bucket->second[victim_index].last_used) { victim_bucket = it; victim_index = i; }
    if (victim_bucket == store_.end()) break;
    victim_bucket->second.erase(victim_bucket->second.begin() + long(victim_index));
    if (victim_bucket->second.empty()) store_.erase(victim_bucket);
    bytes_ = total();
  }
}

bool HttpCache::store(const CacheRequest &request, const HttpResponse &response, double request_time, double response_time) {
  if (request.method != "GET" || !request.url.network()) return false;
  const Directives response_cc = parse_cc(header_of(response.headers, "Cache-Control"));
  const Directives request_cc = parse_cc(header_of(request.headers, "Cache-Control"));
  if (response_cc.no_store || request_cc.no_store) return false;
  const std::string vary = header_of(response.headers, "Vary");
  if (vary.find('*') != std::string::npos) return false;
  CacheEntry entry;
  entry.key = key_of(request.partition, request.url);
  entry.partition = request.partition;
  entry.status = response.status;
  entry.reason = response.reason;
  for (const auto &h : response.headers) if (!hop_by_hop(lowered(h.first))) entry.headers.push_back(h);
  entry.body = response.body;
  entry.vary_request = vary_snapshot(request.headers, vary);
  entry.request_time = request_time;
  entry.response_time = response_time;
  bool explicit_freshness = false;
  const double lifetime = freshness_lifetime(entry, response_cc, explicit_freshness);
  const bool has_validator = has_header(entry.headers, "ETag") || has_header(entry.headers, "Last-Modified");
  // Statuses that are cacheable only when the server says how long (302, 307) and the default-cacheable ones.
  const bool by_default = cacheable_by_default(response.status);
  const bool only_if_explicit = response.status == 302 || response.status == 307 || response.status == 303;
  if (!by_default && !(only_if_explicit && (explicit_freshness || response_cc.is_public))) return false;
  if (by_default && lifetime < 0 && !has_validator && !response_cc.is_public && !response_cc.no_cache) return false;  // nothing to reuse it by
  if (response.status == 206) return false;
  const size_t approx = entry.body.size() + 256;
  if (double(approx) > double(limits_.memory_bytes) * limits_.max_entry_fraction) return false;
  clock_ = std::max(clock_, response_time);
  entry.last_used = clock_;
  // One bucket per URL; within it, one entry per distinct Vary snapshot (a new answer replaces the matching one).
  auto &bucket = store_[entry.key];
  bucket.erase(std::remove_if(bucket.begin(), bucket.end(), [&](const CacheEntry &old) { return old.vary_request == entry.vary_request; }), bucket.end());
  evict_to_fit(approx);
  store_[entry.key].push_back(std::move(entry));
  evict_to_fit(0);  // also recomputes the byte count the same way it measures for eviction
  return true;
}

CacheLookup HttpCache::lookup(const CacheRequest &request, double now) {
  CacheLookup result;
  if (request.method != "GET" && request.method != "HEAD") return result;
  const Directives request_cc = parse_cc(header_of(request.headers, "Cache-Control"));
  if (request_cc.no_store) return result;
  const auto bucket = store_.find(key_of(request.partition, request.url));
  if (bucket == store_.end()) return result;
  CacheEntry *chosen = nullptr;
  for (auto &entry : bucket->second) {
    bool matches = true;
    for (const auto &var : entry.vary_request)
      if (header_of(request.headers, var.first.c_str()) != var.second) { matches = false; break; }
    if (matches) { chosen = &entry; break; }
  }
  if (!chosen) return result;
  clock_ = std::max(clock_, now);
  chosen->last_used = clock_;
  const Directives cc = parse_cc(header_of(chosen->headers, "Cache-Control"));
  bool explicit_freshness = false;
  const double lifetime = freshness_lifetime(*chosen, cc, explicit_freshness);
  const double age = current_age(*chosen, now);
  result.entry = *chosen;
  result.age_seconds = age;
  result.lifetime_seconds = std::max(0.0, lifetime);
  const bool has_etag = has_header(chosen->headers, "ETag"), has_modified = has_header(chosen->headers, "Last-Modified");
  if (has_etag) result.conditional.emplace_back("If-None-Match", header_of(chosen->headers, "ETag"));
  if (has_modified) result.conditional.emplace_back("If-Modified-Since", header_of(chosen->headers, "Last-Modified"));
  const bool can_revalidate = has_etag || has_modified;
  const bool pragma_no_cache = !has_header(request.headers, "Cache-Control") && lowered(header_of(request.headers, "Pragma")).find("no-cache") != std::string::npos;
  auto stale_answer = [&]() {
    result.decision = can_revalidate ? CacheDecision::Revalidate : CacheDecision::Miss;
    if (!can_revalidate) result.conditional.clear();
    return result;
  };
  if (cc.no_cache || request_cc.no_cache || pragma_no_cache) return stale_answer();
  if (lifetime < 0) return stale_answer();
  double freshness_needed = age;
  if (request_cc.has_max_age && age > request_cc.max_age) return stale_answer();
  if (request_cc.has_min_fresh) freshness_needed += request_cc.min_fresh;
  if (freshness_needed < lifetime) { result.decision = CacheDecision::Fresh; return result; }
  const double staleness = age - lifetime;
  if (cc.stale_while_revalidate > 0 && staleness <= cc.stale_while_revalidate && can_revalidate) { result.decision = CacheDecision::ServeStaleRevalidate; return result; }
  if (!cc.must_revalidate && !cc.immutable && (request_cc.max_stale_any || (request_cc.has_max_stale && staleness <= request_cc.max_stale))) {
    result.decision = CacheDecision::Fresh;
    return result;
  }
  return stale_answer();
}

bool HttpCache::refresh(const CacheRequest &request, const HttpResponse &not_modified, double request_time, double response_time, HttpResponse &merged) {
  if (not_modified.status != 304) return false;
  auto bucket = store_.find(key_of(request.partition, request.url));
  if (bucket == store_.end()) return false;
  CacheEntry *chosen = nullptr;
  for (auto &entry : bucket->second) {
    bool matches = true;
    for (const auto &var : entry.vary_request)
      if (header_of(request.headers, var.first.c_str()) != var.second) { matches = false; break; }
    if (matches) { chosen = &entry; break; }
  }
  if (!chosen) return false;
  const std::string stored_tag = header_of(chosen->headers, "ETag"), new_tag = header_of(not_modified.headers, "ETag");
  // Two different strong validators mean the 304 is about another representation: it does not refresh this one.
  if (!stored_tag.empty() && !new_tag.empty() && stored_tag != new_tag && stored_tag.rfind("W/", 0) != 0 && new_tag.rfind("W/", 0) != 0) return false;
  for (const auto &h : not_modified.headers) {
    const std::string name = lowered(h.first);
    if (hop_by_hop(name)) continue;
    chosen->headers.erase(std::remove_if(chosen->headers.begin(), chosen->headers.end(), [&](const auto &old) { return lowered(old.first) == name; }), chosen->headers.end());
    chosen->headers.push_back(h);
  }
  chosen->request_time = request_time;
  chosen->response_time = response_time;
  clock_ = std::max(clock_, response_time);
  chosen->last_used = clock_;
  merged = HttpResponse{};
  merged.status = chosen->status;
  merged.reason = chosen->reason;
  merged.headers = chosen->headers;
  merged.body = chosen->body;
  merged.bytes.assign(merged.body.begin(), merged.body.end());
  return true;
}

void HttpCache::remove(const CacheRequest &request) {
  store_.erase(key_of(request.partition, request.url));
}

void HttpCache::invalidate_after(const CacheRequest &request, const HttpResponse &response) {
  if (request.method == "GET" || request.method == "HEAD" || request.method == "OPTIONS" || request.method == "TRACE") return;
  if (response.status < 200 || response.status >= 400) return;
  remove(request);
  for (const char *name : {"Location", "Content-Location"}) {
    const std::string target = header_of(response.headers, name);
    if (target.empty()) continue;
    const auto resolved = resolve_url(request.url, target);
    if (!resolved || !resolved->network()) continue;
    // Only the same origin: a server must not be able to flush another site's entries.
    if (resolved->origin() != request.url.origin()) continue;
    CacheRequest other = request;
    other.url = *resolved;
    remove(other);
  }
}

Json HttpCache::to_json(size_t max_bytes, double now, double max_age_seconds) const {
  std::vector<const CacheEntry *> all;
  for (const auto &bucket : store_)
    for (const auto &e : bucket.second) {
      if (max_age_seconds > 0 && now - e.response_time > max_age_seconds) continue;
      all.push_back(&e);
    }
  // The most recently used entries first, so a size bound drops the coldest.
  std::stable_sort(all.begin(), all.end(), [](const CacheEntry *a, const CacheEntry *b) { return a->last_used > b->last_used; });
  Json list = Json::make_array();
  size_t used = 0;
  for (const CacheEntry *entry : all) {
    const CacheEntry &e = *entry;
    size_t cost = e.body.size() * 4 / 3 + e.key.size() + 128;
    for (const auto &h : e.headers) cost += h.first.size() + h.second.size() + 8;
    if (used + cost > max_bytes) continue;
    used += cost;
    Json item = Json::make_object();
    item.set("key", e.key); item.set("partition", e.partition); item.set("status", e.status); item.set("reason", e.reason);
    item.set("bodyB64", base64_encode(Bytes(e.body.begin(), e.body.end())));
    item.set("requestTime", e.request_time); item.set("responseTime", e.response_time); item.set("lastUsed", e.last_used);
    auto pairs = [](const HeaderList &headers) {
      Json out = Json::make_array();
      for (const auto &h : headers) { Json p = Json::make_array(); p.array.push_back(Json(h.first)); p.array.push_back(Json(h.second)); out.array.push_back(std::move(p)); }
      return out;
    };
    item.set("headers", pairs(e.headers)); item.set("vary", pairs(e.vary_request));
    list.array.push_back(std::move(item));
  }
  return list;
}

void HttpCache::from_json(const Json &json) {
  clear();
  if (json.type != Json::Type::Array) return;
  auto pairs = [](const Json *node) {
    HeaderList out;
    if (node && node->type == Json::Type::Array)
      for (const auto &p : node->array)
        if (p.type == Json::Type::Array && p.array.size() == 2 && p.array[0].type == Json::Type::String && p.array[1].type == Json::Type::String)
          out.emplace_back(p.array[0].string, p.array[1].string);
    return out;
  };
  for (const auto &item : json.array) {
    if (item.type != Json::Type::Object) continue;
    CacheEntry e;
    e.key = item.str("key"); e.partition = item.str("partition"); e.status = int(item.num("status", 0)); e.reason = item.str("reason");
    if (const Json *encoded = item.find("bodyB64")) {
      if (encoded->type == Json::Type::String) { const Bytes raw = base64_decode(encoded->string); e.body.assign(raw.begin(), raw.end()); }
    } else {
      e.body = item.str("body");
    }
    e.request_time = item.num("requestTime", 0); e.response_time = item.num("responseTime", 0); e.last_used = item.num("lastUsed", 0);
    e.headers = pairs(item.find("headers")); e.vary_request = pairs(item.find("vary"));
    if (e.key.empty() || e.status == 0) continue;
    clock_ = std::max(clock_, e.last_used);
    store_[e.key].push_back(std::move(e));
  }
  evict_to_fit(0);
}

} // namespace pv
