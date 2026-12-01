// PsychoVault original source. See Psycho_redirect.hpp.
#include "Psycho_redirect.hpp"
#include <algorithm>
#include <cctype>
#include <map>

namespace pv {
namespace {

std::string lowered(std::string s) {
  for (char &c : s) c = char(std::tolower((unsigned char)c));
  return s;
}

std::string header(const HttpResponse &response, const char *name) {
  const std::string wanted = lowered(name);
  for (const auto &entry : response.headers)
    if (lowered(entry.first) == wanted) return entry.second;
  return {};
}

std::vector<std::string> headers_named(const HttpResponse &response, const char *name) {
  std::vector<std::string> out;
  const std::string wanted = lowered(name);
  for (const auto &entry : response.headers)
    if (lowered(entry.first) == wanted) out.push_back(entry.second);
  return out;
}

Url url_of(const FetchRequest &request) {
  Url url;
  url.scheme = request.scheme;
  url.host = request.host;
  const int default_port = request.scheme == "https" ? 443 : 80;
  url.port = request.port == default_port ? std::string() : std::to_string(request.port);
  const size_t q = request.path.find('?');
  url.path = request.path.substr(0, q);
  if (q != std::string::npos) url.query = request.path.substr(q + 1);
  url.valid = true;
  return url;
}

void apply_url(FetchRequest &request, const Url &url) {
  request.scheme = url.scheme;
  request.host = url.host;
  request.port = int(url.effective_port());
  request.path = (url.path.empty() ? "/" : url.path) + (url.query.empty() ? "" : "?" + url.query);
}

bool same_origin(const FetchRequest &a, const FetchRequest &b) {
  return a.scheme == b.scheme && lowered(a.host) == lowered(b.host) && a.port == b.port;
}

void remove_header(FetchRequest &request, const std::string &name) {
  const std::string wanted = lowered(name);
  request.headers.erase(std::remove_if(request.headers.begin(), request.headers.end(),
                                       [&](const auto &h) { return lowered(h.first) == wanted; }),
                        request.headers.end());
}

} // namespace

FollowResult follow(HttpClient &client, const FetchRequest &start, const FollowOptions &options) {
  FollowResult result;
  FetchRequest request = start;
  std::map<std::string, int> seen;
  DigestState digest;
  bool sent_credentials = false, asked = false;
  std::string remembered_user, remembered_pass;
  for (;;) {
    if (options.before_request) {
      std::string code, message;
      if (!options.before_request(request, code, message)) {
        result.error_code = code.empty() ? "net.blocked" : code;
        result.error = message;
        result.last = FetchResult{};
        return result;
      }
    }
    const Url here = url_of(request);
    const std::string where = here.href(false);
    result.chain.push_back(where);
    result.final_url = where;
    if (++seen[request.method + " " + where] > options.max_repeats) {
      result.error_code = "net.redirect-loop";
      result.error = "the server keeps sending me back to " + where;
      return result;
    }
    result.last = client.fetch(request);
    if (result.last.ok && options.after_response) options.after_response(request, result.last.response);
    if (!result.last.ok) {
      result.error_code = result.last.error_code;
      result.error = result.last.error;
      return result;
    }
    const HttpResponse &response = result.last.response;
    const int status = response.status;

    if (status == 401) {
      const auto challenges = parse_challenges(headers_named(response, "WWW-Authenticate"));
      const AuthChallenge chosen = choose_challenge(challenges);
      if (chosen.scheme.empty()) return result;  // nothing I can answer: the 401 page is the answer
      const bool secure = request.scheme == "https";
      const bool stale = chosen.scheme == "digest" && lowered(chosen.param("stale")) == "true" && sent_credentials;
      if (sent_credentials && !stale) {
        result.credentials_rejected = true;
        return result;
      }
      if (chosen.scheme == "basic" && !secure && !options.allow_basic_over_http) {
        result.error_code = "net.auth-insecure";
        result.error = "that server wants a password sent unprotected over http, which I will not do without being told to";
        return result;
      }
      if (!stale) {
        if (asked || !options.credentials) return result;
        AuthPrompt prompt{chosen.scheme, chosen.param("realm"), request.host, request.port, secure, false};
        asked = true;
        if (!options.credentials(prompt, remembered_user, remembered_pass)) return result;
      }
      std::string value, why;
      if (chosen.scheme == "basic") {
        value = basic_authorization(remembered_user, remembered_pass);
      } else {
        if (stale) digest = DigestState{};  // a new nonce restarts the count
        const std::string cnonce = options.cnonce ? options.cnonce() : "00000000";
        if (!digest_authorization(chosen, remembered_user, remembered_pass, request.method, request.path, cnonce, digest, value, why)) {
          result.error_code = "net.auth-unsupported";
          result.error = why;
          return result;
        }
      }
      remove_header(request, "Authorization");
      request.headers.emplace_back("Authorization", value);
      sent_credentials = true;
      seen.erase(request.method + " " + where);  // the same URL again is the point, not a loop
      continue;
    }
    if (sent_credentials && status != 401 && !(status >= 300 && status < 400)) result.authenticated = true;

    const bool redirect = status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
    const std::string location = header(response, "Location");
    if (!redirect || location.empty()) return result;
    if (++result.redirects > options.max_redirects) {
      result.error_code = "net.too-many-redirects";
      result.error = "that address redirected more than " + std::to_string(options.max_redirects) + " times";
      return result;
    }
    const auto next = resolve_url(here, location);
    if (!next || !next->valid) {
      // A Location with a scheme that is not http or https is a redirect somewhere a redirect may not go
      // (javascript:, data:, file:, ...), however it parses. Anything else unreadable is shown as sent.
      size_t colon = location.find(':');
      bool has_scheme = colon != std::string::npos && colon > 0 && std::isalpha((unsigned char)location[0]);
      for (size_t i = 0; has_scheme && i < colon; ++i)
        if (!std::isalnum((unsigned char)location[i]) && location[i] != '+' && location[i] != '-' && location[i] != '.') has_scheme = false;
      if (has_scheme) {
        result.error_code = "net.redirect-scheme";
        result.error = "that address redirected to " + lowered(location.substr(0, colon)) + ":, which a redirect may not do";
      }
      return result;
    }
    if (!next->network()) {
      result.error_code = "net.redirect-scheme";
      result.error = "that address redirected to " + next->scheme + ":, which a redirect may not do";
      return result;
    }
    FetchRequest following = request;
    apply_url(following, *next);
    if (request.scheme == "https" && following.scheme == "http") result.downgraded = true;
    // 303 always becomes a GET (a HEAD stays one); 301 and 302 turn a POST into a GET; 307 and 308 keep both.
    if ((status == 303 && request.method != "GET" && request.method != "HEAD") ||
        ((status == 301 || status == 302) && request.method == "POST")) {
      following.method = "GET";
      following.body.clear();
      remove_header(following, "Content-Type");
    }
    if (!same_origin(request, following)) {
      remove_header(following, "Authorization");
      remove_header(following, "Cookie");
      remove_header(following, "Proxy-Authorization");
      for (const auto &name : options.sensitive_headers) remove_header(following, name);
      sent_credentials = false;
      asked = false;
      digest = DigestState{};
    }
    request = std::move(following);
  }
}

} // namespace pv
