// PsychoVault original source. My sockets, my SOCKS5 client, my CONNECT request
// and my HTTP framing. Nothing here resolves a hostname locally when a proxy is
// meant to do it, and nothing here quietly connects direct when a tunnel fails.
#include "Psycho_transport.hpp"
#include <atomic>
#include "../engine/Psycho_encoding.hpp"
#include <ctime>

#ifdef _WIN32
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace pv {
namespace {
#ifdef _WIN32
bool ensure_winsock() {
  static bool started = false;
  static bool ok = false;
  if (!started) {
    started = true;
    WSADATA data{};
    ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }
  return ok;
}
void close_handle(intptr_t fd) {
  if (fd >= 0)
    closesocket(SOCKET(fd));
}
int last_socket_error() {
  return WSAGetLastError();
}
#else
void close_handle(intptr_t fd) {
  if (fd >= 0)
    ::close(int(fd));
}
int last_socket_error() {
  return errno;
}
#endif

// True when the connection completed, false when it failed or ran out of time. The
// socket is put back into blocking mode either way.
bool connect_with_timeout(intptr_t fd, const addrinfo *at, int timeout_ms) {
#ifdef _WIN32
  u_long nonblocking = 1;
  if (ioctlsocket(SOCKET(fd), FIONBIO, &nonblocking) != 0)
    return false;
  bool done = false;
  if (connect(SOCKET(fd), at->ai_addr, int(at->ai_addrlen)) == 0) {
    done = true;
  } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
    // On Windows a connect that fails (a refused port, an unreachable address) is reported in the EXCEPT set,
    // not the write set, so waiting on the write set alone means waiting out the whole timeout for a refusal.
    fd_set writable, failed;
    FD_ZERO(&writable);
    FD_ZERO(&failed);
    FD_SET(SOCKET(fd), &writable);
    FD_SET(SOCKET(fd), &failed);
    timeval limit{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    if (select(0, nullptr, &writable, &failed, &limit) > 0 && !FD_ISSET(SOCKET(fd), &failed)) {
      int so_error = 0;
      int size = sizeof so_error;
      getsockopt(SOCKET(fd), SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&so_error), &size);
      done = so_error == 0;
    }
  }
  u_long blocking = 0;
  ioctlsocket(SOCKET(fd), FIONBIO, &blocking);
  return done;
#else
  int flags = fcntl(int(fd), F_GETFL, 0);
  if (flags < 0 || fcntl(int(fd), F_SETFL, flags | O_NONBLOCK) < 0)
    return false;
  bool done = false;
  if (connect(int(fd), at->ai_addr, at->ai_addrlen) == 0) {
    done = true;
  } else if (errno == EINPROGRESS) {
    pollfd waiting{int(fd), POLLOUT, 0};
    if (poll(&waiting, 1, timeout_ms) == 1) {
      int so_error = 0;
      socklen_t size = sizeof so_error;
      getsockopt(int(fd), SOL_SOCKET, SO_ERROR, &so_error, &size);
      done = so_error == 0;
    }
  }
  fcntl(int(fd), F_SETFL, flags);
  return done;
#endif
}

} // namespace

namespace {
std::atomic<const char *> g_stage{"idle"};
} // namespace
void net_stage(const char *stage) { g_stage.store(stage); }
const char *net_stage() { return g_stage.load(); }

void Socket::set_read_timeout(int milliseconds) {
  if (fd_ < 0) return;
  milliseconds = (std::max)(1, milliseconds);
#ifdef _WIN32
  DWORD limit = DWORD(milliseconds);
  setsockopt(SOCKET(fd_), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&limit), sizeof limit);
#else
  timeval tv{milliseconds / 1000, (milliseconds % 1000) * 1000};
  setsockopt(int(fd_), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
#endif
}

Socket::~Socket() {
  close();
}

bool Socket::open() const {
  return fd_ >= 0;
}

intptr_t Socket::handle() const {
  return fd_;
}

void Socket::close() {
  if (fd_ >= 0) {
    close_handle(fd_);
    fd_ = -1;
  }
}

