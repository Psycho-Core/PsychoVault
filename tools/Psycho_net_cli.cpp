// PsychoVault original source. P4/S112: a command-line way to run my own network stack against real servers:
// my DNS policy, my sockets and TLS, my HTTP client, redirects and content decoding. It prints one JSON object
// per URL, so a run can be recorded, compared and replayed. It never reads or writes a profile.
//   pv-net [--timeout-ms N] [--max-redirects N] [--twice] [--body-bytes N] URL...
#include "../engine/Psycho_encoding.hpp"
#include "../platform/Psycho_own_fetch.hpp"
#include "../platform/Psycho_nettest.hpp"
#include "../platform/Psycho_redirect.hpp"
#include "../platform/Psycho_tls_policy.hpp"
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <cstdlib>
#include <iostream>

using namespace pv;

namespace {
uint64_t tick_ms() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
std::string hex(const Bytes &bytes) {
  static const char digits[] = "0123456789abcdef";
  std::string out;
  for (uint8_t b : bytes) { out.push_back(digits[b >> 4]); out.push_back(digits[b & 15]); }
  return out;
}
std::string header(const HttpResponse &response, const char *name) {
  std::string wanted = name;
  for (char &c : wanted) c = char(std::tolower((unsigned char)c));
  for (const auto &h : response.headers) {
    std::string n = h.first;
    for (char &c : n) c = char(std::tolower((unsigned char)c));
    if (n == wanted) return h.second;
  }
  return {};
}
} // namespace

namespace {
// What the TLS layer recorded about a refused certificate, so a person (or a test) can see which one it was.
void add_tls_failure(Json &out, const std::string &host) {
  TlsFailure failure;
  if (!tls_last_failure(host, failure)) return;
  Json info = Json::make_object();
  info.set("verdict", failure.verdict);
  info.set("fingerprint", failure.fingerprint);
  info.set("subject", failure.subject);
  info.set("issuer", failure.issuer);
  info.set("notBefore", failure.not_before);
  info.set("notAfter", failure.not_after);
  out.set("tlsFailure", std::move(info));
}
// A watchdog: if one URL takes far longer than its own time limit, say which one and where it was, then stop.
// A fetch that cannot be bounded is a defect worth a line of output, not fifteen silent minutes.
std::atomic<uint64_t> g_started{0};
std::atomic<int> g_limit_ms{20000};
std::string g_current_url;
std::mutex g_url_mutex;
void watchdog() {
  for (;;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const uint64_t started = g_started.load();
    if (!started) continue;
    if (tick_ms() - started > uint64_t(g_limit_ms.load()) + 10000) {
      std::string url;
      { std::lock_guard<std::mutex> lock(g_url_mutex); url = g_current_url; }
      Json out = Json::make_object();
      out.set("url", url);
      out.set("ok", false);
      out.set("errorCode", "net.hang");
      out.set("stage", std::string(net_stage()));
      out.set("error", "no answer within the time limit plus ten seconds");
      std::cout << out.dump() << std::endl;
      std::_Exit(4);
    }
  }
}
} // namespace

