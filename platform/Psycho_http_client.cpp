// PsychoVault original source. See Psycho_http_client.hpp.
#include "Psycho_http_client.hpp"
#include "Psycho_h2.hpp"
#include "Psycho_net_errors.hpp"
#include <algorithm>
#include <cctype>
#include <cstring>

namespace pv {
namespace {

bool token_char(unsigned char c) {
  return std::isalnum(c) || std::strchr("!#$%&'*+-.^_`|~", c) != nullptr;
}
bool is_token(const std::string &text) {
  return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) { return token_char((unsigned char)c); });
}
bool idempotent(const std::string &method) {
  return method == "GET" || method == "HEAD" || method == "OPTIONS" || method == "PUT" || method == "DELETE";
}

// Wraps a stream so a whole exchange has a deadline and can be cancelled between reads and writes.
class GuardedStream : public Stream {
public:
  GuardedStream(Stream &inner, std::function<uint64_t()> now, uint64_t deadline, const std::atomic<bool> *cancel)
      : inner_(inner), now_(std::move(now)), deadline_(deadline), cancel_(cancel) {}
  bool write_all(const uint8_t *data, size_t size, std::string &error) override {
    return check(error) && inner_.write_all(data, size, error);
  }
  bool read_some(uint8_t *out, size_t capacity, size_t &got, std::string &error) override {
    // One blocking read never outlives the request: it waits at most a second at a time, and between waits the
    // deadline and the cancel switch are looked at. A read that merely timed out is tried again until time is up.
    for (;;) {
      if (!check(error)) return false;
      const int64_t left = int64_t(deadline_) - int64_t(now_());
      inner_.set_read_timeout(int((std::min<int64_t>)(1000, (std::max<int64_t>)(1, left))));
      error.clear();
      if (inner_.read_some(out, capacity, got, error)) return true;
      if (error != kReadTimedOut) return false;
      error.clear();
    }
  }
  void set_read_timeout(int milliseconds) override { inner_.set_read_timeout(milliseconds); }
  bool alive() const override { return inner_.alive(); }
  const char *stopped = nullptr;  // "net.timeout" or "net.cancelled" once a guard has fired

private:
  bool check(std::string &error) {
    if (cancel_ && cancel_->load()) {
      stopped = "net.cancelled";
      error = "the request was cancelled";
      return false;
    }
    if (now_() > deadline_) {
      stopped = "net.timeout";
      error = "the request took longer than its time limit";
      return false;
    }
    return true;
  }
  Stream &inner_;
  std::function<uint64_t()> now_;
  uint64_t deadline_;
  const std::atomic<bool> *cancel_;
};

} // namespace

bool validate_request(const FetchRequest &request, std::string &code, std::string &error) {
  code = "net.invalid-request";
  if (!is_token(request.method)) { error = "the method is not a valid HTTP method"; return false; }
  if (request.host.empty() || request.host.size() > 253) { error = "the request has no usable host"; return false; }
  if (request.path.empty() || request.path[0] != '/') { error = "the path must start with a slash"; return false; }
  for (unsigned char c : request.path)
    if (c <= 0x20 || c == 0x7f) { error = "the path has a space or control character, which would split the request line"; return false; }
  if (request.scheme != "http" && request.scheme != "https") { error = "only http and https are fetched"; return false; }
  if (request.port < 1 || request.port > 65535) { error = "the port is out of range"; return false; }
  static const char *const owned[] = {"host", "content-length", "connection", "transfer-encoding", "upgrade", "te", "keep-alive", "proxy-connection"};
  for (const auto &header : request.headers) {
    if (!is_token(header.first)) { error = "a header name is not a valid token: " + header.first; return false; }
    std::string lowered = header.first;
    for (char &c : lowered) c = char(std::tolower((unsigned char)c));
    for (const char *name : owned)
      if (lowered == name) { error = "the client sets " + header.first + " itself"; return false; }
    for (unsigned char c : header.second)
      if (c == '\r' || c == '\n' || c == 0 || (c < 0x20 && c != '\t')) {
        error = "the value of " + header.first + " has a line break or control character";
        return false;
      }
  }
  if (request.body.size() > 0 && (request.method == "GET" || request.method == "HEAD")) {
    error = request.method + " does not carry a body here";
    return false;
  }
  code.clear();
  return true;
}

