// PsychoVault original source. P4/S111: what a network failure means to the person looking at the page. Every
// code the network layer produces maps to a stage (where in the request it broke), a title, a plain sentence
// and whether trying again can help. The transport's older free-text errors are classified into the same
// codes, so one error page speaks one language.
#pragma once
#include <string>

namespace pv {

enum class NetStage {
  Offline, NameLookup, Connecting, SecureConnection, Proxy, SendingRequest, ReadingReply, Redirecting,
  SigningIn, Blocked, TimedOut, Cancelled, Unknown
};

struct NetErrorInfo {
  std::string code;        // the normalised code, e.g. "dns.not-found"
  NetStage stage = NetStage::Unknown;
  std::string stage_name;  // "name lookup", "secure connection", ...
  std::string title;       // short heading for the error page
  std::string detail;      // one or two plain sentences; names the stage and the host
  bool retryable = false;  // a plain reload could succeed
  bool show_page = true;   // false for a cancel: the person asked for it, so there is nothing to show
};

// `code` may be empty when only the old free-text `message` exists. `host` is the site being loaded, for copy.
NetErrorInfo describe_net_error(const std::string &code, const std::string &message, const std::string &host);
const char *stage_name(NetStage stage);
// Maps a free-text transport error onto a code ("" when it cannot tell).
std::string classify_message(const std::string &message);

// What a certificate-policy result from the operating system means for the connection. The numbers are the
// documented HRESULTs, so the decision can be tested anywhere. "No revocation information" is Accept: I do no
// live revocation lookups, so its absence says nothing against the certificate.
enum class CertVerdict { Accept, WrongName, Expired, Revoked, Untrusted, Other };
CertVerdict certificate_verdict(unsigned long windows_error);

} // namespace pv
