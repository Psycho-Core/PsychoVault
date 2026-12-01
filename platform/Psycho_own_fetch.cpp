// PsychoVault original source. See Psycho_own_fetch.hpp.
#include "Psycho_own_fetch.hpp"
#include "../engine/Psycho_encoding.hpp"
#include "Psycho_net_errors.hpp"
#include "Psycho_redirect.hpp"
#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>

namespace pv {
namespace {

std::atomic<bool> g_enabled{false};
std::atomic<uint64_t> g_requests{0};

// One resolver, pool and client for the process, made on first use. They are safe to share between threads.
struct Stack {
  DnsResolver resolver{system_dns_seams()};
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

void set_own_stack_enabled(bool enabled) { g_enabled = enabled; }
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
  if (response.status >= 400) {
    out.ok = false;
    out.error = "HTTP " + std::to_string(response.status);
  } else {
    out.ok = true;
  }
  return out;
}

} // namespace pv
