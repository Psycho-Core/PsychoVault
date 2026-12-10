// PsychoVault original source. My TLS client. I drive the handshake myself, read
// the certificate the far side sent, and check both the chain and the name
// through the security provider the operating system maintains. A build without a
// provider refuses the connection rather than sending anything in the clear.
#include "Psycho_transport.hpp"
#include "Psycho_tls_policy.hpp"
#include <mutex>
#include "Psycho_net_errors.hpp"
#include <cstring>

#ifdef _WIN32
#define NOMINMAX
// The security headers are user-mode ones, and the socket header has to come before
// windows.h or winsock refuses the order.
#include <winsock2.h>
#define SECURITY_WIN32
#define SECURITY_WINDOWS
#include <windows.h>
#include <schannel.h>
#include <security.h>
#include <wincrypt.h>
#endif

namespace pv {

struct TlsStream::Impl {
  ~Impl() {
    close();
  }
  void close() {
#ifdef _WIN32
    if (context.dwLower || context.dwUpper)
      DeleteSecurityContext(&context);
    context = {};
    // The credentials handle is shared by every connection (see shared_credentials) and is never freed here.
    credentials = {};
#endif
    alive = false;
  }
  bool alive = false;
  std::string server_name;
  // The subject from the certificate, filled in once the handshake is verified.
  std::string subject;
  std::string alpn;         // the application protocol the server chose ("h2", "http/1.1"), or empty
  bool overridden = false;  // the person chose to go on past a certificate failure for this connection
  bool owns_credentials = false;
  Bytes incoming, plain;
#ifdef _WIN32
  CredHandle credentials{};
  CtxtHandle context{};
  SecPkgContext_StreamSizes sizes{};
#endif
};

TlsStream::TlsStream() : impl_(std::make_unique<Impl>()) {}
TlsStream::~TlsStream() = default;

bool TlsStream::peer_overridden() const { return impl_ && impl_->overridden; }

const std::string &TlsStream::peer_subject() const {
  static const std::string empty;
  return impl_ ? impl_->subject : empty;
}

#ifdef _WIN32
namespace {
std::wstring widen(const std::string &text) {
  if (text.empty())
    return {};
  int size = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), int(text.size()), nullptr, 0);
  std::wstring out(size_t(size), 0);
  MultiByteToWideChar(CP_UTF8, 0, text.c_str(), int(text.size()), out.data(), size);
  return out;
}
std::string status_text(const char *where, long status) {
  char buffer[24];
  std::snprintf(buffer, sizeof buffer, "%08lx", static_cast<unsigned long>(status));
  return std::string(where) + " (0x" + buffer + ")";
}

