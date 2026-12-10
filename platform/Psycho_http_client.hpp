// PsychoVault original source. P4/S101: my own HTTP/1.1 client around the exchange in Psycho_transport.
// It adds what a browser needs on top of one request and one reply: a request that is checked before it is
// written, a keep-alive pool, a deadline and a cancel switch, and one safe retry. Connecting is a seam, so
// the pool and the retry logic are tested with scripted streams and nothing here touches a network.
#pragma once
#include "Psycho_dns.hpp"
#include "Psycho_transport.hpp"
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <tuple>

namespace pv {

struct PoolKey {
  std::string scheme, host;
  int port = 0;
  bool operator<(const PoolKey &o) const {
    return std::tie(scheme, host, port) < std::tie(o.scheme, o.host, o.port);
  }
};

class ConnectionPool {
public:
  struct Limits {
    size_t idle_per_host = 6, idle_total = 32;
    uint64_t idle_ms = 30000;
  };
  // Dials a fresh connection (DNS, socket, TLS). Returns null and sets `error` on failure.
  using Connector = std::function<std::unique_ptr<Stream>(const PoolKey &, int timeout_ms, std::string &error)>;
  ConnectionPool(Connector connector, std::function<uint64_t()> now_ms, Limits limits)
      : connector_(std::move(connector)), now_(std::move(now_ms)), limits_(limits) {}
  ConnectionPool(Connector connector, std::function<uint64_t()> now_ms)
      : ConnectionPool(std::move(connector), std::move(now_ms), Limits()) {}

  // An idle connection that is still open, else a new one. `reused` says which.
  std::unique_ptr<Stream> acquire(const PoolKey &key, int timeout_ms, bool &reused, std::string &error);
  // Keeps the connection for later when `reusable`, otherwise drops it.
  void release(const PoolKey &key, std::unique_ptr<Stream> stream, bool reusable);
  size_t idle() const;
  void close_all();

private:
  struct Idle {
    std::unique_ptr<Stream> stream;
    uint64_t since;
  };
  void evict_locked(uint64_t now);
  Connector connector_;
  std::function<uint64_t()> now_;
  Limits limits_;
  mutable std::mutex mutex_;
  std::map<PoolKey, std::vector<Idle>> idle_;
};

struct FetchRequest {
  std::string method = "GET";
  std::string scheme = "http", host, path = "/";
  int port = 80;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  int timeout_ms = 30000;           // the whole exchange, not one read
  size_t max_bytes = kMaxResourceBytes;
  const std::atomic<bool> *cancel = nullptr;
  // Speak cleartext HTTP/2 straight away (RFC 9113 3.3, "prior knowledge"). For tests against an h2c server.
  bool h2_prior_knowledge = false;
};

struct FetchResult {
  bool ok = false;
  std::string error;
  std::string error_code;  // net.invalid-request, net.timeout, net.cancelled, net.connect, net.protocol
  HttpResponse response;
  bool reused_connection = false;
  bool retried = false;
};

// The checks a request passes before a byte is written: a method and path that cannot split the request line,
// header names that are tokens, values that cannot carry a line break, and no header the client owns.
bool validate_request(const FetchRequest &request, std::string &code, std::string &error);

class HttpClient {
public:
  explicit HttpClient(ConnectionPool &pool, std::function<uint64_t()> now_ms) : pool_(pool), now_(std::move(now_ms)) {}
  FetchResult fetch(const FetchRequest &request);

private:
  ConnectionPool &pool_;
  std::function<uint64_t()> now_;
};

// HTTP/2 over TLS is offered through ALPN unless switched off. On by default; a server that does not pick h2
// gets HTTP/1.1 as before.
void set_http2_enabled(bool enabled);
bool http2_enabled();

// The connector for real use: my DNS policy, a socket, and TLS for https (Windows). `allow_h2` false keeps one
// connector on HTTP/1.1 whatever the global switch says (DNS over HTTPS uses that).
ConnectionPool::Connector make_connector(DnsResolver &resolver, bool allow_h2 = true);

} // namespace pv
