// PsychoVault original source. See Psycho_tls_policy.hpp.
#include "Psycho_tls_policy.hpp"
#include <algorithm>
#include <cctype>
#include <list>

namespace pv {
namespace {
std::string lowered(std::string s) {
  for (char &c : s) c = char(std::tolower((unsigned char)c));
  return s;
}
std::mutex g_failure_mutex;
std::map<std::string, TlsFailure> g_failures;
uint64_t g_failure_counter = 0;
bool overridable(CertVerdict v) { return v == CertVerdict::WrongName || v == CertVerdict::Expired || v == CertVerdict::Untrusted; }
} // namespace

const char *cert_verdict_name(CertVerdict verdict) {
  switch (verdict) {
    case CertVerdict::Accept: return "accept";
    case CertVerdict::WrongName: return "wrong-name";
    case CertVerdict::Expired: return "expired";
    case CertVerdict::Revoked: return "revoked";
    case CertVerdict::Untrusted: return "untrusted";
    case CertVerdict::Other: return "other";
  }
  return "other";
}

void tls_record_failure(const TlsFailure &failure) {
  std::lock_guard<std::mutex> lock(g_failure_mutex);
  TlsFailure stored = failure;
  stored.host = lowered(failure.host);
  stored.sequence = ++g_failure_counter;
  g_failures[stored.host] = stored;
  while (g_failures.size() > 64) {
    auto oldest = g_failures.begin();
    for (auto it = g_failures.begin(); it != g_failures.end(); ++it) if (it->second.sequence < oldest->second.sequence) oldest = it;
    g_failures.erase(oldest);
  }
}

bool tls_last_failure(const std::string &host, TlsFailure &out) {
  std::lock_guard<std::mutex> lock(g_failure_mutex);
  const auto found = g_failures.find(lowered(host));
  if (found == g_failures.end()) return false;
  out = found->second;
  return true;
}

void tls_clear_failures() {
  std::lock_guard<std::mutex> lock(g_failure_mutex);
  g_failures.clear();
}

bool CertExceptions::allow(const std::string &host, const std::string &fingerprint, CertVerdict verdict) {
  if (host.empty() || fingerprint.empty() || !overridable(verdict)) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  allowed_[{lowered(host), lowered(fingerprint), int(verdict)}] = ++counter_;
  while (allowed_.size() > 256) {
    auto oldest = allowed_.begin();
    for (auto it = allowed_.begin(); it != allowed_.end(); ++it) if (it->second < oldest->second) oldest = it;
    allowed_.erase(oldest);
  }
  return true;
}

bool CertExceptions::allows(const std::string &host, const std::string &fingerprint, CertVerdict verdict) const {
  if (host.empty() || fingerprint.empty() || !overridable(verdict)) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  return allowed_.count({lowered(host), lowered(fingerprint), int(verdict)}) != 0;
}

void CertExceptions::clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  allowed_.clear();
}

size_t CertExceptions::size() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return allowed_.size();
}

CertExceptions &cert_exceptions() {
  static CertExceptions instance;
  return instance;
}

CertDecision tls_decide(CertVerdict verdict, const std::string &host, const std::string &fingerprint) {
  if (verdict == CertVerdict::Accept) return CertDecision::Accept;
  if (overridable(verdict) && cert_exceptions().allows(host, fingerprint, verdict)) return CertDecision::AcceptOverridden;
  return CertDecision::Refuse;
}

} // namespace pv
