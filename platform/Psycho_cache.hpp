// PsychoVault original source. P4/S107: an HTTP cache that follows RFC 9111 for a private (per-user) cache:
// what may be stored, how long it stays fresh, when it must be revalidated, how Vary splits one URL into
// several answers, what an unsafe request invalidates, and how a bounded memory tier evicts. Entries are
// keyed by a partition (the top-level site) as well as the URL, so one site cannot learn what another loaded.
// This module is pure: the caller supplies the clock and moves bytes to and from disk (to_json/from_json).
#pragma once
#include "Psycho_transport.hpp"
#include <map>
#include <string>
#include <vector>

namespace pv {

using HeaderList = std::vector<std::pair<std::string, std::string>>;

// HTTP-date (IMF-fixdate, obsolete RFC 850 and asctime forms) to seconds since the epoch; -1 when unreadable.
double parse_http_date(const std::string &text);

struct CacheRequest {
  std::string method = "GET";
  Url url;
  HeaderList headers;
  std::string partition;  // the top-level site; "" for an unpartitioned load
};

struct CacheEntry {
  std::string key, partition;
  int status = 0;
  std::string reason;
  HeaderList headers;
  std::string body;
  HeaderList vary_request;  // lower-case name -> the request's value when this was stored
  double request_time = 0, response_time = 0;
  double last_used = 0;
};

enum class CacheDecision {
  Miss,                   // nothing usable: go to the network
  Fresh,                  // serve it as is
  Revalidate,             // ask the server with the validators in `conditional`
  ServeStaleRevalidate,   // serve it now and refresh in the background (stale-while-revalidate)
};

struct CacheLookup {
  CacheDecision decision = CacheDecision::Miss;
  CacheEntry entry;        // valid unless Miss
  double age_seconds = 0;
  double lifetime_seconds = 0;
  HeaderList conditional;  // If-None-Match / If-Modified-Since for Revalidate
};

class HttpCache {
public:
  struct Limits {
    size_t memory_bytes = 32u * 1024 * 1024;
    double max_entry_fraction = 0.2;  // one entry may use at most this share
  };
  HttpCache() : limits_() {}
  explicit HttpCache(Limits limits) : limits_(limits) {}

  // Stores a response if the rules allow it. `request_time`/`response_time` are seconds on the caller's clock.
  bool store(const CacheRequest &request, const HttpResponse &response, double request_time, double response_time);
  CacheLookup lookup(const CacheRequest &request, double now);
  // A 304 for a conditional request: refreshes the stored entry and returns the full response to serve. False
  // when the 304 does not belong to the stored entry (a different strong validator).
  bool refresh(const CacheRequest &request, const HttpResponse &not_modified, double request_time, double response_time,
               HttpResponse &merged);
  // After a successful unsafe request (POST, PUT, DELETE, PATCH): drop the target and same-origin Location and
  // Content-Location.
  void invalidate_after(const CacheRequest &request, const HttpResponse &response);
  void remove(const CacheRequest &request);
  void clear();
  size_t entries() const;
  size_t bytes() const { return bytes_; }

  // For the disk tier. Bodies are written as base64 (a body is bytes, not text). `max_bytes` bounds what is written:
  // the most recently used entries are kept first; `max_age_seconds` drops entries whose answer is older than that
  // (relative to `now`). from_json also reads the older form with the body as plain text.
  Json to_json(size_t max_bytes = size_t(-1), double now = 0, double max_age_seconds = 0) const;
  void from_json(const Json &json);

private:
  static std::string key_of(const std::string &partition, const Url &url);
  void evict_to_fit(size_t incoming);
  Limits limits_;
  std::map<std::string, std::vector<CacheEntry>> store_;  // key -> variants (one per Vary combination)
  size_t bytes_ = 0;
  double clock_ = 0;  // the newest time seen, for LRU stamps
};

} // namespace pv
