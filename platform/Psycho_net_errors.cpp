// PsychoVault original source. See Psycho_net_errors.hpp.
#include "Psycho_net_errors.hpp"
#include <algorithm>
#include <cctype>

namespace pv {
namespace {

std::string lowered(std::string s) {
  for (char &c : s) c = char(std::tolower((unsigned char)c));
  return s;
}
bool has(const std::string &text, const char *needle) { return text.find(needle) != std::string::npos; }

struct Row {
  const char *code;
  NetStage stage;
  const char *title;
  const char *detail;  // "%h" is replaced by the host
  bool retryable;
};

const Row kRows[] = {
    {"net.offline", NetStage::Offline, "You're offline", "This computer has no network connection right now, so %h could not be reached.", true},
    {"dns.invalid-name", NetStage::NameLookup, "That isn't a valid address", "\"%h\" is not a web address I can look up. Check it for typing mistakes.", false},
    {"dns.not-found", NetStage::NameLookup, "Can't find that site", "The name lookup for %h found nothing. The address may be misspelled, or the site may no longer exist.", true},
    {"dns.no-address", NetStage::NameLookup, "No usable address", "%h has no address in a family this browser is set to use. The IPv4/IPv6 setting may be too narrow.", false},
    {"dns.timeout", NetStage::NameLookup, "The name lookup timed out", "My name lookup for %h got no answer in time. Your connection or DNS server may be slow.", true},
    {"dns.refused", NetStage::NameLookup, "The name lookup was refused", "The system's name lookup for %h failed. A DNS or network setting may be wrong.", true},
    {"dns.remote", NetStage::Proxy, "The proxy looks this name up", "%h is resolved by your proxy, not by this computer, and the proxy could not do it.", true},
    {"net.connect", NetStage::Connecting, "Couldn't connect", "%h did not accept a connection. The site may be down, or a firewall may be blocking it.", true},
    {"net.timeout", NetStage::TimedOut, "The site took too long", "%h did not finish answering within the time limit.", true},
    {"net.cancelled", NetStage::Cancelled, "Stopped", "The request was stopped.", false},
    {"net.protocol", NetStage::ReadingReply, "The reply wasn't valid", "%h sent back something that is not a valid web reply, so I could not read it.", true},
    {"net.decode", NetStage::ReadingReply, "The reply was damaged", "The reply from %h was compressed in a way I could not undo, or it was damaged on the way.", true},
    {"net.too-large", NetStage::ReadingReply, "The reply was too large", "The reply from %h is larger than I will hold in memory.", false},
    {"net.invalid-request", NetStage::SendingRequest, "I could not send that request", "The request to %h was not well formed, so nothing was sent.", false},
    {"net.too-many-redirects", NetStage::Redirecting, "Too many redirects", "%h keeps sending the browser to another address. Clearing this site's cookies sometimes fixes it.", false},
    {"net.redirect-loop", NetStage::Redirecting, "A redirect loop", "%h sends the browser around in a circle. Clearing this site's cookies sometimes fixes it.", false},
    {"net.redirect-scheme", NetStage::Blocked, "A redirect was blocked", "%h tried to redirect somewhere a redirect may not go, so I stopped.", false},
    {"net.auth-insecure", NetStage::SigningIn, "Sign-in not sent", "%h asked for a password over an unprotected connection, which I will not send.", false},
    {"net.auth-unsupported", NetStage::SigningIn, "That sign-in method isn't supported", "%h asked for a kind of sign-in I cannot answer.", false},
    {"net.blocked", NetStage::Blocked, "Blocked", "A rule in this browser blocked the request to %h.", false},
    {"tls.cert-name", NetStage::SecureConnection, "The certificate is for another site", "The secure connection to %h presented a certificate for a different name, so it may not be the real site.", false},
    {"tls.cert-expired", NetStage::SecureConnection, "The certificate has expired", "The secure connection to %h presented an expired certificate. If your clock is wrong, fixing it may help.", false},
    {"tls.cert-revoked", NetStage::SecureConnection, "The certificate was revoked", "The secure connection to %h presented a certificate its issuer has withdrawn, so I stopped.", false},
    {"tls.cert-untrusted", NetStage::SecureConnection, "The certificate isn't trusted", "The secure connection to %h presented a certificate that no trusted authority vouches for.", false},
    {"tls.version", NetStage::SecureConnection, "An outdated secure connection", "%h only offers an old, weak version of the secure connection, which I will not use.", false},
    {"tls.handshake", NetStage::SecureConnection, "The secure connection failed", "I could not set up a secure connection to %h.", true},
    {"proxy.connect", NetStage::Proxy, "Couldn't reach the proxy", "The proxy that carries traffic to %h could not be reached. Nothing was sent directly.", true},
    {"proxy.auth", NetStage::Proxy, "The proxy wants a sign-in", "The proxy that carries traffic to %h asked for a user name and password.", false},
    {"proxy.failclosed", NetStage::Proxy, "Stopped to keep you protected", "The proxy path to %h is not working, and the browser is set never to fall back to a direct connection, so nothing was sent.", true},
};

std::string with_host(const std::string &text, const std::string &host) {
  const std::string name = host.empty() ? "that site" : host;
  std::string out;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '%' && i + 1 < text.size() && text[i + 1] == 'h') { out += name; ++i; }
    else out.push_back(text[i]);
  }
  return out;
}

} // namespace

