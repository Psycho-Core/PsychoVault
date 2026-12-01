// PsychoVault original source. P4/S103: HTTP authentication. MD5 (RFC 1321) is written here because Digest
// needs it; SHA-256 is the engine's. Challenges are parsed as data (RFC 9110 auth-params), Basic and Digest
// (RFC 7616, qop=auth, MD5 and SHA-256) answers are built from them, and nothing here prompts or sends.
#pragma once
#include "../engine/Psycho_base.hpp"
#include <string>
#include <vector>

namespace pv {

std::string md5_hex(const std::string &input);
std::string sha256_hex(const std::string &input);

struct AuthChallenge {
  std::string scheme;  // lower-case: "basic", "digest", "bearer", ...
  std::vector<std::pair<std::string, std::string>> params;  // names lower-case, quoted values unquoted
  std::string param(const std::string &name) const;
};

// Parses every challenge in one or more WWW-Authenticate / Proxy-Authenticate header values. Handles quoted
// strings with commas and escaped quotes, several challenges in one field, and token68 forms. Garbage yields
// fewer challenges, never an exception.
std::vector<AuthChallenge> parse_challenges(const std::vector<std::string> &header_values);

// The strongest challenge I can answer: Digest with SHA-256, then Digest with MD5, then Basic. Empty scheme
// when none is usable (for example only Negotiate or Bearer).
AuthChallenge choose_challenge(const std::vector<AuthChallenge> &challenges);

std::string basic_authorization(const std::string &user, const std::string &pass);

struct DigestState {
  unsigned nonce_count = 0;  // for this nonce; the next response uses nonce_count + 1
};
// Builds the `Authorization: Digest ...` value for a request, or returns false with `error`. `cnonce` is
// supplied by the caller (random in production, fixed in tests). Only qop=auth and the RFC 2069 no-qop form
// are answered; auth-int is refused rather than guessed.
bool digest_authorization(const AuthChallenge &challenge, const std::string &user, const std::string &pass,
                          const std::string &method, const std::string &uri, const std::string &cnonce,
                          DigestState &state, std::string &out, std::string &error);

} // namespace pv