bool Socket::connect_to(const std::string &host, int port, int timeout_ms, std::string &error, const char *role) {
#ifdef _WIN32
  if (!ensure_winsock()) {
    error = "WinSock would not start";
    return false;
  }
#endif
  close();
  // A proxy is normally named, and a browser has to be able to reach it, so this
  // is the one place a name is resolved: the address of the proxy itself. The
  // target of the tunnel is never resolved here.
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo *list = nullptr;
  auto service = std::to_string(port);
  if (getaddrinfo(host.c_str(), service.c_str(), &hints, &list) != 0 || !list) {
    error = std::string("I could not look up ") + role + " " + host;
    return false;
  }
  intptr_t fd = -1;
  for (addrinfo *at = list; at; at = at->ai_next) {
    fd = intptr_t(socket(at->ai_family, at->ai_socktype, at->ai_protocol));
    if (fd < 0)
      continue;
#ifdef _WIN32
    DWORD limit = DWORD(std::max(1, timeout_ms));
    setsockopt(SOCKET(fd), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&limit),
               sizeof limit);
    setsockopt(SOCKET(fd), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&limit),
               sizeof limit);
    if (connect_with_timeout(fd, at, timeout_ms))
      break;
#else
    timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    setsockopt(int(fd), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(int(fd), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (connect_with_timeout(fd, at, timeout_ms))
      break;
#endif
    close_handle(fd);
    fd = -1;
  }
  freeaddrinfo(list);
  if (fd < 0) {
    error = std::string("I could not reach ") + role + " at " + host + ":" + service + " (error " +
            std::to_string(last_socket_error()) + ")";
    return false;
  }
  fd_ = fd;
  return true;
}

bool Socket::write_all(const uint8_t *data, size_t size, std::string &error) {
  if (fd_ < 0) {
    error = "this socket is not open";
    return false;
  }
  size_t sent = 0;
  while (sent < size) {
#ifdef _WIN32
    int n = send(SOCKET(fd_), reinterpret_cast<const char *>(data + sent), int(size - sent), 0);
#else
    ssize_t n = ::send(int(fd_), data + sent, size - sent, 0);
#endif
    if (n <= 0) {
      error = "the write to my proxy failed";
      return false;
    }
    sent += size_t(n);
  }
  return true;
}

bool Socket::read_some(uint8_t *out, size_t capacity, size_t &got, std::string &error) {
  got = 0;
  if (fd_ < 0) {
    error = "this socket is not open";
    return false;
  }
#ifdef _WIN32
  int n = recv(SOCKET(fd_), reinterpret_cast<char *>(out), int(capacity), 0);
#else
  ssize_t n = ::recv(int(fd_), out, capacity, 0);
#endif
  if (n < 0) {
#ifdef _WIN32
    int code = WSAGetLastError();
    error = code == WSAETIMEDOUT || code == WSAEWOULDBLOCK
                ? kReadTimedOut
                : "the read from the connection failed (error " + std::to_string(code) + ")";
#else
    error = errno == EAGAIN || errno == EWOULDBLOCK
                ? kReadTimedOut
                : "the read from the connection failed (error " + std::to_string(errno) + ")";
#endif
    return false;
  }
  got = size_t(n);
  return n > 0;
}

// ---- SOCKS5 --------------------------------------------------------------
namespace {
bool send_all(Stream &stream, const Bytes &bytes, std::string &error) {
  return stream.write_all(bytes.data(), bytes.size(), error);
}
bool read_exact(Stream &stream, uint8_t *out, size_t size, std::string &error) {
  size_t done = 0;
  while (done < size) {
    size_t got = 0;
    if (!stream.read_some(out + done, size - done, got, error)) {
      if (error.empty())
        error = "my proxy closed the connection part way through a handshake";
      return false;
    }
    done += got;
  }
  return true;
}
} // namespace