std::unique_ptr<Stream> ConnectionPool::acquire(const PoolKey &key, int timeout_ms, bool &reused, std::string &error) {
  reused = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    evict_locked(now_());
    auto found = idle_.find(key);
    while (found != idle_.end() && !found->second.empty()) {
      Idle entry = std::move(found->second.back());  // the most recently used is the most likely to be alive
      found->second.pop_back();
      if (entry.stream && entry.stream->alive()) {
        reused = true;
        return std::move(entry.stream);
      }
    }
  }
  return connector_ ? connector_(key, timeout_ms, error) : nullptr;
}

void ConnectionPool::release(const PoolKey &key, std::unique_ptr<Stream> stream, bool reusable) {
  if (!stream || !reusable || !stream->alive()) return;
  std::lock_guard<std::mutex> lock(mutex_);
  const uint64_t now = now_();
  evict_locked(now);
  auto &list = idle_[key];
  list.push_back({std::move(stream), now});
  while (list.size() > limits_.idle_per_host) list.erase(list.begin());
  size_t total = 0;
  for (const auto &entry : idle_) total += entry.second.size();
  while (total > limits_.idle_total) {
    // Drop the connection that has been idle the longest, wherever it is.
    auto oldest = idle_.end();
    for (auto it = idle_.begin(); it != idle_.end(); ++it)
      if (!it->second.empty() && (oldest == idle_.end() || it->second.front().since < oldest->second.front().since)) oldest = it;
    if (oldest == idle_.end()) break;
    oldest->second.erase(oldest->second.begin());
    --total;
  }
}

void ConnectionPool::evict_locked(uint64_t now) {
  for (auto it = idle_.begin(); it != idle_.end();) {
    auto &list = it->second;
    list.erase(std::remove_if(list.begin(), list.end(), [&](const Idle &entry) {
      return now - entry.since > limits_.idle_ms || !entry.stream || !entry.stream->alive();
    }), list.end());
    it = list.empty() ? idle_.erase(it) : std::next(it);
  }
}

size_t ConnectionPool::idle() const {
  std::lock_guard<std::mutex> lock(mutex_);
  size_t total = 0;
  for (const auto &entry : idle_) total += entry.second.size();
  return total;
}

void ConnectionPool::close_all() {
  std::lock_guard<std::mutex> lock(mutex_);
  idle_.clear();
}

FetchResult HttpClient::fetch(const FetchRequest &request) {
  FetchResult result;
  std::string code;
  if (!validate_request(request, code, result.error)) {
    result.error_code = code;
    return result;
  }
  const bool h2c = request.h2_prior_knowledge && request.scheme == "http";
  const PoolKey key{h2c ? std::string("h2c") : request.scheme, request.host, request.port};
  const uint64_t deadline = now_() + uint64_t((std::max)(1, request.timeout_ms));
  for (int attempt = 0; attempt < 2; ++attempt) {
    bool reused = false;
    std::string error;
    const int remaining = int((std::max<int64_t>)(1, int64_t(deadline) - int64_t(now_())));
    std::unique_ptr<Stream> stream = pool_.acquire(key, remaining, reused, error);
    if (!stream) {
      result.error = error.empty() ? "I could not connect to " + request.host : error;
      result.error_code = "net.connect";
      // A connector may name the stage that failed by prefixing its message with "code|" (dns.not-found|...).
      const size_t bar = result.error.find('|');
      if (bar != std::string::npos && bar > 0 && bar < 40 && result.error.find(' ') > bar) {
        result.error_code = result.error.substr(0, bar);
        result.error = result.error.substr(bar + 1);
      }
      return result;
    }
    result.reused_connection = reused;
    GuardedStream guarded(*stream, now_, deadline, request.cancel);
    HttpRequest wire;
    wire.method = request.method;
    wire.path = request.path;
    wire.host = request.host;
    wire.port = request.port;
    wire.headers = request.headers;
    wire.body = request.body;
    wire.max_bytes = request.max_bytes;
    wire.keep_alive = true;
    HttpResponse response;
    std::string exchange_error;
    net_stage("sending the request");
    const bool use_h2 = h2c || stream->negotiated_protocol() == "h2";
    bool ok;
    if (use_h2) {
      // The HTTP/2 connection state (SETTINGS, HPACK table, stream numbers) lives on the pooled stream.
      guarded.app_state = stream->app_state;
      ok = h2_exchange(guarded, wire, request.scheme == "https", response, exchange_error);
      stream->app_state = guarded.app_state;
    } else {
      ok = http_exchange(guarded, wire, response, exchange_error);
    }
    net_stage("between requests");
    if (ok) {
      result.ok = true;
      result.response = std::move(response);
      pool_.release(key, std::move(stream), result.response.reusable);
      return result;
    }
    if (guarded.stopped) {
      result.error = exchange_error;
      result.error_code = guarded.stopped;
      return result;
    }
    // A blocking read that ran into the socket's own timeout comes back as a read error; if the deadline has
    // passed by then, the honest name for it is a timeout, not a protocol fault.
    if (now_() >= deadline) {
      result.error = "the request took longer than its time limit";
      result.error_code = "net.timeout";
      return result;
    }
    // A connection that sat idle may have been closed by the server. If nothing of a reply arrived and the
    // request is safe to repeat, one more try on a fresh connection is invisible to the page.
    if (reused && attempt == 0 && response.status == 0 && idempotent(request.method)) {
      result.retried = true;
      continue;
    }
    result.error = exchange_error;
    result.error_code = "net.protocol";
    return result;
  }
  result.error = "the request failed twice";
  result.error_code = "net.protocol";
  return result;
}

