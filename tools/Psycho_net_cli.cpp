// PsychoVault original source. P4/S112: a command-line way to run my own network stack against real servers:
// my DNS policy, my sockets and TLS, my HTTP client, redirects and content decoding. It prints one JSON object
// per URL, so a run can be recorded, compared and replayed. It never reads or writes a profile.
//   pv-net [--timeout-ms N] [--max-redirects N] [--twice] [--body-bytes N] URL...
#include "../engine/Psycho_encoding.hpp"
#include "../platform/Psycho_redirect.hpp"
#include <chrono>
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

int main(int argc, char **argv) {
  int timeout_ms = 20000, max_redirects = 10, body_bytes = 0;
  bool twice = false;
  std::vector<std::string> urls;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--timeout-ms" && i + 1 < argc) timeout_ms = std::atoi(argv[++i]);
    else if (arg == "--max-redirects" && i + 1 < argc) max_redirects = std::atoi(argv[++i]);
    else if (arg == "--body-bytes" && i + 1 < argc) body_bytes = std::atoi(argv[++i]);
    else if (arg == "--twice") twice = true;
    else urls.push_back(arg);
  }
  if (urls.empty()) {
    std::cerr << "usage: pv-net [--timeout-ms N] [--max-redirects N] [--twice] [--body-bytes N] URL...\n";
    return 2;
  }
  DnsResolver resolver(system_dns_seams());
  ConnectionPool pool(make_connector(resolver), [] { return tick_ms(); });
  HttpClient client(pool, [] { return tick_ms(); });
  int failures = 0;
  for (const std::string &text : urls) {
    for (int round = 0; round < (twice ? 2 : 1); ++round) {
      Json out = Json::make_object();
      out.set("url", text);
      out.set("round", round + 1);
      const auto parsed = parse_url(text);
      if (!parsed || !parsed->network()) {
        out.set("ok", false);
        out.set("errorCode", "net.invalid-request");
        out.set("error", "not an http or https address");
        std::cout << out.dump() << "\n";
        ++failures;
        continue;
      }
      FetchRequest request;
      request.scheme = parsed->scheme;
      request.host = parsed->host;
      request.port = int(parsed->effective_port());
      request.path = (parsed->path.empty() ? "/" : parsed->path) + (parsed->query.empty() ? "" : "?" + parsed->query);
      request.timeout_ms = timeout_ms;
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
        ++failures;
      } else {
        const HttpResponse &response = result.last.response;
        std::string body = response.body, encoding = header(response, "Content-Encoding"), why;
        out.set("status", response.status);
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
  return failures ? 1 : 0;
}
