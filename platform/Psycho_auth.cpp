// PsychoVault original source. See Psycho_auth.hpp.
#include "Psycho_auth.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>

namespace pv {
namespace {

std::string lowered(std::string s) {
  for (char &c : s) c = char(std::tolower((unsigned char)c));
  return s;
}

uint32_t rotl(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

std::string hex_of(const uint8_t *data, size_t size) {
  static const char digits[] = "0123456789abcdef";
  std::string out;
  for (size_t i = 0; i < size; ++i) {
    out.push_back(digits[data[i] >> 4]);
    out.push_back(digits[data[i] & 15]);
  }
  return out;
}

} // namespace

std::string md5_hex(const std::string &input) {
  static const uint32_t K[64] = {
      0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
      0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
      0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
      0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
      0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
      0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
      0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
      0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
  static const int S[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                            5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                            4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                            6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
  uint32_t a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe, d0 = 0x10325476;
  std::string message = input;
  const uint64_t bits = uint64_t(input.size()) * 8;
  message.push_back(char(0x80));
  while (message.size() % 64 != 56) message.push_back(0);
  for (int i = 0; i < 8; ++i) message.push_back(char((bits >> (8 * i)) & 0xff));
  for (size_t chunk = 0; chunk < message.size(); chunk += 64) {
    uint32_t M[16];
    for (int i = 0; i < 16; ++i) {
      const auto *p = reinterpret_cast<const uint8_t *>(message.data()) + chunk + size_t(i) * 4;
      M[i] = uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
    }
    uint32_t A = a0, B = b0, C = c0, D = d0;
    for (int i = 0; i < 64; ++i) {
      uint32_t F;
      int g;
      if (i < 16) { F = (B & C) | (~B & D); g = i; }
      else if (i < 32) { F = (D & B) | (~D & C); g = (5 * i + 1) % 16; }
      else if (i < 48) { F = B ^ C ^ D; g = (3 * i + 5) % 16; }
      else { F = C ^ (B | ~D); g = (7 * i) % 16; }
      F = F + A + K[i] + M[g];
      A = D; D = C; C = B;
      B = B + rotl(F, S[i]);
    }
    a0 += A; b0 += B; c0 += C; d0 += D;
  }
  uint8_t digest[16];
  const uint32_t words[4] = {a0, b0, c0, d0};
  for (int w = 0; w < 4; ++w)
    for (int i = 0; i < 4; ++i) digest[w * 4 + i] = uint8_t((words[w] >> (8 * i)) & 0xff);
  return hex_of(digest, 16);
}

std::string sha256_hex(const std::string &input) {
  const Bytes digest = sha256(Bytes(input.begin(), input.end()));
  return hex_of(digest.data(), digest.size());
}

std::string AuthChallenge::param(const std::string &name) const {
  for (const auto &entry : params)
    if (entry.first == name) return entry.second;
  return {};
}

std::vector<AuthChallenge> parse_challenges(const std::vector<std::string> &header_values) {
  std::vector<AuthChallenge> out;
  auto is_token_char = [](unsigned char c) { return std::isalnum(c) || std::string("!#$%&'*+-.^_`|~").find(char(c)) != std::string::npos; };
  for (const std::string &value : header_values) {
    size_t i = 0;
    auto skip_space = [&] { while (i < value.size() && (value[i] == ' ' || value[i] == '\t')) ++i; };
    AuthChallenge *current = nullptr;
    while (i < value.size()) {
      skip_space();
      while (i < value.size() && value[i] == ',') { ++i; skip_space(); }
      if (i >= value.size()) break;
      // A token, then either "=" (a parameter of the current challenge) or more text (a new scheme).
      const size_t start = i;
      while (i < value.size() && is_token_char((unsigned char)value[i])) ++i;
      if (i == start) { ++i; continue; }  // junk byte
      std::string token = value.substr(start, i - start);
      size_t after = i;
      while (after < value.size() && (value[after] == ' ' || value[after] == '\t')) ++after;
      if (after < value.size() && value[after] == '=' && (after + 1 >= value.size() || value[after + 1] != '=')) {
        // name=value
        i = after + 1;
        skip_space();
        std::string text;
        if (i < value.size() && value[i] == '"') {
          ++i;
          while (i < value.size() && value[i] != '"') {
            if (value[i] == '\\' && i + 1 < value.size()) ++i;
            text.push_back(value[i++]);
          }
          if (i < value.size()) ++i;
        } else {
          const size_t v = i;
          while (i < value.size() && value[i] != ',' && value[i] != ' ' && value[i] != '\t') ++i;
          text = value.substr(v, i - v);
        }
        if (current) current->params.emplace_back(lowered(token), text);
        continue;
      }
      // A new scheme name; a token68 (base64-ish) may follow, which I keep under the name "token68".
      out.push_back({});
      current = &out.back();
      current->scheme = lowered(token);
      skip_space();
      if (i < value.size() && value[i] != ',') {
        size_t probe = i;
        while (probe < value.size() && is_token_char((unsigned char)value[probe])) ++probe;
        size_t eq = probe;
        while (eq < value.size() && value[eq] == '=') ++eq;
        size_t next = eq;
        while (next < value.size() && (value[next] == ' ' || value[next] == '\t')) ++next;
        const bool is_param = eq == probe + 1 && probe > i && eq - probe == 1 && !(eq < value.size() && value[eq] == '=');
        if (!is_param && probe > i && (next >= value.size() || value[next] == ',')) {
          current->params.emplace_back("token68", value.substr(i, eq - i));
          i = eq;
        }
      }
    }
  }
  return out;
}

AuthChallenge choose_challenge(const std::vector<AuthChallenge> &challenges) {
  const AuthChallenge *best = nullptr;
  int best_rank = 0;
  for (const auto &challenge : challenges) {
    int rank = 0;
    if (challenge.scheme == "digest") {
      std::string algorithm = lowered(challenge.param("algorithm"));
      if (algorithm.empty() || algorithm == "md5") rank = 2;
      else if (algorithm == "sha-256") rank = 3;
    } else if (challenge.scheme == "basic") {
      rank = 1;
    }
    if (rank > best_rank) { best_rank = rank; best = &challenge; }
  }
  return best ? *best : AuthChallenge{};
}

std::string basic_authorization(const std::string &user, const std::string &pass) {
  const std::string pair = user + ":" + pass;
  return "Basic " + base64_encode(Bytes(pair.begin(), pair.end()));
}

bool digest_authorization(const AuthChallenge &challenge, const std::string &user, const std::string &pass,
                          const std::string &method, const std::string &uri, const std::string &cnonce,
                          DigestState &state, std::string &out, std::string &error) {
  const std::string realm = challenge.param("realm"), nonce = challenge.param("nonce");
  if (nonce.empty()) { error = "the digest challenge has no nonce"; return false; }
  std::string algorithm = lowered(challenge.param("algorithm"));
  if (algorithm.empty()) algorithm = "md5";
  if (algorithm != "md5" && algorithm != "sha-256") { error = "the digest algorithm " + algorithm + " is not one I answer"; return false; }
  const bool sha = algorithm == "sha-256";
  auto hash = [&](const std::string &text) { return sha ? sha256_hex(text) : md5_hex(text); };
  // qop is a list; I answer "auth" and refuse a challenge that offers only auth-int.
  std::string qop;
  {
    std::string offered = lowered(challenge.param("qop"));
    if (!offered.empty()) {
      bool has_auth = false;
      size_t at = 0;
      while (at <= offered.size()) {
        size_t comma = offered.find(',', at);
        if (comma == std::string::npos) comma = offered.size();
        std::string one = offered.substr(at, comma - at);
        one.erase(std::remove_if(one.begin(), one.end(), [](char c) { return c == ' '; }), one.end());
        if (one == "auth") has_auth = true;
        at = comma + 1;
      }
      if (!has_auth) { error = "the server only offers qop=auth-int, which I do not answer"; return false; }
      qop = "auth";
    }
  }
  if (user.find('"') != std::string::npos || user.find('\\') != std::string::npos) { error = "that user name cannot be sent in a digest header"; return false; }
  const unsigned nc = state.nonce_count + 1;
  char nc_text[16];
  std::snprintf(nc_text, sizeof nc_text, "%08x", nc);
  const std::string ha1 = hash(user + ":" + realm + ":" + pass);
  const std::string ha2 = hash(method + ":" + uri);
  const std::string response = qop.empty() ? hash(ha1 + ":" + nonce + ":" + ha2)
                                           : hash(ha1 + ":" + nonce + ":" + nc_text + ":" + cnonce + ":" + qop + ":" + ha2);
  auto quoted = [](const std::string &v) {
    std::string q = "\"";
    for (char c : v) { if (c == '"' || c == '\\') q.push_back('\\'); q.push_back(c); }
    return q + "\"";
  };
  out = "Digest username=" + quoted(user) + ", realm=" + quoted(realm) + ", nonce=" + quoted(nonce) +
        ", uri=" + quoted(uri) + ", algorithm=" + std::string(sha ? "SHA-256" : "MD5");
  if (!qop.empty()) out += ", qop=" + qop + ", nc=" + nc_text + ", cnonce=" + quoted(cnonce);
  out += ", response=" + quoted(response);
  if (!challenge.param("opaque").empty()) out += ", opaque=" + quoted(challenge.param("opaque"));
  state.nonce_count = nc;
  return true;
}

} // namespace pv