// I check the name and the chain against the roots Windows trusts and say what I found: a verdict and the
// sentence that goes with it. A chain I could not build is a refusal, never a warning. The caller decides what a
// verdict means (see tls_decide), so this function never accepts something it did not find sound.
CertVerdict assess_certificate(PCCERT_CONTEXT leaf, const std::string &server_name, std::string &message) {
  if (!leaf) {
    message = "the far side presented no certificate, so I stopped";
    return CertVerdict::Other;
  }
  CERT_CHAIN_PARA params{};
  params.cbSize = sizeof params;
  PCCERT_CHAIN_CONTEXT chain = nullptr;
  // Revocation is answered from what Windows already has (CERT_CHAIN_REVOCATION_CHECK_CACHE_ONLY), never by
  // fetching a CRL or OCSP answer: an online check would tell a certificate authority about every site I visit
  // and can stall a page for ten seconds or more. A certificate Windows already knows is revoked is refused.
  if (!CertGetCertificateChain(nullptr, leaf, nullptr, leaf->hCertStore, &params,
                               CERT_CHAIN_CACHE_END_CERT | CERT_CHAIN_REVOCATION_CHECK_CHAIN_EXCLUDE_ROOT |
                                   CERT_CHAIN_REVOCATION_CHECK_CACHE_ONLY | CERT_CHAIN_CACHE_ONLY_URL_RETRIEVAL,
                               nullptr, &chain) ||
      !chain) {
    message = "I could not build a certificate chain for this server, so I stopped";
    return CertVerdict::Other;
  }
  const DWORD status = chain->TrustStatus.dwErrorStatus;
  CertVerdict verdict = CertVerdict::Accept;
  if (status & CERT_TRUST_IS_REVOKED) {
    message = "the certificate this server sent is revoked, so I stopped";
    verdict = CertVerdict::Revoked;
  } else if (status & CERT_TRUST_IS_NOT_TIME_VALID) {
    message = "the certificate this server sent has expired or is not valid yet, so I stopped";
    verdict = CertVerdict::Expired;
  } else if ((status & CERT_TRUST_IS_UNTRUSTED_ROOT) || (status & CERT_TRUST_IS_PARTIAL_CHAIN) ||
             (status & CERT_TRUST_IS_NOT_SIGNATURE_VALID)) {
    message = "the certificate this server sent does not chain to a root I trust, so I stopped";
    verdict = CertVerdict::Untrusted;
  }
  if (verdict != CertVerdict::Accept) {
    CertFreeCertificateChain(chain);
    return verdict;
  }
  auto wide_name = widen(server_name);
  SSL_EXTRA_CERT_CHAIN_POLICY_PARA extra{};
  extra.cbSize = sizeof extra;
  extra.pwszServerName = const_cast<wchar_t *>(wide_name.c_str());
  CERT_CHAIN_POLICY_PARA policy{};
  policy.cbSize = sizeof policy;
  policy.pvExtraPolicyPara = &extra;
  CERT_CHAIN_POLICY_STATUS policy_status{};
  policy_status.cbSize = sizeof policy_status;
  const BOOL ran = CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain, &policy, &policy_status);
  CertFreeCertificateChain(chain);
  if (!ran) {
    message = status_text("Windows could not check this certificate", long(GetLastError()));
    return CertVerdict::Other;
  }
  // Each Windows answer has its own meaning. "No revocation information available" is not a verdict on the
  // certificate (browsers soft-fail it too, and I deliberately do no live lookups), so it passes; everything else
  // that is not success is named for what it is rather than blamed on the name.
  verdict = certificate_verdict(static_cast<unsigned long>(policy_status.dwError));
  switch (verdict) {
    case CertVerdict::Accept: break;
    case CertVerdict::WrongName: message = "the certificate this server sent is not for " + server_name + ", so I stopped"; break;
    case CertVerdict::Expired: message = "the certificate this server sent has expired or is not valid yet, so I stopped"; break;
    case CertVerdict::Revoked: message = "the certificate this server sent is revoked, so I stopped"; break;
    case CertVerdict::Untrusted: message = "the certificate this server sent does not chain to a root I trust, so I stopped"; break;
    case CertVerdict::Other:
      message = status_text("the certificate this server sent failed Windows's web-server check, so I stopped", long(policy_status.dwError));
      break;
  }
  return verdict;
}

std::string hex_of_bytes(const uint8_t *data, size_t size) {
  static const char digits[] = "0123456789abcdef";
  std::string out;
  for (size_t i = 0; i < size; ++i) { out.push_back(digits[data[i] >> 4]); out.push_back(digits[data[i] & 15]); }
  return out;
}

std::string iso_date(const FILETIME &ft) {
  SYSTEMTIME st{};
  if (!FileTimeToSystemTime(&ft, &st)) return {};
  char text[32];
  std::snprintf(text, sizeof text, "%04u-%02u-%02u", unsigned(st.wYear), unsigned(st.wMonth), unsigned(st.wDay));
  return text;
}

std::string name_of(PCCERT_CONTEXT cert, DWORD flags) {
  char text[256] = {0};
  return CertGetNameStringA(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, flags, nullptr, text, sizeof text) > 1 ? std::string(text) : std::string();
}