bool socks5_connect(Stream &stream, const TunnelTarget &target, const std::string &user,
                    const std::string &pass, bool has_auth, std::string &error) {
  Bytes greeting{5, uint8_t(has_auth ? 2 : 1)};
  greeting.push_back(0); // no authentication
  if (has_auth)
    greeting.push_back(2); // username and password
  if (!send_all(stream, greeting, error))
    return false;
  uint8_t reply[2] = {0, 0};
  if (!read_exact(stream, reply, 2, error))
    return false;
  if (reply[0] != 5) {
    error = "that proxy did not answer as SOCKS5";
    return false;
  }
  if (reply[1] == 0xff) {
    error = "my proxy refused every authentication method I offered";
    return false;
  }
  if (reply[1] == 2) {
    if (!has_auth) {
      error = "my proxy wants a username and password I do not have";
      return false;
    }
    if (user.size() > 255 || pass.size() > 255) {
      error = "that proxy username or password is longer than SOCKS5 allows";
      return false;
    }
    Bytes auth{1, uint8_t(user.size())};
    auth.insert(auth.end(), user.begin(), user.end());
    auth.push_back(uint8_t(pass.size()));
    auth.insert(auth.end(), pass.begin(), pass.end());
    if (!send_all(stream, auth, error))
      return false;
    uint8_t status[2] = {0, 0};
    if (!read_exact(stream, status, 2, error))
      return false;
    if (status[1] != 0) {
      error = "my proxy rejected the username and password";
      return false;
    }
  } else if (reply[1] != 0) {
    error = "my proxy asked for an authentication method I do not implement";
    return false;
  }
  // The request carries a name not an address whenever I was given a name, so the
  // proxy performs the lookup rather than my machine.
  Bytes request{5, 1, 0};
  in_addr v4{};
  in6_addr v6{};
  if (inet_pton(AF_INET, target.host.c_str(), &v4) == 1) {
    request.push_back(1);
    auto *raw = reinterpret_cast<const uint8_t *>(&v4);
    request.insert(request.end(), raw, raw + 4);
  } else if (inet_pton(AF_INET6, target.host.c_str(), &v6) == 1) {
    request.push_back(4);
    auto *raw = reinterpret_cast<const uint8_t *>(&v6);
    request.insert(request.end(), raw, raw + 16);
  } else {
    if (target.host.empty() || target.host.size() > 255) {
      error = "that hostname is not one SOCKS5 can carry";
      return false;
    }
    request.push_back(3);
    request.push_back(uint8_t(target.host.size()));
    request.insert(request.end(), target.host.begin(), target.host.end());
  }
  request.push_back(uint8_t((target.port >> 8) & 0xff));
  request.push_back(uint8_t(target.port & 0xff));
  if (!send_all(stream, request, error))
    return false;
  uint8_t head[4] = {0, 0, 0, 0};
  if (!read_exact(stream, head, 4, error))
    return false;
  if (head[0] != 5) {
    error = "that proxy did not answer as SOCKS5";
    return false;
  }
  if (head[1] != 0) {
    const char *why = "the proxy refused the connection";
    switch (head[1]) {
    case 2:
      why = "my proxy would not allow that address";
      break;
    case 3:
      why = "my proxy could not reach the network";
      break;
    case 4:
      why = "my proxy could not resolve that hostname, and my machine did not ask";
      break;
    case 5:
      why = "my proxy refused the connection";
      break;
    case 6:
      why = "that connection timed out at my proxy";
      break;
    case 7:
      why = "my proxy does not support that command";
      break;
    case 8:
      why = "my proxy does not allow that address type";
      break;
    }
    error = std::string(why) + " (SOCKS5 code " + std::to_string(int(head[1])) + ")";
    return false;
  }
  // The bound address is measured before the tunnel is treated as open.
  size_t skip = 0;
  if (head[3] == 1)
    skip = 4;
  else if (head[3] == 4)
    skip = 16;
  else if (head[3] == 3) {
    uint8_t length = 0;
    if (!read_exact(stream, &length, 1, error))
      return false;
    skip = length;
  } else {
    error = "my proxy answered with an address type I do not know";
    return false;
  }
  Bytes tail(skip + 2, 0);
  if (!read_exact(stream, tail.data(), tail.size(), error))
    return false;
  return true;
}