int main(int argc, char **argv) {
  int timeout_ms = 20000, max_redirects = 10, body_bytes = 0;
  bool h2c = false;
  size_t post_bytes = 0;  // POST that many patterned bytes instead of a GET
  bool twice = false, reload = false, policy_mode = false, dnt = false, strip_referrer = false, cookies = false;
  bool nettest = false;
  std::string top_host, doh_mode = "off", doh_template, cache_file;
  std::vector<std::string> blocked;
  std::vector<std::string> urls;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--timeout-ms" && i + 1 < argc) timeout_ms = std::atoi(argv[++i]);
    else if (arg == "--max-redirects" && i + 1 < argc) max_redirects = std::atoi(argv[++i]);
    else if (arg == "--body-bytes" && i + 1 < argc) body_bytes = std::atoi(argv[++i]);
    else if (arg == "--twice") twice = true;
    // Policy mode: the browser's own fetch (browser rules, a cookie jar, referrer, DNT, blocking) on my stack.
    else if (arg == "--policy") policy_mode = true;
    else if (arg == "--dnt") dnt = true;
    else if (arg == "--strip-referrer") strip_referrer = true;
    else if (arg == "--cookies") cookies = true;
    else if (arg == "--reload") reload = true;
    // --nettest [URL]: the six stages behind psychovault://nettest, against URL (default https://example.com/).
    else if (arg == "--nettest") nettest = true;
    else if (arg == "--cache-file" && i + 1 < argc) cache_file = argv[++i];
    // --allow-cert HOST:FINGERPRINT:VERDICT (verdict: untrusted, expired or wrong-name) is what a person's "proceed anyway" does.
    else if (arg == "--allow-cert" && i + 1 < argc) {
      const std::string spec = argv[++i];
      const size_t a = spec.find(':'), b = spec.rfind(':');
      if (a == std::string::npos || b == a) { std::cerr << "--allow-cert wants HOST:FINGERPRINT:VERDICT\n"; return 2; }
      const std::string verdict = spec.substr(b + 1);
      cert_exceptions().allow(spec.substr(0, a), spec.substr(a + 1, b - a - 1),
                              verdict == "expired" ? CertVerdict::Expired : verdict == "wrong-name" ? CertVerdict::WrongName : CertVerdict::Untrusted);
    }
    else if (arg == "--doh-mode" && i + 1 < argc) doh_mode = argv[++i];
    else if (arg == "--no-h2") set_http2_enabled(false);
    else if (arg == "--post-bytes" && i + 1 < argc) post_bytes = size_t(std::atoll(argv[++i]));
    else if (arg == "--h2c") h2c = true;
    else if (arg == "--doh-template" && i + 1 < argc) doh_template = argv[++i];
    else if (arg == "--no-cache") own_cache_enable(false);
    else if (arg == "--top-host" && i + 1 < argc) top_host = argv[++i];
    else if (arg == "--block-host" && i + 1 < argc) blocked.push_back(argv[++i]);
    else urls.push_back(arg);
  }
  if (nettest) {
    // The stages measure the browser's own stack, so it is switched on for this run.
    set_own_stack_enabled(true);
    NettestTarget target;
    if (!urls.empty()) {
      const auto parsed = parse_url(urls[0]);
      if (!parsed || !parsed->network()) { std::cerr << "--nettest wants an http or https address\n"; return 2; }
      target.scheme = parsed->scheme;
      target.host = parsed->host;
      target.port = int(parsed->effective_port());
      target.path = parsed->path.empty() ? "/" : parsed->path;
    }
    target.timeout_ms = timeout_ms;
    set_own_stack_dns(doh_mode, doh_template, true);
    NetworkPolicy np;
    np.user_agent = "PsychoVault-net/0.1";
    struct Stage { const char *name; ProbeOutcome (*run)(const NetworkPolicy &, const NettestTarget &); };
    const Stage stages[] = {{"dns", nettest_dns}, {"tcp", nettest_tcp}, {"tls", nettest_tls}, {"http", nettest_http}, {"proxy", nettest_proxy}, {"dns-leak", nettest_dns_leak}};
    Json all = Json::make_array();
    int failed = 0;
    for (const Stage &stage : stages) {
      const ProbeOutcome outcome = stage.run(np, target);
      Json item = Json::make_object();
      item.set("stage", std::string(stage.name));
      item.set("ok", outcome.ok && outcome.unavailable.empty());
      item.set("detail", outcome.detail);
      if (!outcome.unavailable.empty()) item.set("unavailable", outcome.unavailable);
      all.array.push_back(std::move(item));
      if (!(outcome.ok && outcome.unavailable.empty())) ++failed;
    }
    std::cout << all.dump() << "\n";
    return failed ? 1 : 0;
  }
  if (urls.empty()) {
    std::cerr << "usage: pv-net [--timeout-ms N] [--max-redirects N] [--twice] [--body-bytes N] URL...\n";
    return 2;
  }
  set_own_stack_dns(doh_mode, doh_template, true);   // a test tool: a loopback http template is allowed
  CookieJar jar;
  NetworkPolicy network_policy;
  network_policy.user_agent = "PsychoVault-net/0.1";
  network_policy.send_dnt = dnt;
  network_policy.strip_referrer = strip_referrer;
  network_policy.blocked_hosts = blocked;
  network_policy.block_ads = !blocked.empty();  // the host list only applies while the blocker is on
  network_policy.top_level_host = top_host;
  if (cookies) network_policy.cookies = &jar;
  if (!cache_file.empty()) own_cache_load(cache_file);   // the disk tier, across processes
  g_limit_ms = timeout_ms;
  std::thread(watchdog).detach();
  DnsResolver resolver(system_dns_seams());
  ConnectionPool pool(make_connector(resolver), [] { return tick_ms(); });
  HttpClient client(pool, [] { return tick_ms(); });
  int failures = 0;
  for (const std::string &text : urls) {
    for (int round = 0; round < (twice ? 2 : 1); ++round) {
      Json out = Json::make_object();
      out.set("url", text);
      out.set("round", round + 1);
      { std::lock_guard<std::mutex> lock(g_url_mutex); g_current_url = text; }
      g_started = tick_ms();
      const auto parsed = parse_url(text);
      if (!parsed || !parsed->network()) {
        out.set("ok", false);
        out.set("errorCode", "net.invalid-request");
        out.set("error", "not an http or https address");
        std::cout << out.dump() << "\n";
        ++failures;
        continue;
      }
      if (policy_mode) {
        const uint64_t began = tick_ms();
        own_fetch_bypass_cache(reload && round == 1);  // the second fetch is the reload
        Resource got = own_fetch(*parsed, network_policy, RequestOptions{}, timeout_ms, kMaxResourceBytes);
        out.set("policy", true);
        out.set("ms", double(tick_ms() - began));
        out.set("finalUrl", got.url);
        out.set("status", got.status);
        out.set("mime", got.mime);
        out.set("ok", got.ok);
        out.set("refused", got.refused);
        out.set("bodyBytes", double(got.bytes.size()));
        const OwnCacheStats cache = own_cache_stats();
        out.set("cacheHits", double(cache.hits));
        out.set("cacheRevalidated", double(cache.revalidated));
        out.set("cacheStored", double(cache.stored));
        if (!got.ok) { out.set("error", got.error); add_tls_failure(out, parsed->host); ++failures; }
        if (body_bytes > 0) out.set("bodyPrefix", got.text.substr(0, size_t(body_bytes)));
        std::cout << out.dump() << "\n";
        continue;
      }
      FetchRequest request;
      request.scheme = parsed->scheme;
      request.host = parsed->host;
      request.port = int(parsed->effective_port());
      request.path = (parsed->path.empty() ? "/" : parsed->path) + (parsed->query.empty() ? "" : "?" + parsed->query);
      request.timeout_ms = timeout_ms;
      request.h2_prior_knowledge = h2c;
      if (post_bytes) {
        request.method = "POST";
        request.body.resize(post_bytes);
        for (size_t k = 0; k < post_bytes; ++k) request.body[k] = char((k * 31 + (k >> 8)) & 255);
      }
      request.headers = {{"Accept", "*/*"}, {"Accept-Encoding", supported_encodings()}, {"User-Agent", "PsychoVault-net/0.1"}};
      FollowOptions options;
      options.max_redirects = max_redirects;
      const uint64_t started = tick_ms();
      FollowResult result = follow(client, request, options);
      const uint64_t elapsed = tick_ms() - started;
      out.set("ms", double(elapsed));
      out.set("finalUrl", result.final_url);
      out.set("redirects", result.redirects);
      Json chain = Json::make_array();
      for (const auto &hop : result.chain) chain.array.push_back(Json(hop));
      out.set("chain", std::move(chain));
      out.set("downgraded", result.downgraded);
      out.set("reusedConnection", result.last.reused_connection);
      if (!result.error_code.empty() || !result.last.ok) {
        out.set("ok", false);
        out.set("errorCode", result.error_code.empty() ? result.last.error_code : result.error_code);
        out.set("error", result.error.empty() ? result.last.error : result.error);
        add_tls_failure(out, request.host);
        ++failures;
      } else {
        const HttpResponse &response = result.last.response;
        std::string body = response.body, encoding = header(response, "Content-Encoding"), why;
        out.set("status", response.status);
        out.set("protocol", response.protocol);
        out.set("contentType", header(response, "Content-Type"));
        out.set("contentEncoding", encoding);
        out.set("wireBytes", double(body.size()));
        bool decoded = true;
        if (!encoding.empty()) {
          std::string plain;
          decoded = decode_content_encoding(encoding, body, kMaxResourceBytes, plain, why);
          if (decoded) body = std::move(plain);
        }
        out.set("ok", decoded && response.status >= 200 && response.status < 400);
        if (!decoded) { out.set("errorCode", "net.decode"); out.set("error", why); }
        else if (response.status >= 400) { out.set("errorCode", "net.http-status"); out.set("error", "the server answered " + std::to_string(response.status)); }
        out.set("bodyBytes", double(body.size()));
        out.set("sha256", hex(sha256(Bytes(body.begin(), body.end()))));
        if (body_bytes > 0) out.set("bodyPrefix", body.substr(0, size_t(body_bytes)));
        if (!(decoded && response.status >= 200 && response.status < 400)) ++failures;
      }
      std::cout << out.dump() << "\n";
    }
  }
  g_started = 0;
  if (!cache_file.empty()) own_cache_save(cache_file);
  return failures ? 1 : 0;
}
