// PsychoVault original source. See Psycho_own_fetch.hpp.
#include "Psycho_own_fetch.hpp"
#include "../engine/Psycho_encoding.hpp"
#include "Psycho_doh.hpp"
#include "Psycho_net_errors.hpp"
#include "Psycho_redirect.hpp"
#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>

namespace pv {
namespace {

std::atomic<bool> g_enabled{false};
std::mutex g_dns_mutex;
DohConfig g_doh;
std::atomic<uint64_t> g_requests{0};

// One resolver, pool and client for the process, made on first use. They are safe to share between threads.
// How the name lookups of this stack are made: the DoH server's own name is found with plain system DNS (there is
// nothing else to ask), and every other name goes through DoH when it is on.
DohConfig doh_config() {
  std::lock_guard<std::mutex> lock(g_dns_mutex);
  return g_doh;
}

struct Stack {
  DnsResolver bootstrap{system_dns_seams()};
  ConnectionPool doh_pool{make_connector(bootstrap, false), [] { return uint64_t(now_ms()); }};
  HttpClient doh_client{doh_pool, [] { return uint64_t(now_ms()); }};
  static DnsResolver::Seams dns_seams(Stack &self) {
    DnsResolver::Seams seams = system_dns_seams();
    const DohConfig config = doh_config();
    if (config.mode == DohMode::Off) return seams;
    DohHttpGet get = [&self](const std::string &url, std::string &body, std::string &error) {
      const auto parsed = parse_url(url);
      if (!parsed || !parsed->network()) { error = "the DoH address is not a web address"; return false; }
      FetchRequest request;
      request.scheme = parsed->scheme;
      request.host = parsed->host;
      request.port = int(parsed->effective_port());
      request.path = (parsed->path.empty() ? "/" : parsed->path) + (parsed->query.empty() ? "" : "?" + parsed->query);
      request.headers = {{"Accept", "application/dns-message"}};
      request.timeout_ms = 3000;
      request.max_bytes = 65535;
      const FetchResult result = self.doh_client.fetch(request);
      if (!result.ok) { error = result.error; return false; }
      if (result.response.status != 200) { error = "the DoH server answered " + std::to_string(result.response.status); return false; }
      body = result.response.body;
      return true;
    };
    seams.system = make_doh_lookup(config, get, seams.system);
    return seams;
  }
  HttpCache cache;
  std::mutex cache_mutex;
  std::atomic<bool> cache_on{true};
  std::atomic<uint64_t> hits{0}, revalidated{0}, stored{0};
  DnsResolver resolver{dns_seams(*this)};
  ConnectionPool pool{make_connector(resolver), [] { return uint64_t(now_ms()); }};
  HttpClient client{pool, [] { return uint64_t(now_ms()); }};
};
Stack &stack() {
  static std::once_flag once;
  static std::unique_ptr<Stack> instance;
  std::call_once(once, [] { instance = std::make_unique<Stack>(); });
  return *instance;
}

double seconds_now() { return double(now_ms()) / 1000.0; }

Url url_of(const FetchRequest &r) {
  Url u;
  u.scheme = r.scheme;
  u.host = r.host;
  const int default_port = r.scheme == "https" ? 443 : 80;
  u.port = r.port == default_port ? std::string() : std::to_string(r.port);
  const size_t q = r.path.find('?');
  u.path = r.path.substr(0, q);
  if (q != std::string::npos) u.query = r.path.substr(q + 1);
  u.valid = true;
  return u;
}

void drop(FetchRequest &r, const char *name) {
  const std::string wanted = lower(name);
  r.headers.erase(std::remove_if(r.headers.begin(), r.headers.end(), [&](const auto &h) { return lower(h.first) == wanted; }), r.headers.end());
}

std::string header_value(const HttpResponse &response, const char *name) {
  const std::string wanted = lower(name);
  for (const auto &h : response.headers) if (lower(h.first) == wanted) return h.second;
  return {};
}

} // namespace

thread_local bool t_bypass = false;
bool own_stack_may_carry(const ProxyConfig &proxy, const Url &url) {
  if (proxy.mode == ProxyConfig::Mode::Direct) return true;
  if (proxy.mode == ProxyConfig::Mode::System) return false;
  ProxyServer chosen;
  std::string reason;
  return proxy.route(url, chosen, reason) && chosen.empty() && reason.empty();
}
void set_own_stack_dns(const std::string &mode, const std::string &template_url, bool allow_insecure_loopback) {
  std::lock_guard<std::mutex> lock(g_dns_mutex);
  g_doh.mode = parse_doh_mode(mode);
  g_doh.template_url = template_url;
  g_doh.allow_insecure_loopback = allow_insecure_loopback;
}
void set_own_stack_enabled(bool enabled) { g_enabled = enabled; }
void own_fetch_bypass_cache(bool bypass) { t_bypass = bypass; }
void own_cache_enable(bool enabled) { stack().cache_on = enabled; }
void own_cache_clear() {
  std::lock_guard<std::mutex> lock(stack().cache_mutex);
  stack().cache.clear();
}
bool own_stack_resolve(const std::string &name, std::vector<IpAddress> &out, DnsFailure &failure) {
  Stack &s = stack();
  s.resolver.flush();
  return s.resolver.resolve(name, out, failure);
}
std::string own_stack_dns_description() {
  const DohConfig config = doh_config();
  if (config.mode == DohMode::Secure) return "DNS over HTTPS (secure)";
  if (config.mode == DohMode::Automatic && !config.template_url.empty()) return "DNS over HTTPS (automatic, falls back to system DNS)";
  return "system DNS";
}
size_t own_cache_load(const std::string &path) {
  std::string text;
  try { text = read_text_file(path); } catch (const std::exception &) { return 0; }
  if (text.empty() || text.size() > 96u * 1024 * 1024) return 0;
  const auto parsed = Json::parse(text, 96u * 1024 * 1024);
  if (!parsed) return 0;
  Stack &s = stack();
  std::lock_guard<std::mutex> lock(s.cache_mutex);
  s.cache.from_json(*parsed);
  return s.cache.entries();
}
size_t own_cache_save(const std::string &path, size_t max_bytes, double max_age_days) {
  Stack &s = stack();
  Json snapshot;
  {
    std::lock_guard<std::mutex> lock(s.cache_mutex);
    snapshot = s.cache.to_json(max_bytes, seconds_now(), max_age_days * 86400.0);
  }
  std::string error;
  if (!write_file_atomic(path, snapshot.dump(), error)) return 0;
  return snapshot.array.size();
}
OwnCacheStats own_cache_stats() {
  Stack &s = stack();
  std::lock_guard<std::mutex> lock(s.cache_mutex);
  return {s.hits.load(), s.revalidated.load(), s.stored.load(), uint64_t(s.cache.entries()), uint64_t(s.cache.bytes())};
}
bool own_stack_enabled() { return g_enabled.load(); }
uint64_t own_stack_requests() { return g_requests.load(); }

Resource own_fetch(const Url &initial, const NetworkPolicy &policy, const RequestOptions &options, int timeout_ms,
                   size_t max_bytes) {
  ++g_requests;
  Resource out;
  out.url = initial.href();
  out.status = 0;  // zero until a response arrives, which is what a fetch() promise rejects on
  FetchRequest request;
  request.method = options.method;
  request.scheme = initial.scheme;
  request.host = initial.host;
  request.port = int(initial.effective_port());
  request.path = (initial.path.empty() ? "/" : initial.path) + (initial.query.empty() ? "" : "?" + initial.query);
  request.body = options.body;
  request.timeout_ms = timeout_ms;
  request.max_bytes = max_bytes;
  request.headers = {{"Accept", "*/*"}, {"Accept-Encoding", supported_encodings()}, {"User-Agent", policy.user_agent}};
  if (!policy.accept_language.empty()) request.headers.emplace_back("Accept-Language", policy.accept_language);
  if (policy.send_dnt) request.headers.emplace_back("DNT", "1");
  if (!options.body.empty())
    request.headers.emplace_back("Content-Type", options.content_type.empty() ? "application/x-www-form-urlencoded" : options.content_type);

  // The cache is consulted for a plain GET (the common case), keyed by the page on top so one site cannot learn what
  // another loaded. A fresh entry answers at once; a stale one with a validator is revalidated.
  Stack &shared = stack();
  const bool cacheable_request = shared.cache_on.load() && options.method == "GET" && options.body.empty();
  CacheRequest cache_request;
  CacheLookup cached;
  if (cacheable_request) {
    cache_request.method = "GET";
    cache_request.url = initial;
    cache_request.partition = policy.top_level_host.empty() ? cookie_site_of(initial.host) : cookie_site_of(policy.top_level_host);
    // Vary is judged against the headers this request will carry; the ones that can differ are the content
    // negotiation headers, which are fixed here, and the cookie header, which is added per hop below.
    cache_request.headers = request.headers;
    if (policy.cookies) {
      const bool cross_site = !policy.top_level_host.empty() && lower(policy.top_level_host) != lower(initial.host);
      const std::string jar = policy.cookies->header_for(initial, seconds_now(), cross_site, policy.block_third_party_cookies);
      if (!jar.empty()) cache_request.headers.emplace_back("Cookie", jar);
    }
    if (t_bypass) cache_request.headers.emplace_back("Cache-Control", "no-cache");
    {
      std::lock_guard<std::mutex> lock(shared.cache_mutex);
      cached = shared.cache.lookup(cache_request, seconds_now());
    }
    if (cached.decision == CacheDecision::Fresh || cached.decision == CacheDecision::ServeStaleRevalidate) {
      ++shared.hits;
      out.status = cached.entry.status;
      for (const auto &h : cached.entry.headers) if (lower(h.first) == "content-type") out.mime = h.second;
      out.bytes.assign(cached.entry.body.begin(), cached.entry.body.end());
      out.text = legacy_decode(out.bytes);
      out.ok = cached.entry.status < 400;
      if (!out.ok) out.error = "HTTP " + std::to_string(cached.entry.status);
      return out;
    }
    if (cached.decision == CacheDecision::Revalidate)
      for (const auto &h : cached.conditional) request.headers.emplace_back(h.first, h.second);
  }
  HeaderList sent_headers;  // what the last request carried, for Vary when the answer is stored

  FollowOptions follow_options;
  follow_options.max_redirects = 5;
  bool first_hop = true;
  follow_options.before_request = [&](FetchRequest &r, std::string &code, std::string &message) {
    Url hop = url_of(r);
    if (!first_hop) {
      // The first address was vetted by the caller; each redirect target is vetted here, and may be upgraded.
      if (policy.https && policy.https->should_upgrade(hop, policy.https_only)) {
        hop.scheme = "https";
        r.scheme = "https";
        r.port = int(hop.effective_port());
        ++policy.https->upgraded;
      }
      if (policy_blocks(policy, hop, message)) {
        code = "net.blocked";
        return false;
      }
    }
    first_hop = false;
    drop(r, "Referer");
    drop(r, "Cookie");
    if (!policy.strip_referrer && !hop.origin().empty()) r.headers.emplace_back("Referer", hop.origin() + "/");
    if (policy.cookies) {
      const bool cross_site = !policy.top_level_host.empty() && lower(policy.top_level_host) != lower(hop.host);
      const std::string jar = policy.cookies->header_for(hop, seconds_now(), cross_site, policy.block_third_party_cookies);
      if (!jar.empty()) r.headers.emplace_back("Cookie", jar);
    }
    return true;
  };
  follow_options.after_response = [&](const FetchRequest &r, const HttpResponse &response) {
    sent_headers = r.headers;
    const Url hop = url_of(r);
    if (policy.cookies)
      for (const auto &h : response.headers)
        if (lower(h.first) == "set-cookie") policy.cookies->set_from_header(hop, h.second, seconds_now());
    // Strict-Transport-Security counts only from an https answer.
    if (policy.https && hop.scheme == "https") {
      const std::string sts = header_value(response, "Strict-Transport-Security");
      if (!sts.empty()) policy.https->record_header(hop.host, true, sts, int64_t(std::time(nullptr)) * 1000);
    }
  };
  FollowResult followed = follow(stack().client, request, follow_options);
  if (!followed.final_url.empty()) out.url = followed.final_url;
  if (!followed.error_code.empty() || !followed.last.ok) {
    out.ok = false;
    out.error = followed.error.empty() ? followed.last.error : followed.error;
    out.refused = followed.error_code == "net.blocked";
    return out;
  }
  const HttpResponse &response = followed.last.response;
  // A 304 to my conditional request: the stored answer is still good, refreshed by this reply's headers.
  if (response.status == 304 && cacheable_request && cached.decision == CacheDecision::Revalidate) {
    HttpResponse merged;
    bool refreshed = false;
    {
      std::lock_guard<std::mutex> lock(shared.cache_mutex);
      refreshed = shared.cache.refresh(cache_request, response, seconds_now(), seconds_now(), merged);
    }
    if (refreshed) {
      ++shared.revalidated;
      out.status = merged.status;
      out.mime = header_value(merged, "Content-Type");
      out.bytes = merged.bytes;
      out.text = legacy_decode(out.bytes);
      out.ok = merged.status < 400;
      if (!out.ok) out.error = "HTTP " + std::to_string(merged.status);
      return out;
    }
  }
  out.status = response.status;
  out.mime = header_value(response, "Content-Type");
  if (response.status >= 300 && response.status < 400) {
    // A redirect the follower did not take: no Location, or one I cannot read.
    out.ok = false;
    out.error = "redirect without location";
    return out;
  }
  std::string body = response.body;
  const std::string encoding = header_value(response, "Content-Encoding");
  if (!encoding.empty()) {
    std::string plain, why;
    if (!decode_content_encoding(encoding, body, max_bytes, plain, why)) {
      out.ok = false;
      out.error = "I could not decode that response (" + encoding + "): " + why;
      return out;
    }
    body = std::move(plain);
  }
  out.bytes.assign(body.begin(), body.end());
  out.text = legacy_decode(out.bytes);
  // Keep a cacheable answer (the decoded body: the cache never holds an encoding I would have to undo later).
  if (cacheable_request) {
    CacheRequest store_request = cache_request;
    const auto final_url = followed.final_url.empty() ? std::optional<Url>() : parse_url(followed.final_url);
    store_request.url = final_url ? *final_url : initial;
    store_request.headers = sent_headers;
    HttpResponse to_store = response;
    to_store.body = body;
    bool kept = false;
    {
      std::lock_guard<std::mutex> lock(shared.cache_mutex);
      kept = shared.cache.store(store_request, to_store, seconds_now(), seconds_now());
    }
    if (kept) ++shared.stored;
  }
  if (response.status >= 400) {
    out.ok = false;
    out.error = "HTTP " + std::to_string(response.status);
  } else {
    out.ok = true;
  }
  return out;
}

} // namespace pv