CertVerdict certificate_verdict(unsigned long error) {
  switch (error) {
    case 0x00000000ul: return CertVerdict::Accept;
    case 0x80092012ul:  // CRYPT_E_NO_REVOCATION_CHECK
    case 0x80092013ul:  // CRYPT_E_REVOCATION_OFFLINE
      return CertVerdict::Accept;
    case 0x800B010Ful: return CertVerdict::WrongName;   // CERT_E_CN_NO_MATCH
    case 0x800B0101ul:                                   // CERT_E_EXPIRED
    case 0x800B0102ul: return CertVerdict::Expired;      // CERT_E_VALIDITYPERIODNESTING
    case 0x80092010ul: return CertVerdict::Revoked;      // CRYPT_E_REVOKED
    case 0x800B0109ul:                                   // CERT_E_UNTRUSTEDROOT
    case 0x800B010Aul: return CertVerdict::Untrusted;    // CERT_E_CHAINING
    default: return CertVerdict::Other;
  }
}

const char *stage_name(NetStage stage) {
  switch (stage) {
    case NetStage::Offline: return "network connection";
    case NetStage::NameLookup: return "name lookup";
    case NetStage::Connecting: return "connecting";
    case NetStage::SecureConnection: return "secure connection";
    case NetStage::Proxy: return "proxy";
    case NetStage::SendingRequest: return "sending the request";
    case NetStage::ReadingReply: return "reading the reply";
    case NetStage::Redirecting: return "redirects";
    case NetStage::SigningIn: return "sign-in";
    case NetStage::Blocked: return "a block rule";
    case NetStage::TimedOut: return "waiting for the reply";
    case NetStage::Cancelled: return "cancelled";
    case NetStage::Unknown: return "unknown";
  }
  return "unknown";
}

std::string classify_message(const std::string &message) {
  const std::string m = lowered(message);
  if (m.empty()) return {};
  if (has(m, "fail-closed")) return "proxy.failclosed";
  // The error numbers WinHTTP reports for the direct path ("network request failed (error 12007)").
  if (has(m, "(error 12007)") || has(m, "(error 12008)")) return "dns.not-found";
  if (has(m, "(error 12002)") || has(m, "(error 12005)")) return "net.timeout";
  if (has(m, "(error 12029)") || has(m, "(error 12030)") || has(m, "(error 12031)") || has(m, "(error 12163)")) return "net.connect";
  if (has(m, "(error 12037)")) return "tls.cert-expired";
  if (has(m, "(error 12038)")) return "tls.cert-name";
  if (has(m, "(error 12044)") || has(m, "(error 12045)") || has(m, "(error 12169)") || has(m, "(error 12175)") || has(m, "(error 12157)")) return "tls.handshake";
  if (has(m, "keeps sending me back")) return "net.redirect-loop";
  if (has(m, "which a redirect may not do") || has(m, "blocked redirect")) return "net.redirect-scheme";
  if (has(m, "my proxy") && (has(m, "look up") || has(m, "reach"))) return "proxy.connect";
  if (has(m, "could not look up") || has(m, "could not resolve")) return "dns.not-found";
  if (has(m, "could not reach") || has(m, "did not accept a connection") || has(m, "could not connect")) return "net.connect";
  if (has(m, "time limit") || has(m, "timed out") || has(m, "took longer") || has(m, "did not answer in time")) return "net.timeout";
  if (has(m, "was cancelled")) return "net.cancelled";
  if (has(m, "could not decode") || has(m, "checksum") || has(m, "content encoding")) return "net.decode";
  if (has(m, "larger than i will")) return "net.too-large";
  if (has(m, "redirected more times") || has(m, "too many redirects")) return "net.too-many-redirects";
  if (has(m, "certificate") && has(m, "revoked")) return "tls.cert-revoked";
  if (has(m, "certificate") && has(m, "expired")) return "tls.cert-expired";
  if (has(m, "certificate") && (has(m, "does not chain") || has(m, "root i trust"))) return "tls.cert-untrusted";
  if (has(m, "certificate") && (has(m, "is not for") || has(m, "name") || has(m, "mismatch"))) return "tls.cert-name";
  if (has(m, "certificate") || has(m, "untrusted")) return "tls.cert-untrusted";
  if (has(m, "tls") || has(m, "secure connection") || has(m, "handshake")) return "tls.handshake";
  if (has(m, "did not send an http response") || has(m, "chunk") || has(m, "content-length") || has(m, "response head")) return "net.protocol";
  return {};
}

NetErrorInfo describe_net_error(const std::string &code_in, const std::string &message, const std::string &host) {
  std::string code = code_in.empty() ? classify_message(message) : code_in;
  NetErrorInfo info;
  for (const Row &row : kRows) {
    if (code != row.code) continue;
    info.code = row.code;
    info.stage = row.stage;
    info.stage_name = stage_name(row.stage);
    info.title = row.title;
    info.detail = with_host(row.detail, host) + " (Stage: " + info.stage_name + ".)";
    info.retryable = row.retryable;
    info.show_page = row.stage != NetStage::Cancelled;
    return info;
  }
  info.code = code.empty() ? "net.unknown" : code;
  info.stage = NetStage::Unknown;
  info.stage_name = stage_name(info.stage);
  info.title = "Something went wrong";
  info.detail = with_host("The request to %h failed, and I do not know at which step. (Stage: unknown.)", host);
  info.retryable = true;
  return info;
}

} // namespace pv