// ---- HTTP CONNECT --------------------------------------------------------
bool http_connect(Stream &stream, const TunnelTarget &target, const std::string &user,
                  const std::string &pass, bool has_auth, std::string &error) {
  // An IPv6 literal has to be bracketed in a request target or the colons inside it
  // read as the port separator.
  std::string authority = target.host.find(':') != std::string::npos &&
                                  target.host.front() != '['
                              ? "[" + target.host + "]:" + std::to_string(target.port)
                              : target.host + ":" + std::to_string(target.port);
  std::string request = "CONNECT " + authority + " HTTP/1.1\r\nHost: " + authority + "\r\n";
  if (has_auth && !user.empty()) {
    std::string raw = user + ":" + pass;
    Bytes bytes(raw.begin(), raw.end());
    request += "Proxy-Authorization: Basic " + base64_encode(bytes) + "\r\n";
  }
  request += "Proxy-Connection: keep-alive\r\n\r\n";
  if (!stream.write_all(reinterpret_cast<const uint8_t *>(request.data()), request.size(), error))
    return false;
  // I read the response head only; the tunnel starts straight after it.
  std::string head;
  while (head.find("\r\n\r\n") == std::string::npos) {
    if (head.size() > 32768) {
      error = "my proxy sent a CONNECT response I could not finish reading";
      return false;
    }
    uint8_t chunk[2048];
    size_t got = 0;
    if (!stream.read_some(chunk, sizeof chunk, got, error)) {
      if (error.empty())
        error = "my proxy closed the connection during CONNECT";
      else
        error += " during CONNECT";
      return false;
    }
    head.append(reinterpret_cast<const char *>(chunk), got);
  }
  int status = 0;
  auto space = head.find(' ');
  if (space != std::string::npos && head.size() > space + 3)
    status = std::atoi(head.c_str() + space + 1);
  if (status != 200) {
    error = "my proxy refused CONNECT to " + authority + " with status " + std::to_string(status);
    return false;
  }
  return true;
}

// ---- HTTP exchange -------------------------------------------------------
namespace {
std::string header_value(const HttpResponse &response, const std::string &name) {
  for (const auto &entry : response.headers)
    if (lower(entry.first) == lower(name))
      return entry.second;
  return std::string();
}
bool parse_head(const std::string &head, HttpResponse &response, size_t &consumed) {
  auto end = head.find("\r\n\r\n");
  if (end == std::string::npos)
    return false;
  consumed = end + 4;
  std::istringstream lines(head.substr(0, end));
  std::string line;
  if (!std::getline(lines, line))
    return false;
  if (!line.empty() && line.back() == '\r')
    line.pop_back();
  if (line.rfind("HTTP/", 0) != 0)
    return false;
  response.minor_version = line.rfind("HTTP/1.0", 0) == 0 ? 0 : 1;
  auto first = line.find(' ');
  if (first == std::string::npos)
    return false;
  response.status = std::atoi(line.c_str() + first + 1);
  auto second = line.find(' ', first + 1);
  if (second != std::string::npos) {
    response.reason = line.substr(second + 1);
    if (!response.reason.empty() && response.reason.back() == '\r')
      response.reason.pop_back();
  }
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    auto colon = line.find(':');
    if (colon == std::string::npos)
      continue;
    response.headers.emplace_back(trim(line.substr(0, colon)), trim(line.substr(colon + 1)));
  }
  std::string transfer = lower(header_value(response, "Transfer-Encoding"));
  response.chunked = transfer.find("chunked") != std::string::npos;
  return true;
}
} // namespace