// One credentials handle for every connection: Schannel keeps its session cache with it, so a second connection to
// the same server can resume the first one's session instead of repeating the full handshake.
bool shared_credentials(CredHandle &out, std::string &error) {
  static std::mutex mutex;
  static CredHandle handle{};
  static bool ready = false;
  std::lock_guard<std::mutex> lock(mutex);
  if (!ready) {
    SCHANNEL_CRED credential{};
    credential.dwVersion = SCHANNEL_CRED_VERSION;
    // A floor of TLS 1.2: SSL 3.0, TLS 1.0 and 1.1 are never offered, whatever the system's own default allows.
#ifdef SP_PROT_TLS1_3_CLIENT
    credential.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT | SP_PROT_TLS1_3_CLIENT;
#else
    credential.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
#endif
    credential.dwFlags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS;
    credential.dwMinimumCipherStrength = 128;
    TimeStamp expiry{};
    if (AcquireCredentialsHandleW(nullptr, const_cast<wchar_t *>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND, nullptr,
                                  &credential, nullptr, nullptr, &handle, &expiry) != SEC_E_OK) {
      error = status_text("I could not set up TLS", long(GetLastError()));
      return false;
    }
    ready = true;
  }
  out = handle;
  return true;
}
} // namespace

std::unique_ptr<TlsStream> TlsStream::open(Stream &underneath, const std::string &server_name,
                                           std::string &error, int timeout_ms, bool offer_h2) {
  const ULONGLONG handshake_deadline = GetTickCount64() + ULONGLONG((std::max)(1, timeout_ms));
  auto stream = std::unique_ptr<TlsStream>(new TlsStream());
  auto &impl = *stream->impl_;
  impl.server_name = server_name;
  stream->under_ = &underneath;
  TimeStamp expiry{};
  if (!shared_credentials(impl.credentials, error)) return nullptr;
  impl.owns_credentials = false;
  auto wide_name = widen(server_name);
  DWORD request_flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                        ISC_REQ_EXTENDED_ERROR | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM |
                        ISC_REQ_MANUAL_CRED_VALIDATION;
  bool first = true;
  // ALPN (RFC 7301) as Schannel takes it: a SEC_APPLICATION_PROTOCOLS block, passed on the first call only.
  // Layout: ULONG ProtocolListsSize; { ULONG ProtoNegoExt = ALPN(2); USHORT ProtocolListSize; list bytes }.
  std::vector<uint8_t> alpn_block;
  if (offer_h2) {
    static const uint8_t kList[] = {2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
    const uint32_t ext = SecApplicationProtocolNegotiationExt_ALPN;
    const uint16_t list_size = sizeof kList;
    const uint32_t lists_size = uint32_t(sizeof ext + sizeof list_size + list_size);
    alpn_block.resize(sizeof lists_size + lists_size);
    uint8_t *w = alpn_block.data();
    std::memcpy(w, &lists_size, sizeof lists_size); w += sizeof lists_size;
    std::memcpy(w, &ext, sizeof ext); w += sizeof ext;
    std::memcpy(w, &list_size, sizeof list_size); w += sizeof list_size;
    std::memcpy(w, kList, sizeof kList);
  }
  for (int round = 0; round < 64; ++round) {
    SecBuffer out_buffer{};
    out_buffer.BufferType = SECBUFFER_TOKEN;
    SecBufferDesc out_desc{SECBUFFER_VERSION, 1, &out_buffer};
    // Two input buffers: the bytes I have for the provider, and an empty one it fills with SECBUFFER_EXTRA when
    // it used only part of them (the rest belongs to the next step, or to the first application record).
    SecBuffer in_buffers[2]{};
    SecBufferDesc in_desc{SECBUFFER_VERSION, 2, in_buffers};
    const bool have_input = !first && !impl.incoming.empty();
    if (have_input) {
      in_buffers[0].BufferType = SECBUFFER_TOKEN;
      in_buffers[0].pvBuffer = impl.incoming.data();
      in_buffers[0].cbBuffer = DWORD(impl.incoming.size());
      in_buffers[1].BufferType = SECBUFFER_EMPTY;
    }
    DWORD attributes = 0;
    SecBuffer alpn_buffer{};
    SecBufferDesc alpn_desc{SECBUFFER_VERSION, 1, &alpn_buffer};
    const bool offer_now = first && !alpn_block.empty();
    if (offer_now) {
      alpn_buffer.BufferType = SECBUFFER_APPLICATION_PROTOCOLS;
      alpn_buffer.pvBuffer = alpn_block.data();
      alpn_buffer.cbBuffer = DWORD(alpn_block.size());
    }
    SECURITY_STATUS status =
        InitializeSecurityContextW(&impl.credentials, first ? nullptr : &impl.context,
                                   const_cast<wchar_t *>(wide_name.c_str()), request_flags, 0, 0,
                                   have_input ? &in_desc : (offer_now ? &alpn_desc : nullptr), 0,
                                   &impl.context, &out_desc, &attributes, &expiry);
    first = false;
    if (out_buffer.cbBuffer > 0 && out_buffer.pvBuffer) {
      bool sent = underneath.write_all(static_cast<const uint8_t *>(out_buffer.pvBuffer),
                                       out_buffer.cbBuffer, error);
      FreeContextBuffer(out_buffer.pvBuffer);
      if (!sent)
        return nullptr;
    }
    auto read_more = [&]() {
      // Each wait is at most a second and the handshake's own deadline is checked between waits, so a server
      // that dribbles bytes cannot stretch the handshake past the request's time limit.
      for (;;) {
        const ULONGLONG now = GetTickCount64();
        if (now >= handshake_deadline) {
          error = kReadTimedOut;
          return false;
        }
        underneath.set_read_timeout(int((std::min<ULONGLONG>)(1000, handshake_deadline - now)));
        uint8_t chunk[16384];
        size_t got = 0;
        error.clear();
        if (underneath.read_some(chunk, sizeof chunk, got, error) && got > 0) {
          impl.incoming.insert(impl.incoming.end(), chunk, chunk + got);
          return true;
        }
        if (error == kReadTimedOut) continue;   // nothing yet; the loop checks the deadline
        if (error.empty())
          error = "the server closed during the TLS handshake";
        return false;
      }
    };
    if (status == SEC_E_INCOMPLETE_MESSAGE) {
      // The server's message is split across reads. What I hold is the start of it, so it stays, and the next
      // read is appended to it; throwing it away would hand the provider garbage (0x80090308).
      if (!read_more())
        return nullptr;
      continue;
    }
    if (status != SEC_E_OK && status != SEC_I_CONTINUE_NEEDED) {
      error = status_text(("the TLS handshake with " + server_name + " failed").c_str(), long(status));
      return nullptr;
    }
    // Whatever the provider did not use is kept for the next step.
    Bytes extra;
    if (have_input && in_buffers[1].BufferType == SECBUFFER_EXTRA && in_buffers[1].cbBuffer > 0 &&
        in_buffers[1].cbBuffer <= impl.incoming.size())
      extra.assign(impl.incoming.end() - std::ptrdiff_t(in_buffers[1].cbBuffer), impl.incoming.end());
    impl.incoming = std::move(extra);
    if (status == SEC_E_OK)
      break;
    if (impl.incoming.empty() && !read_more())
      return nullptr;
  }
  if (!impl.context.dwLower && !impl.context.dwUpper) {
    error = "the TLS handshake with " + server_name + " did not finish";
    return nullptr;
  }
  if (offer_h2) {
    SecPkgContext_ApplicationProtocol chosen{};
    if (QueryContextAttributesW(&impl.context, SECPKG_ATTR_APPLICATION_PROTOCOL, &chosen) == SEC_E_OK &&
        chosen.ProtoNegoStatus == SecApplicationProtocolNegotiationStatus_Success && chosen.ProtocolIdSize > 0 &&
        chosen.ProtocolIdSize <= sizeof chosen.ProtocolId)
      impl.alpn.assign(reinterpret_cast<const char *>(chosen.ProtocolId), chosen.ProtocolIdSize);
  }
  if (QueryContextAttributesW(&impl.context, SECPKG_ATTR_STREAM_SIZES, &impl.sizes) != SEC_E_OK) {
    error = "TLS is up but the provider gave me no stream sizes";
    return nullptr;
  }
  PCCERT_CONTEXT leaf = nullptr;
  if (QueryContextAttributesW(&impl.context, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &leaf) != SEC_E_OK ||
      !leaf) {
    error = "TLS is up but the server sent no certificate I can check";
    return nullptr;
  }
  std::string message;
  const CertVerdict verdict = assess_certificate(leaf, server_name, message);
  // The subject the certificate actually carries, which is what peer_subject means.
  char subject[512] = {0};
  if (CertGetNameStringA(leaf, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, subject,
                         sizeof subject) > 1)
    impl.subject = subject;
  if (verdict != CertVerdict::Accept) {
    TlsFailure failure;
    failure.host = server_name;
    failure.verdict = cert_verdict_name(verdict);
    failure.message = message;
    failure.subject = name_of(leaf, 0);
    failure.issuer = name_of(leaf, CERT_NAME_ISSUER_FLAG);
    failure.not_before = iso_date(leaf->pCertInfo->NotBefore);
    failure.not_after = iso_date(leaf->pCertInfo->NotAfter);
    const Bytes digest = sha256(Bytes(leaf->pbCertEncoded, leaf->pbCertEncoded + leaf->cbCertEncoded));
    failure.fingerprint = hex_of_bytes(digest.data(), digest.size());
    tls_record_failure(failure);
    // Only a certificate a person has explicitly allowed for this host and this kind of failure goes on.
    if (tls_decide(verdict, server_name, failure.fingerprint) == CertDecision::AcceptOverridden) {
      impl.overridden = true;
    } else {
      CertFreeCertificateContext(leaf);
      error = message;
      return nullptr;
    }
  }
  CertFreeCertificateContext(leaf);
  impl.alive = true;
  return stream;
}

bool TlsStream::write_all(const uint8_t *data, size_t size, std::string &error) {
  if (!impl_->alive || !under_) {
    error = "this TLS stream is closed";
    return false;
  }
  size_t at = 0;
  while (at < size) {
    size_t take = std::min(size - at, size_t(impl_->sizes.cbMaximumMessage));
    Bytes record(size_t(impl_->sizes.cbHeader) + take + size_t(impl_->sizes.cbTrailer));
    SecBuffer buffers[4]{};
    buffers[0].BufferType = SECBUFFER_STREAM_HEADER;
    buffers[0].pvBuffer = record.data();
    buffers[0].cbBuffer = impl_->sizes.cbHeader;
    buffers[1].BufferType = SECBUFFER_DATA;
    buffers[1].pvBuffer = record.data() + impl_->sizes.cbHeader;
    buffers[1].cbBuffer = DWORD(take);
    std::memcpy(buffers[1].pvBuffer, data + at, take);
    buffers[2].BufferType = SECBUFFER_STREAM_TRAILER;
    buffers[2].pvBuffer = record.data() + impl_->sizes.cbHeader + take;
    buffers[2].cbBuffer = impl_->sizes.cbTrailer;
    SecBufferDesc desc{SECBUFFER_VERSION, 4, buffers};
    if (EncryptMessage(&impl_->context, 0, &desc, 0) != SEC_E_OK) {
      error = "I could not encrypt a TLS record";
      return false;
    }
    size_t total =
        size_t(buffers[0].cbBuffer) + size_t(buffers[1].cbBuffer) + size_t(buffers[2].cbBuffer);
    if (!under_->write_all(record.data(), total, error))
      return false;
    at += take;
  }
  return true;
}

bool TlsStream::read_some(uint8_t *out, size_t capacity, size_t &got, std::string &error) {
  got = 0;
  auto &impl = *impl_;
  if (!impl.alive || !under_) {
    error = "this TLS stream is closed";
    return false;
  }
  // Whatever I already decrypted goes out first, so a record larger than the
  // caller's buffer is not lost.
  if (!impl.plain.empty()) {
    size_t take = std::min(capacity, impl.plain.size());
    std::memcpy(out, impl.plain.data(), take);
    impl.plain.erase(impl.plain.begin(), impl.plain.begin() + std::ptrdiff_t(take));
    got = take;
    return true;
  }
  for (int round = 0; round < 32; ++round) {
    if (impl.incoming.empty()) {
      uint8_t chunk[16384];
      size_t read = 0;
      if (!under_->read_some(chunk, sizeof chunk, read, error)) {
        if (error.empty())
          impl.alive = false;
        return false;
      }
      impl.incoming.assign(chunk, chunk + read);
    }
    SecBuffer buffers[4]{};
    buffers[0].BufferType = SECBUFFER_DATA;
    buffers[0].pvBuffer = impl.incoming.data();
    buffers[0].cbBuffer = DWORD(impl.incoming.size());
    buffers[1].BufferType = SECBUFFER_EMPTY;
    buffers[2].BufferType = SECBUFFER_EMPTY;
    buffers[3].BufferType = SECBUFFER_EMPTY;
    SecBufferDesc desc{SECBUFFER_VERSION, 4, buffers};
    SECURITY_STATUS status = DecryptMessage(&impl.context, &desc, 0, nullptr);
    if (status == SEC_I_CONTEXT_EXPIRED) {
      impl.alive = false;
      return false;
    }
    if (status == SEC_I_RENEGOTIATE) {
      error = "the server asked to renegotiate TLS, and I refuse that";
      return false;
    }
    if (status == SEC_E_INCOMPLETE_MESSAGE) {
      uint8_t chunk[16384];
      size_t read = 0;
      if (!under_->read_some(chunk, sizeof chunk, read, error))
        return false;
      impl.incoming.insert(impl.incoming.end(), chunk, chunk + read);
      continue;
    }
    if (status != SEC_E_OK) {
      error = "a TLS record from the server would not decrypt";
      return false;
    }
    Bytes extra;
    for (auto &buffer : buffers) {
      if (buffer.BufferType == SECBUFFER_DATA && buffer.cbBuffer > 0) {
        auto *from = static_cast<const uint8_t *>(buffer.pvBuffer);
        impl.plain.insert(impl.plain.end(), from, from + buffer.cbBuffer);
      } else if (buffer.BufferType == SECBUFFER_EXTRA && buffer.cbBuffer > 0) {
        auto *from = static_cast<const uint8_t *>(buffer.pvBuffer);
        extra.assign(from, from + buffer.cbBuffer);
      }
    }
    impl.incoming = std::move(extra);
    if (!impl.plain.empty()) {
      size_t take = std::min(capacity, impl.plain.size());
      std::memcpy(out, impl.plain.data(), take);
      impl.plain.erase(impl.plain.begin(), impl.plain.begin() + std::ptrdiff_t(take));
      got = take;
      return true;
    }
    if (impl.incoming.empty()) {
      // A control record carried nothing for the page. Reading again is the right
      // move; returning a successful zero-byte read would leave my HTTP framing
      // waiting for bytes that never arrive.
      continue;
    }
  }
  error = "the TLS stream did not give me a record I could read";
  return false;
}

bool TlsStream::alive() const {
  return impl_ && impl_->alive;
}

std::string TlsStream::negotiated_protocol() const {
  return impl_ ? impl_->alpn : std::string();
}

#else // not Windows

std::unique_ptr<TlsStream> TlsStream::open(Stream &, const std::string &server_name,
                                           std::string &error, int, bool) {
  error = "This build has no TLS provider, so I refuse " + server_name +
          " rather than send anything unencrypted";
  return nullptr;
}
bool TlsStream::write_all(const uint8_t *, size_t, std::string &error) {
  error = "no TLS provider in this build";
  return false;
}
bool TlsStream::read_some(uint8_t *, size_t, size_t &got, std::string &error) {
  got = 0;
  error = "no TLS provider in this build";
  return false;
}
bool TlsStream::alive() const {
  return false;
}
std::string TlsStream::negotiated_protocol() const {
  return std::string();
}
#endif
} // namespace pv