namespace {
std::atomic<bool> g_http2{true};
}
void set_http2_enabled(bool enabled) { g_http2.store(enabled); }
bool http2_enabled() { return g_http2.load(); }

ConnectionPool::Connector make_connector(DnsResolver &resolver, bool allow_h2) {
  return [&resolver, allow_h2](const PoolKey &key, int timeout_ms, std::string &error) -> std::unique_ptr<Stream> {
    std::vector<IpAddress> addresses;
    DnsFailure failure;
    net_stage("looking up the name");
    if (!resolver.resolve(key.host, addresses, failure)) {
      error = failure.code + "|" + failure.message;
      return nullptr;
    }
    // Each address in turn, in the order the policy gave; the first that connects wins.
    std::string last = "I could not connect to " + key.host;
    for (size_t index = 0; index < addresses.size(); ++index) {
      const auto &address = addresses[index];
      Socket socket;
      std::string attempt_error;
      net_stage("connecting");
      // An address that does not answer must not use up the whole budget while others are still to try: every
      // address but the last gets a few seconds, the last gets whatever remains.
      const int attempt_ms = index + 1 < addresses.size() ? (std::min)(timeout_ms, 4000) : timeout_ms;
      if (!socket.connect_to(address.text, key.port, attempt_ms, attempt_error, "that server")) {
        last = attempt_error;
        continue;
      }
      auto base = std::make_unique<SocketStream>(std::move(socket));
      if (key.scheme != "https") return base;  // "http" and "h2c" are both plain TCP
      net_stage("TLS handshake");
      auto tls = TlsStream::open(*base, key.host, attempt_error, timeout_ms, allow_h2 && http2_enabled());
      if (!tls) {
        {
          std::string code = classify_message(attempt_error);
          if (code.rfind("tls.", 0) != 0) code = "tls.handshake";
          error = code + "|" + attempt_error;
        }
        return nullptr;
      }
      // The TLS stream reads and writes through the socket stream, so both live as long as the connection.
      struct Bound : Stream {
        std::unique_ptr<Stream> under;
        std::unique_ptr<TlsStream> tls;
        bool write_all(const uint8_t *d, size_t n, std::string &e) override { return tls->write_all(d, n, e); }
        bool read_some(uint8_t *o, size_t c, size_t &g, std::string &e) override { return tls->read_some(o, c, g, e); }
        bool alive() const override { return tls->alive(); }
        std::string negotiated_protocol() const override { return tls->negotiated_protocol(); }
      };
      auto bound = std::make_unique<Bound>();
      bound->under = std::move(base);
      bound->tls = std::move(tls);
      return bound;
    }
    error = last;
    return nullptr;
  };
}

} // namespace pv