bool http_exchange(Stream &stream, const HttpRequest &request, HttpResponse &response,
                   std::string &error) {
  std::string head = request.method + " " + request.path + " HTTP/1.1\r\nHost: " + request.host;
  if (request.port > 0 && request.port != 80 && request.port != 443)
    head += ":" + std::to_string(request.port);
  head += "\r\n";
  for (const auto &entry : request.headers)
    head += entry.first + ": " + entry.second + "\r\n";
  if (!request.body.empty())
    head += "Content-Length: " + std::to_string(request.body.size()) + "\r\n";
  head += request.keep_alive ? "\r\n" : "Connection: close\r\n\r\n";
  if (!stream.write_all(reinterpret_cast<const uint8_t *>(head.data()), head.size(), error))
    return false;
  if (!request.body.empty() &&
      !stream.write_all(reinterpret_cast<const uint8_t *>(request.body.data()),
                        request.body.size(), error))
    return false;

  std::string buffer;
  size_t consumed = 0;
  net_stage("reading the response head");
  // Interim answers (100 Continue, 103 Early Hints, ...) come before the real one and are not it.
  for (;;) {
   while (buffer.find("\r\n\r\n") == std::string::npos) {
    if (buffer.size() > 65536) {
      error = "the response head from that server was larger than I will read";
      return false;
    }
    uint8_t chunk[8192];
    size_t got = 0;
    if (!stream.read_some(chunk, sizeof chunk, got, error)) {
      if (error.empty())
        error = "the server closed before it sent a complete response head";
      return false;
    }
    if (got == 0) {
      // No bytes and no failure would be an endless wait, so I treat it as the end
      // of the response.
      error = "the server stopped sending before it finished its response head";
      return false;
    }
    buffer.append(reinterpret_cast<const char *>(chunk), got);
   }
   response = HttpResponse{};
   if (!parse_head(buffer, response, consumed)) {
    error = "that server did not send an HTTP response I could read";
    return false;
   }
   if (response.status >= 100 && response.status < 200 && response.status != 101) {
    buffer.erase(0, consumed);
    continue;
   }
   break;
  }
  net_stage("reading the response body");
  std::string rest = buffer.substr(consumed);
  const bool server_closes = lower(header_value(response, "Connection")).find("close") != std::string::npos ||
                             (response.minor_version == 0 &&
                              lower(header_value(response, "Connection")).find("keep-alive") == std::string::npos);
  // `framed` says the body had a length or chunks, and `extra` how many bytes arrived behind it.
  auto finish = [&](bool framed = false, size_t extra = 0) {
    response.body = rest;
    response.bytes.assign(rest.begin(), rest.end());
    response.reusable = request.keep_alive && framed && extra == 0 && !server_closes && response.status != 101;
    return true;
  };
  if (request.method == "HEAD" || response.status == 204 || response.status == 304)
    return finish(true, rest.size());
  if (response.chunked) {
    std::string body;
    size_t at = 0;
    size_t chunk_extra = 0;
    auto need = [&](size_t more) -> bool {
      while (rest.size() < at + more) {
        uint8_t chunk[8192];
        size_t got = 0;
        if (!stream.read_some(chunk, sizeof chunk, got, error)) {
          if (error.empty())
            error = "the server closed part way through a chunked body";
          return false;
        }
        if (got == 0) {
          error = "the server stopped sending part way through a chunked body";
          return false;
        }
        rest.append(reinterpret_cast<const char *>(chunk), got);
      }
      return true;
    };
    while (true) {
      auto line_end = rest.find("\r\n", at);
      while (line_end == std::string::npos) {
        if (!need(1))
          return false;
        if (rest.size() > request.max_bytes * 2 + 65536) {
          error = "that chunked response was larger than I will hold";
          return false;
        }
        line_end = rest.find("\r\n", at);
      }
      std::string size_text = trim(rest.substr(at, line_end - at));
      auto extension = size_text.find(';');
      if (extension != std::string::npos)
        size_text = trim(size_text.substr(0, extension));
      if (size_text.empty() || size_text.size() > 15) {
        error = "that chunked response had a chunk size I could not read";
        return false;
      }
      size_t size = 0;
      for (char digit_char : size_text) {
        int digit = (digit_char >= '0' && digit_char <= '9')   ? digit_char - '0'
                    : (digit_char >= 'a' && digit_char <= 'f') ? digit_char - 'a' + 10
                    : (digit_char >= 'A' && digit_char <= 'F') ? digit_char - 'A' + 10
                                                                : -1;
        if (digit < 0 || size > (request.max_bytes + 1) / 16) {
          error = "that chunked response had a chunk size I could not read";
          return false;
        }
        size = size * 16 + size_t(digit);
      }
      at = line_end + 2;
      if (size == 0) {
        // Trailer fields (rare) and the final blank line belong to this response, so they are read now.
        for (;;) {
          auto trailer_end = rest.find("\r\n", at);
          while (trailer_end == std::string::npos) {
            if (!need(1)) return false;
            if (rest.size() > request.max_bytes * 2 + 65536) {
              error = "that chunked response had a trailer larger than I will hold";
              return false;
            }
            trailer_end = rest.find("\r\n", at);
          }
          const bool blank = trailer_end == at;
          at = trailer_end + 2;
          if (blank) break;
        }
        chunk_extra = rest.size() - at;
        break;
      }
      if (!need(size + 2))
        return false;
      if (body.size() + size > request.max_bytes) {
        error = "that response was larger than I will hold in memory";
        return false;
      }
      if (rest.compare(at + size, 2, "\r\n") != 0) {
        error = "that chunked response was missing the line break after a chunk";
        return false;
      }
      body.append(rest, at, size);
      at += size + 2;
    }
    response.body = std::move(body);
    response.bytes.assign(response.body.begin(), response.body.end());
    response.reusable = request.keep_alive && chunk_extra == 0 && !server_closes;
    return true;
  }
  std::string length_text;
  for (const auto &entry : response.headers) {
    if (lower(entry.first) != "content-length")
      continue;
    auto value = trim(entry.second);
    if (length_text.empty())
      length_text = value;
    else if (value != length_text) {
      // Two different lengths in one response is an argument about where the body
      // ends, and I will not guess which side is lying.
      error = "that response gave two different Content-Length values";
      return false;
    }
  }
  if (!length_text.empty()) {
    if (length_text.find_first_not_of("0123456789") != std::string::npos) {
      error = "that response gave a Content-Length that is not a number";
      return false;
    }
    size_t want = size_t(std::strtoull(length_text.c_str(), nullptr, 10));
    if (want > request.max_bytes) {
      error = "that response was larger than I will hold in memory";
      return false;
    }
    bool over_length = false;
    while (rest.size() < want) {
      uint8_t chunk[8192];
      size_t got = 0;
      if (!stream.read_some(chunk, sizeof chunk, got, error) || got == 0) {
        if (!error.empty())
          return false;
        // A clean close before the promised length is a truncated body. Returning
        // the piece I have would render half a page and call it a success.
        error = "the connection closed " + std::to_string(want - rest.size()) +
                " bytes before the end of the body";
        return false;
      }
      rest.append(reinterpret_cast<const char *>(chunk), got);
      if (rest.size() > want + 65536) {
        rest.resize(want);
        over_length = true;
        break;
      }
    }
    const size_t length_extra = over_length ? 1 : rest.size() > want ? rest.size() - want : 0;
    rest.resize(std::min(rest.size(), want));
    return finish(true, length_extra);
  }
  // No length and no chunks, so the body ends when the connection does.
  while (true) {
    if (rest.size() > request.max_bytes) {
      error = "that response was larger than I will hold in memory";
      return false;
    }
    uint8_t chunk[8192];
    size_t got = 0;
    if (!stream.read_some(chunk, sizeof chunk, got, error)) {
      if (!error.empty())
        return false;
      break;
    }
    if (got == 0)
      break;
    rest.append(reinterpret_cast<const char *>(chunk), got);
  }
  return finish();
}

