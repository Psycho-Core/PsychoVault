// PsychoVault original source. P4/S103: following redirects and answering authentication challenges on top
// of one HttpClient exchange. The policy is data and the credential prompt is a seam, so every rule here is
// tested with scripted servers and a fake prompt.
#pragma once
#include "Psycho_auth.hpp"
#include "Psycho_http_client.hpp"
#include <functional>
#include <string>
#include <vector>

namespace pv {

struct AuthPrompt {
  std::string scheme, realm, host;
  int port = 0;
  bool secure = false;  // the connection is https
  bool retry = false;   // credentials were sent before and refused
};

struct FollowOptions {
  int max_redirects = 20;
  // How many times one URL may be requested with the same method before it counts as a loop.
  int max_repeats = 2;
  // Headers that never travel to another origin. Authorization, Cookie and Proxy-Authorization always count.
  std::vector<std::string> sensitive_headers;
  // Asked once per challenge; return false to leave the 401 as the answer.
  std::function<bool(const AuthPrompt &, std::string &user, std::string &pass)> credentials = {};
  std::function<std::string()> cnonce = {};
  // Basic sends the password in the clear. Over http that needs an explicit yes.
  bool allow_basic_over_http = false;
};

struct FollowResult {
  FetchResult last;
  std::string final_url;
  std::vector<std::string> chain;  // every URL requested, in order
  int redirects = 0;
  bool downgraded = false;         // a hop went from https to http
  bool authenticated = false;      // credentials were sent and accepted
  bool credentials_rejected = false;
  std::string error_code, error;   // net.too-many-redirects, net.redirect-loop, net.redirect-scheme, net.auth-insecure, or the client's
  bool ok() const { return error_code.empty() && last.ok; }
};

// The request's URL is scheme, host, port and path (with the query).
FollowResult follow(HttpClient &client, const FetchRequest &start, const FollowOptions &options);

} // namespace pv
