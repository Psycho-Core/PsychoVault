// PsychoVault original source. P4/S104 and S110: what the TLS layer does with a certificate it will not trust,
// kept free of any operating-system call so the decisions can be tested anywhere. A failed certificate is
// recorded (what it was, whose, when) so a page can explain it; a person can then choose to go on anyway for that
// one certificate, for this session only. Nothing here weakens a check by itself: only an explicit exception,
// keyed by host, certificate fingerprint and the kind of failure, turns a refusal into an override.
#pragma once
#include "Psycho_net_errors.hpp"
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace pv {

struct TlsFailure {
  std::string host, verdict;  // verdict: "wrong-name", "expired", "untrusted", "revoked" or "other"
  std::string fingerprint;    // SHA-256 of the certificate, lower-case hex
  std::string subject, issuer, not_before, not_after;
  std::string message;        // the refusal as the layer worded it
  uint64_t sequence = 0;      // later failures have larger numbers
};

const char *cert_verdict_name(CertVerdict verdict);

// The most recent certificate failure seen for a host (bounded: the 64 newest hosts are kept).
void tls_record_failure(const TlsFailure &failure);
bool tls_last_failure(const std::string &host, TlsFailure &out);
void tls_clear_failures();

// Session-only exceptions. A host that has asked for https (Strict-Transport-Security) must be refused by the caller
// before it asks; this class only enforces what it can know: the three fields and a verdict that may be overridden.
class CertExceptions {
public:
  // Returns false (and stores nothing) for an empty host or fingerprint, or for a verdict that may never be overridden
  // (revoked, other, accept).
  bool allow(const std::string &host, const std::string &fingerprint, CertVerdict verdict);
  bool allows(const std::string &host, const std::string &fingerprint, CertVerdict verdict) const;
  void clear();
  size_t size() const;

private:
  struct Key {
    std::string host, fingerprint;
    int verdict;
    bool operator<(const Key &o) const { return std::tie(host, fingerprint, verdict) < std::tie(o.host, o.fingerprint, o.verdict); }
  };
  mutable std::mutex mutex_;
  std::map<Key, uint64_t> allowed_;
  uint64_t counter_ = 0;
};
CertExceptions &cert_exceptions();

enum class CertDecision { Accept, Refuse, AcceptOverridden };
// Accept for a good certificate; Refuse for anything that cannot be overridden or has no exception; AcceptOverridden
// when this very certificate was allowed for this host and this kind of failure.
CertDecision tls_decide(CertVerdict verdict, const std::string &host, const std::string &fingerprint);

} // namespace pv