Resource tunneled_fetch(const Url &url, const TunnelConfig &config, const std::string &method,
                        const std::string &body, const std::string &content_type,
                        int timeout_ms, size_t max_bytes) {
  Resource out;
  out.url = url.href();
  out.status = 0;
  // The scheme is checked first so an unsupported one is named rather than reported
  // as a server I cannot dial. A scheme I never wrote must not fall through to a
  // CONNECT request that happens to look plausible.
  if (config.proxy.scheme != "socks5" && config.proxy.scheme != "https" &&
      config.proxy.scheme != "http") {
    out.ok = false;
    out.error = "fail-closed: I have no transport for a " + config.proxy.scheme + " proxy";
    return out;
  }
  if (!config.proxy.valid()) {
    out.ok = false;
    out.error = "fail-closed: my proxy is not a server I can dial";
    return out;
  }
  Url current = url;
  // The method and the body change when a redirect says they do, so they are not
  // the caller's constants any more.
  std::string active_method = method;
  std::string active_body = body;
  // I send a referer for the page that sent me here, not for the address I am at.
  std::string referer = url.origin();
  for (int hop = 0; hop <= 5; ++hop) {
    if (current.scheme != "http" && current.scheme != "https") {
      out.ok = false;
      out.error = "I only tunnel http and https";
      return out;
    }
    Socket socket;
    std::string error;
    if (!socket.connect_to(config.proxy.host, config.proxy.port, timeout_ms, error)) {
      out.ok = false;
      out.error = error;
      return out;
    }
    // The stack is mine all the way down: a socket, then the proxy's TLS when the
    // proxy speaks HTTPS, then the origin's TLS inside that tunnel. Nothing is ever
    // sent unencrypted to an https address.
    auto base = std::make_unique<SocketStream>(std::move(socket));
    Stream *top = base.get();
    std::unique_ptr<TlsStream> proxy_tls;
    if (config.proxy.scheme == "https") {
      proxy_tls = TlsStream::open(*top, config.proxy.host, error);
      if (!proxy_tls) {
        out.ok = false;
        out.error = error;
        return out;
      }
      top = proxy_tls.get();
    }
    TunnelTarget target{current.host, int(current.effective_port())};
    bool handshake = false;
    if (config.proxy.scheme == "socks5")
      handshake = socks5_connect(*top, target, config.user, config.pass, config.has_auth, error);
    else
      handshake = http_connect(*top, target, config.user, config.pass, config.has_auth, error);
    if (!handshake) {
      out.ok = false;
      out.error = error;
      return out;
    }
    std::unique_ptr<TlsStream> origin_tls;
    if (current.scheme == "https") {
      // The tunnel is opaque, so the origin's TLS runs inside it and its
      // certificate is checked against the origin's name.
      origin_tls = TlsStream::open(*top, current.host, error);
      if (!origin_tls) {
        out.ok = false;
        out.error = error;
        return out;
      }
      top = origin_tls.get();
    }
    HttpRequest request;
    request.method = active_method;
    request.path = current.path + (current.query.empty() ? "" : "?" + current.query);
    if (request.path.empty())
      request.path = "/";
    request.host = current.host;
    request.port = int(current.effective_port());
    request.body = active_body;
    request.max_bytes = max_bytes;
    request.headers.emplace_back("Accept", "*/*");
    request.headers.emplace_back("Accept-Encoding", supported_encodings());
    request.headers.emplace_back("User-Agent", config.user_agent);
    if (!config.accept_language.empty())
      request.headers.emplace_back("Accept-Language", config.accept_language);
    if (config.send_dnt)
      request.headers.emplace_back("DNT", "1");
    if (!config.strip_referrer && !referer.empty())
      request.headers.emplace_back("Referer", referer + "/");
    // A redirect to another host must not carry the first host's cookies with it.
    if (!config.cookie_header.empty() && lower(current.host) == lower(url.host))
      request.headers.emplace_back("Cookie", config.cookie_header);
    if (!active_body.empty())
      request.headers.emplace_back("Content-Type",
                                   content_type.empty() ? "application/x-www-form-urlencoded"
                                                        : content_type);
    HttpResponse response;
    if (!http_exchange(*top, request, response, error)) {
      out.ok = false;
      out.error = error;
      return out;
    }
    // A compressed body is undone here, with my own decoders, against the same size limit as any body. A
    // body I cannot undo is a failed request that names why, not text that looks like noise.
    for (auto it = response.headers.begin(); it != response.headers.end(); ++it) {
      if (lower(it->first) != "content-encoding") continue;
      const std::string encoding = it->second;
      response.headers.erase(it);
      if (!response.body.empty()) {
        std::string decoded, decode_error;
        if (!decode_content_encoding(encoding, response.body, max_bytes, decoded, decode_error)) {
          out.ok = false;
          out.error = "I could not decode that response (" + encoding + "): " + decode_error;
          return out;
        }
        response.body = std::move(decoded);
        response.bytes.assign(response.body.begin(), response.body.end());
      }
      break;
    }
    // I record a Strict-Transport-Security header only from an HTTPS answer, which
    // is the only place it can be trusted.
    if (config.https) {
      for (const auto &entry : response.headers)
        if (lower(entry.first) == "strict-transport-security")
          config.https->record_header(current.host, current.scheme == "https", entry.second,
                                      int64_t(std::time(nullptr)) * 1000);
    }
    out.status = response.status;
    out.mime = [&] {
      auto value = lower([&] {
        for (const auto &entry : response.headers)
          if (lower(entry.first) == "content-type")
            return entry.second;
        return std::string();
      }());
      auto cut = value.find(';');
      return cut == std::string::npos ? trim(value) : trim(value.substr(0, cut));
    }();
    out.text = response.body;
    out.bytes = response.bytes;
    out.ok = response.status >= 200 && response.status < 400;
    if (response.status >= 300 && response.status < 400) {
      std::string location;
      for (const auto &entry : response.headers)
        if (lower(entry.first) == "location")
          location = entry.second;
      auto next = location.empty() ? std::nullopt : resolve_url(current, location);
      if (next) {
        // 303 means look over there with a GET. 301 and 302 keep a GET as a GET and
        // turn a POST into one, which is what a browser does with a form reply. 307
        // and 308 are the two that say keep the method and the body.
        if (response.status == 303 ||
            ((response.status == 301 || response.status == 302) && active_method == "POST")) {
          active_method = "GET";
          active_body.clear();
        }
        referer = current.origin();
        current = *next;
        out.url = current.href();
        continue;
      }
    }
    if (response.status >= 400)
      out.error = "the server answered " + std::to_string(response.status);
    return out;
  }
  out.ok = false;
  out.error = "that page redirected more times than I will follow";
  return out;
}
} // namespace pv
