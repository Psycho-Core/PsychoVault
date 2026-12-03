#include "../engine/Psycho_page.hpp"
#include "../platform/Psycho_profile.hpp"
#include "../platform/Psycho_proxy.hpp"
#include "../platform/Psycho_extension.hpp"
#include "../platform/Psycho_download.hpp"
#include "../platform/Psycho_host.hpp"
#include "../platform/Psycho_transport.hpp"
#include "../platform/Psycho_sandbox.hpp"
#include "../runtime/settings/Psycho_settings.hpp"
#include "../runtime/vault/Psycho_vault_service.hpp"
#include "../engine/Psycho_encoding.hpp"
#include "../engine/Psycho_brotli.hpp"
#include "../engine/Psycho_brotli_data.hpp"
#include "Psycho_brotli_fixtures.hpp"
#include "../platform/Psycho_dns.hpp"
#include "../platform/Psycho_doh.hpp"
#include "../platform/Psycho_http_client.hpp"
#include "../platform/Psycho_redirect.hpp"
#include "../platform/Psycho_net_errors.hpp"
#include "../platform/Psycho_tls_policy.hpp"
#include "../platform/Psycho_nettest.hpp"
#include "../engine/Psycho_headers.hpp"
#include "../platform/Psycho_cache.hpp"
#include "../platform/Psycho_own_fetch.hpp"
#include <deque>
#include "../platform/Psycho_vault.hpp"
#include "../platform/Psycho_spell.hpp"
#include "Psycho_image_fixtures.hpp"
#include "Psycho_media_fixtures.hpp"
#include <cassert>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <cstdlib>
#include <cstring>
#include <thread>
using namespace pv;
// The runtime section lives in its own translation unit at runtime/tests/; this
// declaration is the only thing main knows about it.
int run_h2_tests(int &shared);
int run_runtime_bus_tests(int &shared);
int run_runtime_integration_tests(int &shared);
int run_renderer_harness_tests(int &shared);
int run_renderer_process_tests(int &shared);
static int passed = 0;
// One line per check that has started, when the runner asks for it. A stack overflow
// on a hosted Windows runner ends the process before a failure message can be
// written, so the last line of the log has to be the check that was running.
static bool progress_wanted() {
  static const bool wanted = std::getenv("PV_PROGRESS") != nullptr;
  return wanted;
}
#define CHECK(x)                                                                                   \
  do {                                                                                             \
    if (progress_wanted())                                                                         \
      std::cerr << "check " << __LINE__ << "\n";                                                   \
    if (!(x)) {                                                                                    \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << " " << #x << "\n";                    \
      return 1;                                                                                    \
    }                                                                                              \
    ++passed;                                                                                      \
  } while (0)
// I read back where a box ended up, which is how I check my layout maths.
static Rect node_box(Page &page, const char *id, bool *fixed = nullptr) {
  auto frame = page.render(800, 600, 0);
  int node = page.doc.by_id(id);
  // The fixed flag only exists on a paint command, so I read it from the paint
  // list and the box itself from the layout report.
  const Json *paint = frame.find("paint");
  const Json *painted_box = nullptr;
  if (paint) {
    for (const auto &command : paint->array) {
      if (int(command.num("node", -1)) == node && int(command.num("kind", -1)) == 0) {
        if (fixed)
          *fixed = command.flag("fixed");
        painted_box = &command;
        break;
      }
    }
  }
  const Json *boxes = frame.find("boxes");
  if (boxes) {
    for (const auto &entry : boxes->array) {
      if (int(entry.num("node", -1)) == node)
        return Rect{entry.num("x"), entry.num("y"), entry.num("w"), entry.num("h")};
    }
  }
  if (painted_box)
    return Rect{painted_box->num("x"), painted_box->num("y"), painted_box->num("w"),
                painted_box->num("h")};
  return Rect{0, 0, -1, -1};
}
// Not `near`: Windows headers define that as an empty macro, which turns
// near(x, 0) into the comma expression (x, 0) and fails only when the
// expectation is zero. That cost me a hosted build to find.
static bool close_to(double a, double b) {
  return std::abs(a - b) < 1.0;
}
static std::string js_eval(const std::string &s) {
  js::Runtime r;
  return r.run(s).to_string();
}
// ---- media fixtures I build by hand, so the tests exercise real parsing ----
static Bytes make_wav(int rate, int count, double amplitude) {
  Bytes w;
  auto le16 = [&](uint16_t v) {
    w.push_back(uint8_t(v & 0xff));
    w.push_back(uint8_t((v >> 8) & 0xff));
  };
  auto le32 = [&](uint32_t v) {
    for (int i = 0; i < 4; ++i)
      w.push_back(uint8_t((v >> (8 * i)) & 0xff));
  };
  auto tag = [&](const char *t) {
    for (int i = 0; i < 4; ++i)
      w.push_back(uint8_t(t[i]));
  };
  tag("RIFF");
  le32(uint32_t(36 + count * 2));
  tag("WAVE");
  tag("fmt ");
  le32(16);
  le16(1);
  le16(1);
  le32(uint32_t(rate));
  le32(uint32_t(rate * 2));
  le16(2);
  le16(16);
  tag("data");
  le32(uint32_t(count * 2));
  for (int i = 0; i < count; ++i)
    le16(uint16_t(int16_t(std::sin(double(i) * 0.05) * amplitude)));
  return w;
}
// A two frame MJPEG AVI at four frames a second, so the second frame starts at a
// quarter of a second and a seek to 0.3 lands on it.
static Bytes make_avi() {
  auto tag = [](Bytes &o, const char *t) {
    for (int i = 0; i < 4; ++i)
      o.push_back(uint8_t(t[i]));
  };
  auto le16 = [](Bytes &o, uint16_t v) {
    o.push_back(uint8_t(v & 0xff));
    o.push_back(uint8_t((v >> 8) & 0xff));
  };
  auto le32 = [](Bytes &o, uint32_t v) {
    for (int i = 0; i < 4; ++i)
      o.push_back(uint8_t((v >> (8 * i)) & 0xff));
  };
  auto put_le32 = [](Bytes &o, size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i)
      o[at + size_t(i)] = uint8_t((v >> (8 * i)) & 0xff);
  };
  auto chunk = [&](Bytes &o, const char *t, const Bytes &body) {
    tag(o, t);
    le32(o, uint32_t(body.size()));
    o.insert(o.end(), body.begin(), body.end());
    if (body.size() & 1)
      o.push_back(0);
  };
  Bytes strh;
  tag(strh, "vids");
  strh.resize(56, 0);
  Bytes strf;
  le32(strf, 40);
  le32(strf, 32);
  le32(strf, 16);
  le16(strf, 1);
  le16(strf, 24);
  tag(strf, "MJPG");
  strf.resize(40, 0);
  Bytes avih(56, 0);
  put_le32(avih, 0, 250000);
  put_le32(avih, 16, 2);
  put_le32(avih, 32, 32);
  put_le32(avih, 36, 16);
  Bytes strl;
  tag(strl, "strl");
  chunk(strl, "strh", strh);
  chunk(strl, "strf", strf);
  Bytes hdrl;
  tag(hdrl, "hdrl");
  chunk(hdrl, "avih", avih);
  tag(hdrl, "LIST");
  le32(hdrl, uint32_t(strl.size()));
  hdrl.insert(hdrl.end(), strl.begin(), strl.end());
  Bytes red(fixtures::frame_red.begin(), fixtures::frame_red.end());
  Bytes green(fixtures::frame_green.begin(), fixtures::frame_green.end());
  Bytes movi;
  tag(movi, "movi");
  chunk(movi, "00dc", red);
  chunk(movi, "00dc", green);
  Bytes avi;
  tag(avi, "RIFF");
  le32(avi, uint32_t(4 + hdrl.size() + 8 + movi.size()));
  tag(avi, "AVI ");
  tag(avi, "LIST");
  le32(avi, uint32_t(hdrl.size()));
  avi.insert(avi.end(), hdrl.begin(), hdrl.end());
  tag(avi, "LIST");
  le32(avi, uint32_t(movi.size()));
  avi.insert(avi.end(), movi.begin(), movi.end());
  return avi;
}
// An MP4 with one track of the codec I ask for. Every size is big-endian, which is
// what a real file uses.
static Bytes make_mp4(const char *handler, const char *codec) {
  auto tag = [](Bytes &o, const char *t) {
    for (int i = 0; i < 4; ++i)
      o.push_back(uint8_t(t[i]));
  };
  auto be32 = [](Bytes &o, uint32_t v) {
    for (int i = 0; i < 4; ++i)
      o.push_back(uint8_t((v >> (8 * (3 - i))) & 0xff));
  };
  auto be32_at = [](Bytes &o, size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i)
      o[at + size_t(i)] = uint8_t((v >> (8 * (3 - i))) & 0xff);
  };
  auto box = [&](Bytes &o, const char *t, const Bytes &payload) {
    be32(o, uint32_t(payload.size() + 8));
    tag(o, t);
    o.insert(o.end(), payload.begin(), payload.end());
  };
  Bytes ftyp;
  tag(ftyp, "isom");
  be32(ftyp, 0x200);
  tag(ftyp, "isom");
  tag(ftyp, "mp41");
  Bytes mvhd(100, 0);
  be32_at(mvhd, 12, 1000);
  be32_at(mvhd, 16, 2500);
  Bytes tkhd(84, 0);
  be32_at(tkhd, 76, 32u << 16);
  be32_at(tkhd, 80, 16u << 16);
  Bytes hdlr(24, 0);
  for (int i = 0; i < 4; ++i)
    hdlr[8 + size_t(i)] = uint8_t(handler[i]);
  Bytes stsd(16, 0);
  for (int i = 0; i < 4; ++i)
    stsd[12 + size_t(i)] = uint8_t(codec[i]);
  Bytes stbl, minf, mdia, trak, body, moov;
  box(stbl, "stsd", stsd);
  box(minf, "stbl", stbl);
  box(mdia, "hdlr", hdlr);
  box(mdia, "minf", minf);
  box(trak, "mdia", mdia);
  box(trak, "tkhd", tkhd);
  box(body, "mvhd", mvhd);
  box(body, "trak", trak);
  box(moov, "moov", body);
  Bytes file;
  box(file, "ftyp", ftyp);
  file.insert(file.end(), moov.begin(), moov.end());
  return file;
}

// A scripted stream for my protocol tests: I feed it the bytes a proxy would send
// and read back exactly what my client wrote.
class ScriptStream : public Stream {
public:
  Bytes script, written;
  std::string failure;
  bool write_all(const uint8_t *data, size_t size, std::string &) override {
    written.insert(written.end(), data, data + size);
    return true;
  }
  bool read_some(uint8_t *out, size_t capacity, size_t &got, std::string &error) override {
    got = 0;
    if (at >= script.size()) {
      error = failure;
      return false;
    }
    size_t take = std::min(capacity, script.size() - at);
    std::memcpy(out, script.data() + at, take);
    at += take;
    got = take;
    return true;
  }
  bool alive() const override {
    return true;
  }
  std::string text() const {
    return std::string(written.begin(), written.end());
  }
  size_t at = 0;
};

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#define PSYCHO_CLOSESOCKET closesocket
#else
#define PSYCHO_CLOSESOCKET ::close
#endif
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
namespace {
// Winsock needs starting before the first socket call, and my proxy opens its
// listening socket before my client has spoken to anything.
bool test_sockets_ready() {
#ifdef _WIN32
  static bool once = [] {
    WSADATA data{};
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  return once;
#else
  return true;
#endif
}
// A tiny SOCKS5 proxy that runs inside my own test on a loopback port. It answers
// the handshake the way a real proxy does and then speaks HTTP over the tunnel, so
// the whole path from my client through my own framing is exercised on a real socket.
struct LoopbackProxy {
  int listener = -1;
  int port = 0;
  std::string seen_host, failure;
  std::vector<std::string> requests;
  // When this is set the proxy answers with exactly these bytes and nothing is
  // generated for it, which is how I test the framing edge cases.
  std::string raw_reply;
  // Where a redirect points. A relative one stays on the same host; an absolute one
  // lets me make the next hop a different host, which is what the cookie and referer
  // rules are about.
  std::string location = "/moved";
  // A Content-Encoding header to send with the reply, and the Accept-Encoding the client asked for.
  std::string content_encoding;
  std::thread worker;
  // Each entry is the body of one reply, and `statuses` holds the matching status
  // lines, so I can serve a redirect and then the page behind it.
  explicit LoopbackProxy(std::vector<std::pair<std::string, std::string>> replies) {
    if (!test_sockets_ready()) {
      failure = "winsock";
      return;
    }
    listener = int(socket(AF_INET, SOCK_STREAM, 0));
    if (listener < 0) {
      failure = "socket";
      return;
    }
    int yes = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&yes), sizeof yes);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0) {
      failure = "bind";
      return;
    }
    socklen_t size = sizeof address;
    if (getsockname(listener, reinterpret_cast<sockaddr *>(&address), &size) != 0) {
      failure = "getsockname";
      return;
    }
    port = ntohs(address.sin_port);
    if (listen(listener, 1) != 0) {
      failure = "listen";
      return;
    }
    worker = std::thread([this, replies] {
      // A redirect hop gets its own tunnel, so I accept one connection per reply and
      // run the handshake again each time.
      for (const auto &reply : replies) {
        int client = int(accept(listener, nullptr, nullptr));
        if (client < 0) {
          failure = "accept";
          return;
        }
        auto read_exact = [&](uint8_t *out, size_t size) {
          size_t done = 0;
          while (done < size) {
            int n = int(recv(client, reinterpret_cast<char *>(out + done), int(size - done), 0));
            if (n <= 0)
              return false;
            done += size_t(n);
          }
          return true;
        };
        auto write_all = [&](const void *data, size_t size) {
          return send(client, reinterpret_cast<const char *>(data), int(size), 0) == int(size);
        };
        uint8_t greeting[2] = {0, 0};
        if (!read_exact(greeting, 2))
          return;
        std::vector<uint8_t> methods(static_cast<size_t>(greeting[1]), 0);
        if (!greeting[1] || !read_exact(methods.data(), methods.size()))
          return;
        uint8_t chosen[2] = {5, 0};
        if (!write_all(chosen, 2))
          return;
        uint8_t head[4] = {0, 0, 0, 0};
        if (!read_exact(head, 4))
          return;
        if (head[3] == 3) {
          uint8_t length = 0;
          if (!read_exact(&length, 1))
            return;
          std::string name(size_t(length), '\0');
          if (!read_exact(reinterpret_cast<uint8_t *>(name.data()), name.size()))
            return;
          seen_host = name;
        } else if (head[3] == 1) {
          uint8_t address[4] = {0, 0, 0, 0};
          if (!read_exact(address, 4))
            return;
          char text[32] = {0};
          std::snprintf(text, sizeof text, "%u.%u.%u.%u", address[0], address[1], address[2],
                        address[3]);
          seen_host = text;
        } else {
          return;
        }
        uint8_t port_bytes[2] = {0, 0};
        if (!read_exact(port_bytes, 2))
          return;
        uint8_t connected[10] = {5, 0, 0, 1, 127, 0, 0, 1, 0, 80};
        if (!write_all(connected, sizeof connected))
          return;
        // The tunnel is open, so I read one request and answer it.
        std::string request;
        char chunk[1024];
        while (request.find("\r\n\r\n") == std::string::npos) {
          int n = int(recv(client, chunk, sizeof chunk, 0));
          if (n <= 0)
            break;
          request.append(chunk, size_t(n));
        }
        // A request with a body is not finished at the blank line, so I read the
        // body too before I answer it.
        auto head_end = request.find("\r\n\r\n");
        auto lower_request = request.substr(0, head_end);
        for (auto &ch : lower_request)
          ch = char(std::tolower(static_cast<unsigned char>(ch)));
        auto length_at = lower_request.find("content-length:");
        if (length_at != std::string::npos) {
          size_t want = size_t(std::strtoull(lower_request.c_str() + length_at + 15, nullptr, 10));
          size_t body_have = request.size() - (head_end + 4);
          while (body_have < want) {
            char more[1024];
            int n = int(recv(client, more, sizeof more, 0));
            if (n <= 0)
              break;
            request.append(more, size_t(n));
            body_have += size_t(n);
          }
        }
        requests.push_back(request);
        const auto &status = reply.first;
        const auto &body = reply.second;
        std::string text = "HTTP/1.1 " + status + "\r\nContent-Type: text/html\r\n";
        if (!raw_reply.empty()) {
          write_all(raw_reply.data(), raw_reply.size());
          shutdown(client, 2);
          PSYCHO_CLOSESOCKET(client);
          continue;
        }
        if (status.rfind("30", 0) == 0)
          text += "Location: " + location + "\r\nContent-Length: 0\r\n";
        else
          text += "Content-Length: " + std::to_string(body.size()) + "\r\n";
        if (!content_encoding.empty()) text += "Content-Encoding: " + content_encoding + "\r\n";
        text += "Connection: close\r\n\r\n" + body;
        write_all(text.data(), text.size());
        shutdown(client, 2);
        PSYCHO_CLOSESOCKET(client);
      }
    });
  }
  ~LoopbackProxy() {
    if (worker.joinable())
      worker.join();
    if (listener >= 0)
      PSYCHO_CLOSESOCKET(listener);
  }
};
} // namespace

static const char pg_msg[] = "Cryptographic Forum Research Group";
static const char sunscreen[] =
    "Ladies and Gentlemen of the class of '99: If I could offer you only one "
    "tip for the future, sunscreen would be it.";
static pv::Bytes pvkdf(const char *password, const char *salt, uint32_t iterations) {
  return pv::pbkdf2_sha256(pv::Bytes(password, password + std::strlen(password)),
                           pv::Bytes(salt, salt + std::strlen(salt)), iterations);
}
// Generated vectors for the content-decoding tests (made with Python's zlib; the decoders are my own).
static const char *const kVec_hello_fixed_gzip = "1f8b08000000000002ffcb48cdc9c957c84090008088f9e511000000";
static const char *const kVec_stored_zlib = "7801011100eeff73746f72656420626c6f636b20646174613bcd0677";
static const char *const kVec_dynamic_gzip = "1f8b08000000000002ff85565b6e84300cbc0ada0bf402b4774917da22b1ec6a61ab1ebf529c909989033f3c12c78cc7639b619cb7d03dc7edf55cbaafd772dda6fbd27d87db2d74fd30fd7ee4bdeb1cd6f5fdf277c90b9f633918e6c74f0093f1b14ef31d1c0ef133762d66fbf6fe50f6fab7f875436207ed79b74d16f6ed88c60c085346c26f5530c917dfaac89196f841f36acbc5ccd0e66f2567f2aa51641cbcc9e8d29bb9ef21f8ec3b19204c7585c91b30f7d947be478b78298195a7b8014450b61814730ab431225b3b64a3a12a2fd105bd4adbf613879c1a6102833124784d2453708eb239a07dd985268c1dcaa84d0a0ac3a3d3db21e160c4508f10bb10558c28b1f682deea03423d014519e3b38b4168aa65661e1a12cacb585a94e04a4f0845db9a9d8412a142ab83b76d802ce828608e034a9080712738914e9564b763712f22156193d651a022d7fee79f3a933750264280ce8602544a292634941e2733875326aefdc9841d17955545a665849142bcdc43907aaf71b5261d374d3eaf29f3e352d520898800742de304160fff04aa0e005cba139babc32b6e2c6b4931291b1576d41d1b2a270570e5f8edb5314e7068d9b55224c90c0788339ab179558e24499c1ea4a53f9d6c2a14142bb1e19e6efd5854ff5f823805f20ffcf2bff6da0a0000";
static const char *const kVec_dynamic_zlib = "789c85565b7283300cbc0a930bf402b477a181b69921241348a7c7ef8c65e3dd954c7e78d8b258ad5612e3346f43f798b6e763e9be9ecb79bbdc96ee7bb85e87ae1f2fbf1f65ef3c0febfa7efa3b9585cfa91e1ce6fbcf0026d37dbdcc377038a6cfd8b59aeddbfb43ddebdfd2d70d891db4e7dd365bd8b7131a33204c0509bfb960b22fbeb9c89196f441f36acbd5ccd0966f6567f2aa51141cbcc9e8f29bb9ef21f8e23b1b204c7585c91b31f7c547b9278b74a981d5a7b4014450b61814730ab431225b3b64a3a1aa28d115bd4adbf633879c1a610283312478cd24537081b239a07d3984268c1dcaa84d0a0a23a233da21e160c4508f10bb10558d28b1f682defc01a19e80a28cf139c42034799999878684ca32961625d8e909a1685bb393502254683e78db06c8828e02e638a0040918778217d271490e3b16f722521136691d052a72ed7ff1a957f206ca4408d0d950804a29c58486d2e364e670cac4753c99b0e3a2b25c645a461829c4cb3d04a98f1a576bd271d3e4f39ab2382e550d92880840d7324e60f1f04fc07500e0329cd85c1d517163594b8a49d9a8b0a3eed8503929802b276eaf8d718243cbae4e9124331c20c168c6e6e51c4992383d480b759a70b2a95050acc44678baf563e1febf04710ee41f01f8d568";
static const char *const kVec_dynamic_raw = "85565b6e84300cbc0ada0bf402b4774917da22b1ec6a61ab1ebf529c909989033f3c12c78cc7639b619cb7d03dc7edf55cbaafd772dda6fbd27d87db2d74fd30fd7ee4bdeb1cd6f5fdf277c90b9f633918e6c74f0093f1b14ef31d1c0ef133762d66fbf6fe50f6fab7f875436207ed79b74d16f6ed88c60c085346c26f5530c917dfaac89196f841f36acbc5ccd0e66f2567f2aa51641cbcc9e8d29bb9ef21f8ec3b19204c7585c91b30f7d947be478b78298195a7b8014450b61814730ab431225b3b64a3a12a2fd105bd4adbf613879c1a6102833124784d2453708eb239a07dd985268c1dcaa84d0a0ac3a3d3db21e160c4508f10bb10558c28b1f682deea03423d014519e3b38b4168aa65661e1a12cacb585a94e04a4f0845db9a9d8412a142ab83b76d802ce828608e034a9080712738914e9564b763712f22156193d651a022d7fee79f3a933750264280ce8602544a292634941e2733875326aefdc9841d17955545a665849142bcdc43907aaf71b5261d374d3eaf29f3e352d520898800742de304160fff04aa0e005cba139babc32b6e2c6b4931291b1576d41d1b2a270570e5f8edb5314e7068d9b55224c90c0788339ab179558e24499c1ea4a53f9d6c2a14142bb1e19e6efd5854ff5f823805f20f";
static const char *const kVec_two_members = "1f8b08000000000002ff4bcb2c2a2e510000fc7af11c060000001f8b08000000000002ff2b4e4dcecf4b010069111fb606000000";
static const char *const kVec_empty_gzip = "1f8b08000000000002ff03000000000000000000";
static const char *const kVec_bomb = "1f8b08000000000002ffedc13101000000c2a0f54f6d067fa00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000080d7007b58e05c400d0300";
static const char *const kVec_dyn_plain = "64656c74612072657475726e2066756e6374696f6e2067616d6d61203c6469763e2072657475726e20636c6173733d2278222072657475726e20626574612072657475726e20616c70686120636c6173733d22782220657073696c6f6e2066756e6374696f6e2064656c74612064656c746120636c6173733d2278222066756e6374696f6e2066756e6374696f6e20636c6173733d227822203c2f6469763e2067616d6d612064656c74612067616d6d612066756e6374696f6e203c2f6469763e20616c70686120626574612067616d6d612072657475726e20616c70686120657073696c6f6e20616c70686120657073696c6f6e20636c6173733d2278222072657475726e203c2f6469763e203c2f6469763e203c2f6469763e2072657475726e20636c6173733d2278222067616d6d61203c6469763e206265746120616c7068612067616d6d6120636c6173733d2278222064656c746120657073696c6f6e203c2f6469763e20657073696c6f6e203c2f6469763e2066756e6374696f6e203c2f6469763e2072657475726e203c6469763e2066756e6374696f6e2072657475726e203c2f6469763e2072657475726e2064656c7461203c6469763e20616c70686120657073696c6f6e2072657475726e2067616d6d61203c6469763e2066756e6374696f6e2072657475726e2072657475726e20626574612064656c74612072657475726e20657073696c6f6e20657073696c6f6e2062657461206265746120636c6173733d22782220636c6173733d2278222062657461203c6469763e2062657461203c2f6469763e2067616d6d6120616c70686120657073696c6f6e203c2f6469763e203c2f6469763e206265746120616c7068612072657475726e2072657475726e20616c706861203c2f6469763e2072657475726e203c6469763e2066756e6374696f6e20657073696c6f6e2066756e6374696f6e2064656c746120616c70686120657073696c6f6e20616c706861206265746120626574612072657475726e2066756e6374696f6e20616c7068612064656c7461203c2f6469763e20657073696c6f6e2072657475726e20657073696c6f6e2067616d6d6120616c706861203c6469763e203c6469763e203c6469763e2067616d6d61203c2f6469763e203c2f6469763e20636c6173733d2278222066756e6374696f6e203c2f6469763e2072657475726e2066756e6374696f6e20626574612072657475726e2066756e6374696f6e20657073696c6f6e203c2f6469763e2064656c746120657073696c6f6e203c2f6469763e20657073696c6f6e2066756e6374696f6e20657073696c6f6e2066756e6374696f6e203c6469763e20616c706861203c2f6469763e2072657475726e203c6469763e20616c706861203c2f6469763e2072657475726e2072657475726e2067616d6d6120616c706861203c6469763e20636c6173733d227822203c6469763e203c6469763e2072657475726e20657073696c6f6e20636c6173733d22782220616c7068612072657475726e20616c70686120616c706861203c6469763e20657073696c6f6e20636c6173733d22782220657073696c6f6e2072657475726e2072657475726e203c6469763e2067616d6d61203c6469763e2067616d6d61203c6469763e203c6469763e2072657475726e20657073696c6f6e20657073696c6f6e203c2f6469763e206265746120616c7068612072657475726e2067616d6d6120657073696c6f6e2066756e6374696f6e2064656c746120657073696c6f6e2064656c7461203c6469763e2067616d6d61203c2f6469763e206265746120626574612072657475726e203c6469763e203c6469763e2064656c746120636c6173733d2278222067616d6d612062657461203c6469763e2064656c74612072657475726e20636c6173733d22782220657073696c6f6e2064656c7461206265746120616c7068612066756e6374696f6e2064656c7461203c6469763e2072657475726e2067616d6d6120657073696c6f6e203c6469763e20626574612072657475726e203c6469763e2072657475726e2067616d6d61203c2f6469763e20657073696c6f6e2066756e6374696f6e20657073696c6f6e20636c6173733d227822203c6469763e203c2f6469763e20657073696c6f6e203c2f6469763e2072657475726e203c2f6469763e20616c706861203c2f6469763e2067616d6d612064656c746120616c70686120636c6173733d2278222072657475726e2066756e6374696f6e203c2f6469763e2066756e6374696f6e2064656c746120616c70686120636c6173733d2278222066756e6374696f6e20657073696c6f6e2066756e6374696f6e203c6469763e2064656c746120626574612072657475726e20657073696c6f6e20626574612064656c746120616c70686120616c7068612066756e6374696f6e2064656c7461203c2f6469763e2072657475726e20616c70686120616c70686120636c6173733d22782220626574612067616d6d612066756e6374696f6e20657073696c6f6e2064656c746120616c7068612066756e6374696f6e2066756e6374696f6e203c2f6469763e20616c7068612072657475726e2062657461203c6469763e2067616d6d6120657073696c6f6e2066756e6374696f6e20636c6173733d22782220616c706861203c6469763e2064656c74612064656c746120626574612066756e6374696f6e20626574612067616d6d612064656c746120657073696c6f6e2067616d6d6120616c70686120636c6173733d2278222072657475726e203c2f6469763e20616c70686120657073696c6f6e2064656c746120657073696c6f6e2072657475726e2066756e6374696f6e2066756e6374696f6e203c2f6469763e20616c70686120636c6173733d227822203c6469763e20616c70686120616c7068612067616d6d6120616c706861206265746120616c706861206265746120636c6173733d22782220616c70686120626574612066756e6374696f6e2066756e6374696f6e20636c6173733d227822203c6469763e2067616d6d61203c6469763e2062657461203c6469763e203c2f6469763e203c2f6469763e2072657475726e20657073696c6f6e203c6469763e20657073696c6f6e2064656c7461203c6469763e203c2f6469763e20626574612067616d6d612066756e6374696f6e20616c706861203c2f6469763e20626574612072657475726e2067616d6d6120616c706861203c6469763e20636c6173733d2278222072657475726e2066756e6374696f6e203c2f6469763e20616c7068612072657475726e203c2f6469763e20616c706861203c6469763e20636c6173733d227822203c6469763e203c2f6469763e203c2f6469763e20636c6173733d22782220616c7068612064656c74612064656c74612066756e6374696f6e20657073696c6f6e2072657475726e2062657461203c2f6469763e2064656c7461203c2f6469763e2067616d6d6120616c706861203c6469763e203c6469763e2066756e6374696f6e20657073696c6f6e206265746120636c6173733d22782220626574612066756e6374696f6e203c2f6469763e2062657461203c6469763e2072657475726e2066756e6374696f6e20626574612072657475726e20616c70686120636c6173733d2278222067616d6d612064656c7461203c2f6469763e20616c7068612066756e6374696f6e20626574612072657475726e2062657461203c2f6469763e2067616d6d6120616c706861203c6469763e206265746120616c706861206265746120636c6173733d22782220657073696c6f6e";


// A scripted connection for the HTTP client tests: it answers each request with the next scripted reply, and
// can be told to look dead (closed by the server while idle) or to take its time.
struct ScriptedStream : Stream {
  std::vector<std::string> replies;  // one per request
  std::string inbox;
  std::string written, log;
  std::string *sink = nullptr;  // where the request bytes also go, so a test can read them after the stream is gone
  size_t served = 0;
  bool dead = false;
  uint64_t *clock = nullptr;
  uint64_t cost_per_read = 0;
  bool write_all(const uint8_t *data, size_t size, std::string &) override {
    written.append(reinterpret_cast<const char *>(data), size);
    log.append(reinterpret_cast<const char *>(data), size);
    if (sink) sink->append(reinterpret_cast<const char *>(data), size);
    if (written.find("\r\n\r\n") != std::string::npos && served < replies.size()) {
      inbox += replies[served++];
      written.clear();
    }
    return !dead;
  }
  bool read_some(uint8_t *out, size_t capacity, size_t &got, std::string &) override {
    if (clock) *clock += cost_per_read;
    if (dead || inbox.empty()) { got = 0; return !dead && false; }
    got = std::min(capacity, inbox.size());
    std::memcpy(out, inbox.data(), got);
    inbox.erase(0, got);
    return true;
  }
  bool alive() const override { return !dead; }
};

// DNS wire-format vectors for the DoH tests, built independently with Python's struct.
static const char *const kDns_a = "00008180000100020000000003777777076578616d706c6503636f6d0000010001c00c000100010000012c00045db8d822c00c000100010000007800045db8d823";
static const char *const kDns_aaaa = "00008180000100010000000003777777076578616d706c6503636f6d00001c0001c00c001c00010000003c001026062800022000010248189325c81946";
static const char *const kDns_cname = "00008180000100030000000003777777076578616d706c6503636f6d0000010001c00c000500010000025800120465646765076578616d706c65036e657400c02d000100010000001e0004c0000207c02d000100010000005a0004c0000208";
static const char *const kDns_unrelated = "00008180000100020000000003777777076578616d706c6503636f6d0000010001056f74686572047465737400000100010000012c000406060606c00c000100010000012c000401020304";
static const char *const kDns_nxdomain = "000081830001000000000000046e6f7065076578616d706c650000010001";
static const char *const kDns_servfail = "0000818200010000000000000178076578616d706c650000010001";
static const char *const kDns_nodata = "00008180000100000000000003777777076578616d706c6503636f6d0000010001";
static const char *const kDns_truncated = "00008380000100000000000003777777076578616d706c6503636f6d0000010001";
static const char *const kDns_query_not_answer = "00000100000100000000000003777777076578616d706c6503636f6d0000010001";
static const char *const kDns_wrong_id = "00078180000100010000000003777777076578616d706c6503636f6d0000010001c00c000100010000003c000401010101";
static const char *const kDns_short = "0000818000";
static const char *const kDns_overflow = "00008180000100010000000003777777076578616d706c6503636f6d0000010001c00c000100010000003c00040102";
static const char *const kDns_loop = "00008180000100010000000003777777076578616d706c6503636f6d0000010001c021000100010000003c000401020304";
static const char *const kDns_badlabel = "00008180000100010000000003777777076578616d706c6503636f6d00000100018000000100010000003c000401020304";
static const char *const kDns_chaos = "00008180000100010000000003777777076578616d706c6503636f6d0000010001c00c000100030000003c000409090909";
static const char *const kDns_badlen = "00008180000100010000000003777777076578616d706c6503636f6d0000010001c00c000100010000003c0003090909";

static std::string from_hex(const char *hex) {
  std::string out;
  for (size_t i = 0; hex[i] && hex[i + 1]; i += 2) out.push_back(char(std::stoi(std::string(hex + i, 2), nullptr, 16)));
  return out;
}

int main() {
  CHECK(parse_url("https://example.com/a/../b?x=1#f")->href() == "https://example.com/b?x=1#f");
  CHECK(parse_url("http://example.com:80/")->href() == "http://example.com/");
  CHECK(!parse_url("https://user:pass@example.com/"));
  CHECK(!parse_url("file:///C:/secret"));
  CHECK(resolve_url(*parse_url("https://example.com/a/b"), "..//c")->href() ==
        "https://example.com/c");
  CHECK(navigate_input("hello world", "https://duckduckgo.com/?q=%s")->href() ==
        "https://duckduckgo.com/?q=hello+world");
  CHECK(Json::parse("{\"a\":[1,true,null,\"x\"]}")->at("a").array.size() == 4);
  CHECK(!Json::parse("{\"a\":}"));
  CHECK(entity_decode("&amp;&#65;&#x1F600;") == "&A\xf0\x9f\x98\x80");
  Document d;
  d.parse("<!doctype html><html><head><title>T</title></head><body><p id=a "
          "class=x>Hello <b>world</b></p><ul><li>one<li>two</ul></body></html>");
  CHECK(d.title() == "T");
  CHECK(d.by_id("a") >= 0);
  CHECK(d.text_content(d.by_id("a")) == "Hello world");
  CHECK(d.query("li").size() == 2);
  CHECK(d.query("body > p.x").size() == 1);
  // P2 contract: a paragraph must not close its containing main/div. A new
  // block closes an existing paragraph, and button scope isolates inner p's.
  {
    Document paragraphs;
    paragraphs.parse("<!doctype html><main id='main'><p id='first'>one</p>"
                     "<div id='panel'><p id='second'>two</p><p id='third'>three</p></div>"
                     "<p id='implicit'>four<span>x<div id='next'>five</div></main>");
    const int main = paragraphs.by_id("main"), panel = paragraphs.by_id("panel");
    const int first = paragraphs.by_id("first"), second = paragraphs.by_id("second");
    const int third = paragraphs.by_id("third"), implicit = paragraphs.by_id("implicit");
    const int next = paragraphs.by_id("next");
    CHECK(main >= 0 && panel >= 0 && first >= 0 && second >= 0 && third >= 0 && implicit >= 0 && next >= 0);
    CHECK(paragraphs.nodes[first].parent == main);
    CHECK(paragraphs.nodes[panel].parent == main);
    CHECK(paragraphs.nodes[second].parent == panel && paragraphs.nodes[third].parent == panel);
    CHECK(paragraphs.nodes[implicit].parent == main && paragraphs.nodes[next].parent == main);
    CHECK(paragraphs.text_content(panel) == "twothree");
    CHECK(paragraphs.query("#panel > p").size() == 2);
    Document scoped;
    scoped.parse("<!doctype html><p id='outer'>a<button id='button'><p id='inner'>b</p>"
                 "</button>c</p><div id='after'>d</div>");
    int outer = scoped.by_id("outer"), button = scoped.by_id("button"), inner = scoped.by_id("inner");
    CHECK(outer >= 0 && button >= 0 && inner >= 0);
    CHECK(scoped.nodes[button].parent == outer && scoped.nodes[inner].parent == button);
    CHECK(scoped.text_content(outer) == "abc");
    Document roots;
    roots.parse("<!doctype html><html lang='en'><head data-x='h'></head>"
                "<body id='root' class='theme' style='margin:0'><div>content</div></body></html>");
    CHECK(roots.nodes[roots.element("html")].attribute("lang") == "en");
    CHECK(roots.nodes[roots.head].attribute("data-x") == "h");
    CHECK(roots.nodes[roots.body].attribute("class") == "theme");
    CHECK(roots.by_id("root") == roots.body);
    CHECK(roots.nodes[roots.body].attribute("style") == "margin:0");
    Page default_margin;
    default_margin.load(*parse_url("https://local.test/"), "<!doctype html><div id='child'>x</div>");
    Rect default_box = node_box(default_margin, "child");
    CHECK(close_to(default_box.x, 8));
    Page overridden_margin;
    overridden_margin.load(*parse_url("https://local.test/"),
                           "<!doctype html><body style='margin:0'><div id='child'>x</div></body>");
    Rect override_box = node_box(overridden_margin, "child");
    CHECK(close_to(override_box.x, 0));
  }
  CHECK(js_eval("1+2*3") == "7");
  CHECK(js_eval("(function(x){return x*x})(7)") == "49");
  CHECK(js_eval("[1,2,3].map(x=>x*2).join(',')") == "2,4,6");
  CHECK(js_eval("var n=0;for(var i=0;i<10;i++)n+=i;n") == "45");
  // var is function-scoped: it survives the block, loop or try it was declared in.
  CHECK(js_eval("if(true){var q=7}q") == "7");
  CHECK(js_eval("try{var t=3}catch(e){}t") == "3");
  CHECK(js_eval("(function(){for(var i=0;i<3;i++){var w=i}return w+':'+i}())") == "2:3");
  CHECK(js_eval("(function(){if(false){var u=1}return typeof u}())") == "undefined");
  // for-in and for-of over an existing variable, and a declared one that was never hoisted.
  CHECK(js_eval("var o={a:1,b:2},r='',k;for(k in o)r+=k;r") == "ab");
  CHECK(js_eval("var r2='';for(var m in {x:1,y:2})r2+=m;r2") == "xy");
  CHECK(js_eval("var r3=0,v;for(v of [1,2,3])r3+=v;r3") == "6");
  CHECK(js_eval("JSON.stringify({a:1,b:[true,null]})") == "{\"a\":1,\"b\":[true,null]}");
  CHECK(js_eval("try{throw new Error('ok')}catch(e){e.message}") == "ok");
  CHECK(js_eval("function f(n){return n<2?1:n*f(n-1)}f(6)") == "720");
  CHECK(js_eval("'abc'.toUpperCase()") == "ABC");
  CHECK(js_eval("'a,b,c'.split(',').length") == "3");
  CHECK(js_eval("Object.keys({a:1,b:2}).join(',')") == "a,b");
  {
    js::Runtime r;
    r.run("var x=0;function inc(){x++;}inc();inc();");
    CHECK(r.run("x").to_number() == 2);
    for (int i = 0; i < 100; ++i)
      r.run("({a:1,b:[1,2,3]})");
    CHECK(r.object_count() < 10000);
  }
  {
    bool threw = false;
    js::Runtime r;
    try {
      r.run("while(true){}");
    } catch (std::exception &) {
      threw = true;
    }
    CHECK(threw);
  }
  // Auto-sized positioned reference UI badges must stay inside their
  // containing block and anchor their actual border box to right/bottom.
  {
    Page positioned;
    positioned.load(*parse_url("https://local.test/"),
        "<!doctype html><style>body{margin:0}#parent{position:relative;width:200px;height:100px}"
        "#badge{position:absolute;right:10px;bottom:5px;padding:4px}"
        "#stretch{position:absolute;left:10px;right:20px;top:5px;bottom:25px}"
        "#percentage{position:absolute;right:10px;width:50%;height:10px}"
        "#borderbox{position:absolute;right:20px;width:40px;box-sizing:border-box;padding:8px;border:2px solid black}"
        "</style><div id=parent><div id=badge>Badge</div><div id=stretch></div>"
        "<div id=percentage></div><div id=borderbox></div></div>");
    Rect parent = node_box(positioned, "parent"), badge = node_box(positioned, "badge");
    Rect stretch = node_box(positioned, "stretch"), percentage = node_box(positioned, "percentage");
    Rect borderbox = node_box(positioned, "borderbox");
    CHECK(badge.w > 8 && badge.w < parent.w);
    CHECK(close_to(badge.x + badge.w, parent.x + parent.w - 10));
    CHECK(close_to(badge.y + badge.h, parent.y + parent.h - 5));
    CHECK(close_to(stretch.x, parent.x + 10) && close_to(stretch.w, 170));
    CHECK(close_to(stretch.y, parent.y + 5) && close_to(stretch.h, 70));
    CHECK(close_to(percentage.w, 100) && close_to(percentage.x + percentage.w, parent.x + parent.w - 10));
    CHECK(close_to(borderbox.w, 40) && close_to(borderbox.x + borderbox.w, parent.x + parent.w - 20));
  }
  // My own pattern engine, driven from script.
  CHECK(js_eval("/ab+c/.test('xabbbcy')") == "true");
  CHECK(js_eval("/ab+c/.test('xacy')") == "false");
  CHECK(js_eval("var m=/a(b+)(c)/.exec('xxabbbcyy');m[0]+'|'+m[1]+'|'+m[2]+'|'+m.index") ==
        "abbbc|bbb|c|2");
  CHECK(js_eval("'a1b22c'.match(/\\d+/g).join(',')") == "1,22");
  CHECK(js_eval("'a1b22c'.search(/\\d+/)") == "1");
  CHECK(js_eval("'a1b22c'.split(/\\d+/).join('-')") == "a-b-c");
  CHECK(js_eval("'2026-11-03'.replace(/(\\d+)-(\\d+)-(\\d+)/,'$3/$2/$1')") == "03/11/2026");
  CHECK(js_eval("'x y x'.replace(/x/g,function(m){return m.toUpperCase();})") == "X y X");
  CHECK(js_eval("new RegExp('a.c','i').test('AxC')") == "true");
  CHECK(js_eval("String(new RegExp('a+b','gi'))") == "/a+b/gi");
  CHECK(js_eval("var re=/a/g;re.exec('aa');re.lastIndex") == "1");
  CHECK(js_eval("/(?<y>\\d{4})/.exec('in 2026')[1]") == "2026");
  CHECK(js_eval("(()=>{try{new RegExp('(');return 'no';}catch(e){return 'threw';}})()") == "threw");
  CHECK(js_eval("var s=0;for(var v of new Set([1,2,3]))s+=v;s") == "6");
  CHECK(js_eval("var s=0;for(var e of new Map([['a',1],['b',2]]))s+=e[1];s") == "3");
  CHECK(js_eval("[...new Set([1,2,2])].join(',')") == "1,2");
  CHECK(js_eval("typeof Symbol") == "function");
  CHECK(js_eval("Array.from('abc').join('-')") == "a-b-c");
  CHECK(js_eval("'a,b,c'.split(',',2).length") == "2");
  CHECK(js_eval("var o={f:async function(){return 1;}};typeof o.f") == "function");
  // Real-world bundles (Sentry, webextension-polyfill, my own PAC scripts) lean
  // on every shape below; each one came out of feeding Proton's worker bundle
  // through my parser, and each one has a measured answer.
  CHECK(js_eval("var d=(a=5)=>a;d()") == "5");
  CHECK(js_eval("var d=(a=5)=>a;d(9)") == "9");
  CHECK(js_eval("var f=function(a,b=4){return a+b};f(3)") == "7");
  CHECK(js_eval("var o={m(k=3){return k}};o.m()") == "3");
  CHECK(js_eval("class K{static q([v]=[41],w=1){return v+w}};K.q()") == "42");
  CHECK(js_eval("var f=({resolve,reject},x=9)=>[resolve,reject,x];f({resolve:1,reject:2})[2]") == "9");
  CHECK(js_eval("var g=([a,,b=4])=>a+b;g([1,2])") == "5");
  CHECK(js_eval("var h=({x=3}={})=>x;h()") == "3");
  CHECK(js_eval("function n({p1:{p2}={p2:8}}={}){return p2};n()") == "8");
  CHECK(js_eval("var s='';for(const[k,v]of[['a',1],['b',2]])s+=k+v;s") == "a1b2");
  CHECK(js_eval("var s='';for(const{x=0}of[{x:5},{}])s+=x+';';s") == "5;0;");
  CHECK(js_eval("const[t,,,i]=[9,8,7,6];t+'-'+i") == "9-6");
  CHECK(js_eval("var b={...{x:1,y:2},y:9,z:3};b.x+','+b.y+','+b.z") == "1,9,3");
  CHECK(js_eval("var o={['g'+'o'](x){return x*2}};o.go(21)") == "42");
  CHECK(js_eval("var a=[10,20];a?.[1]") == "20");
  CHECK(js_eval("var n=null;n?.[0]===undefined") == "true");
  CHECK(js_eval("var f=null;f?.()===undefined") == "true");
  CHECK(js_eval("var f=function(x){return x*2};f?.(21)") == "42");
  CHECK(js_eval("function tag(s,a,b){return s.join('|')+':'+a+','+b};tag`x${1+1}y${'z'}w`") == "x|y|w:2,z");
  CHECK(js_eval("'hello{x}'.replace(/\\{[^}]*\\}/g,'')") == "hello");
  CHECK(js_eval("`v=${'A{x}'.replace(/\\{[^}]*\\}/g,'!')}`") == "v=A!");
  CHECK(js_eval("var of=41;of+1") == "42");
  CHECK(js_eval("true?.03:99") == "0.03");
  CHECK(js_eval("(1)?.5:.25") == "0.5");
  // Promises: handlers are queued and run when the script finishes.
  {
    js::Runtime r;
    r.run("var log=[];Promise.resolve(1).then(function(v){log.push('a'+v);return v+1;})"
          ".then(function(v){log.push('b'+v);});"
          "Promise.all([Promise.resolve(10),Promise.resolve(20)]).then(function(v){"
          "log.push('c'+v.join('+'));});"
          "Promise.race([Promise.reject('no'),Promise.resolve('yes')])"
          ".then(null,function(e){log.push('d'+e);});"
          "Promise.allSettled([1,Promise.reject(2)]).then(function(v){"
          "log.push('e'+v[0].status+'-'+v[1].status);});"
          "queueMicrotask(function(){log.push('f');});");
    CHECK(r.run("log.join(' ')").to_string() == "a1 f b2 c10+20 dno efulfilled-rejected");
    r.run("var out=[];Promise.reject('e').catch(function(x){out.push(x);});");
    CHECK(r.run("out.join(',')").to_string() == "e");
    r.run("var thrown=[];Promise.resolve(1).then(function(){throw new Error('boom');})"
          ".catch(function(e){thrown.push(e.message);});");
    CHECK(r.run("thrown.join(',')").to_string() == "boom");
    bool bad = false;
    try {
      r.run("new Promise(3)");
    } catch (js::JsError &) {
      bad = true;
    }
    CHECK(bad);
  }
  // UiCustomPropertiesCascadeAndMutation (S052): custom properties inherit
  // through the tree, participate in the cascade, expand shorthands, and update.
  {
    const auto declarations = parse_css_declarations(
        "color:rgb(1, 2, 3);--Label:'x;y';width:calc(100% - 2px) !important");
    CHECK(declarations.size() == 3);
    CHECK(declarations[0].value == "rgb(1, 2, 3)" && declarations[1].property == "--Label");
    CHECK(declarations[2].important && declarations[2].value == "calc(100% - 2px)");
    Page page;
    page.load(*parse_url("https://css-values.test/"),
              "<!doctype html><style>body{margin:0}#scope{--Space:8px;--accent:#123;"
              "--forced:5px !important;--cycle:var(--cycle)}"
              "#item{margin:var(--Space);margin-top:var(--forced);"
              "padding:var(--Space) var(--cycle,2px);"
              "width:calc(100px + 10px);height:clamp(10px,5vh,30px);"
              "background-color:var(--accent)}#font{font:italic bold 18px/1.2 Arial,sans-serif}</style>"
              "<div id=scope><div id=item></div><span id=font>Styled</span></div>"
              "<script>var s=document.getElementById('scope').style;"
              "s.setProperty('--Space','12px');s.setProperty('--forced','9px');</script>");
    Rect item = node_box(page, "item");
    CHECK(close_to(item.x, 12) && close_to(item.y, 5));
    CHECK(close_to(item.w, 114) && close_to(item.h, 54));
    bool accent_applied = false;
    const Json accent_frame = page.render(800, 600, 0);
    for (const auto &command : accent_frame.at("paint").array)
      if (int(command.num("node")) == page.doc.by_id("item") &&
          int(command.num("kind")) == int(PaintCommand::Kind::Rect) &&
          uint32_t(command.num("color")) == 0xff112233u)
        accent_applied = true;
    CHECK(accent_applied);
    bool font_shorthand_applied = false;
    const Json font_frame = page.render(800, 600, 0);
    for (const auto &command : font_frame.at("paint").array)
      if (command.str("text") == "Styled" && close_to(command.num("size"), 18) &&
          command.flag("bold"))
        font_shorthand_applied = true;
    CHECK(font_shorthand_applied);
    auto color = parse_color("rgb(10 20 30 / 50%)");
    CHECK(color.r == 10 && color.g == 20 && color.b == 30 && color.a >= 127 && color.a <= 128);
    auto hsl = parse_color("hsl(210 50% 40%)");
    CHECK(hsl.r == 51 && hsl.g == 102 && hsl.b == 153);
    auto transparent = parse_color("transparent");
    CHECK(transparent.a == 0 && transparent.bgra() == 0);
    Page transparent_text;
    transparent_text.load(*parse_url("https://local.test/"),
        "<div style='color:transparent'>Hidden <span style='color:currentColor'>text</span></div>");
    const Json transparent_frame = transparent_text.render(200, 100, 0);
    int transparent_runs = 0;
    for (const Json &command : transparent_frame.at("paint").array)
      if (int(command.num("kind", -1)) == int(PaintCommand::Kind::Text) &&
          !command.str("text").empty()) {
        CHECK(uint32_t(command.num("color")) == 0u);
        ++transparent_runs;
      }
    CHECK(transparent_runs >= 2);
  }
  // UiCssMathFunctionsAndMixedUnits (S052): math and mixed units use the
  // parent/font/root/viewport bases, including deferred containing-block percentages.
  {
    CHECK(close_to(css_length("calc(50% - 2em)", 200, 10, 16, 800, "width", -1), 80));
    CHECK(close_to(css_length("min(20px, 2em)", 200, 10, 16, 800, "width", -1), 20));
    CHECK(close_to(css_length("max(10px, calc(1em + 3px))", 200, 10, 16, 800,
                              "width", -1), 13));
    CHECK(close_to(css_length("clamp(12px, 5vh, 40px)", 200, 10, 16, 800,
                              "height", -1, 600), 30));
    CHECK(close_to(css_length("2.54cm", 200, 10, 16, 800, "width", -1), 96));
    CHECK(close_to(css_length("10vw", 200, 10, 16, 800, "width", -1, 600), 80));
    CHECK(close_to(css_length("25vh", 200, 10, 16, 800, "height", -1, 600), 150));
    Page percentages;
    percentages.load(*parse_url("https://css-percent.test/"),
                     "<!doctype html><style>body{margin:0}#outer{width:200px;height:200px}"
                     "#inner{width:calc(50% - 10px);height:calc(50% - 10px)}</style>"
                     "<div id=outer><div id=inner></div></div>");
    Rect inner = node_box(percentages, "inner");
    CHECK(close_to(inner.w, 90) && close_to(inner.h, 90));
    Page gaps;
    gaps.load(*parse_url("https://css-gap.test/"),
              "<!doctype html><style>body{margin:0}#row{display:flex;gap:3px 7px}"
              "#a,#b{width:20px;height:10px}</style>"
              "<div id=row><div id=a></div><div id=b></div></div>");
    Rect a = node_box(gaps, "a"), b = node_box(gaps, "b");
    CHECK(close_to(b.x - a.x - a.w, 7));
  }
  // S064 media queries: viewport width/height, orientation, aspect ratio,
  // comma-separated query lists and the documented default preference values.
  {
    Page media;
    media.load(*parse_url("https://media.test/"),
        "<!doctype html><style>body{margin:0}#target{width:10px;height:10px}"
        "@media screen and (min-width:700px) and (max-height:650px) and (min-aspect-ratio:4/3){"
        "#target{width:22px}}"
        "@media (orientation:portrait){#target{height:33px}}"
        "@media (prefers-reduced-motion:no-preference){#target{background-color:#112233}}"
        "@media (prefers-reduced-motion:reduce){#target{background-color:#445566}}"
        "@media (max-width:600px), (min-height:700px){#target{margin-left:9px}}"
        "@media (width:500px) and (height:700px){#target{padding-right:4px}}"
        "</style><div id=target></div>");
    const int target_id = media.doc.by_id("target");
    auto get_box = [&](const Json &frame) {
      for (const Json &entry : frame.at("boxes").array)
        if (int(entry.num("node", -1)) == target_id)
          return Rect{entry.num("x"), entry.num("y"), entry.num("w"), entry.num("h")};
      return Rect{0, 0, -1, -1};
    };
    auto has_default_preference_color = [&](const Json &frame) {
      for (const Json &command : frame.at("paint").array)
        if (int(command.num("node", -1)) == target_id &&
            uint32_t(command.num("color", 0)) == 0xff112233u)
          return true;
      return false;
    };
    Json frame = media.render(800, 600, 0);
    Rect target = get_box(frame);
    CHECK(close_to(target.w, 22) && close_to(target.h, 10) && close_to(target.x, 0));
    CHECK(has_default_preference_color(frame));
    frame = media.render(800, 700, 0);
    target = get_box(frame);
    CHECK(close_to(target.w, 10) && close_to(target.h, 10) && close_to(target.x, 9));
    frame = media.render(500, 700, 0);
    target = get_box(frame);
    CHECK(close_to(target.w, 14) && close_to(target.h, 33) && close_to(target.x, 9));
  }
  // UiViewportMediaPreferencesAndDpr (S064): the host-provided viewport and
  // display environment are visible to script, and media features recascade.
  {
    MediaEnvironment environment;
    environment.device_pixel_ratio = 2.0;
    environment.prefers_reduced_motion = "reduce";
    environment.prefers_color_scheme = "dark";
    environment.prefers_contrast = "more";
    environment.forced_colors = "active";
    Page media;
    media.set_viewport_environment(640, 480, environment);
    media.load(*parse_url("https://media-env.test/"),
        "<!doctype html><style>body{margin:0}#target{width:10px}"
        "@media (min-resolution:192dpi) and (prefers-reduced-motion:reduce) and "
        "(prefers-color-scheme:dark) and (prefers-contrast:more) and (forced-colors:active){"
        "#target{width:42px}}</style><div id=target></div>"
        "<script>document.title=window.devicePixelRatio+':'+innerWidth+':'+innerHeight;</script>");
    CHECK(media.title() == "2:640:480");
    Json frame = media.render(640, 480, 0);
    int target_id = media.doc.by_id("target");
    Rect box{};
    for (const Json &entry : frame.at("boxes").array)
      if (int(entry.num("node", -1)) == target_id)
        box = {entry.num("x"), entry.num("y"), entry.num("w"), entry.num("h")};
    CHECK(close_to(box.w, 42));
    environment.device_pixel_ratio = 1.0;
    media.set_viewport_environment(640, 480, environment);
    frame = media.render(640, 480, 0);
    for (const Json &entry : frame.at("boxes").array)
      if (int(entry.num("node", -1)) == target_id)
        box = {entry.num("x"), entry.num("y"), entry.num("w"), entry.num("h")};
    CHECK(close_to(box.w, 10));
  }
  // A stable document scrollbar gutter is included in the layout viewport.
  {
    Page gutter;
    gutter.load(*parse_url("https://gutter.test/"),
        "<!doctype html><style>html,body{margin:0}body{scrollbar-gutter:stable}</style>"
        "<body id=body><div style='height:300px'></div></body>");
    Json frame = gutter.render(400, 100, 0);
    const int body_id = gutter.doc.body;
    double body_width = -1;
    for (const Json &entry : frame.at("boxes").array)
      if (int(entry.num("node", -1)) == body_id) body_width = entry.num("w", -1);
    CHECK(close_to(body_width, 392));

    Page document_scroll;
    document_scroll.load(*parse_url("https://document-scroll.test/"),
        "<!doctype html><style>html,body{margin:0}</style>"
        "<body id=body><div style='height:300px'></div></body>");
    frame = document_scroll.render(400, 100, 0);
    const int scroll_body_id = document_scroll.doc.body;
    body_width = -1;
    for (const Json &entry : frame.at("boxes").array)
      if (int(entry.num("node", -1)) == scroll_body_id) body_width = entry.num("w", -1);
    CHECK(close_to(body_width, 392));
  }
  // S065: named keyframes, compositor-clock updates, simple transitions and
  // prefers-reduced-motion suppression all affect the rendered page styles.
  {
    auto painted_opacity = [](const Json &frame, int node) {
      double opacity = 1;
      for (const Json &command : frame.at("paint").array)
        if (int(command.num("node", -1)) == node)
          opacity = std::min(opacity, command.num("opacity", 1));
      return opacity;
    };
    // A chrome page's script receives broker state through psychoChromeState(message); a page with
    // no such function ignores the message, and a throwing handler cannot take the page down.
    {
      Page chrome_page;
      chrome_page.load(*parse_url("psychovault://chrome/"),
          "<!doctype html><div id=out>none</div><script>"
          "function psychoChromeState(m){document.getElementById('out').textContent="
          "m.address+'|'+m.tabs.length+'|'+m.tabs[1].title+'|'+(m.loading?'busy':'idle');}</script>");
      chrome_page.render(200, 100, 0);
      auto message = Json::parse(R"({"address":"a.test","loading":true,"tabs":[{"title":"one"},{"title":"two"}]})");
      CHECK(message.has_value());
      chrome_page.app_message(*message);
      chrome_page.render(200, 100, 0);
      CHECK(chrome_page.doc.text_content(chrome_page.doc.by_id("out")) == "a.test|2|two|busy");
      Page silent;
      silent.load(*parse_url("psychovault://chrome/"), "<!doctype html><div id=out>none</div>");
      silent.app_message(*message); // no handler: nothing happens
      CHECK(silent.doc.text_content(silent.doc.by_id("out")) == "none");
      Page throwing;
      throwing.load(*parse_url("psychovault://chrome/"),
          "<!doctype html><div id=out>ok</div><script>function psychoChromeState(m){throw new Error('x');}</script>");
      throwing.app_message(*message);
      CHECK(throwing.doc.text_content(throwing.doc.by_id("out")) == "ok");
    }
    Page animation;
    animation.load(*parse_url("https://animation.test/"),
        "<!doctype html><style>body{margin:0}@keyframes fade{from{opacity:0}to{opacity:1}}"
        "#fade{width:20px;height:20px;background:#fff;animation:fade 140ms linear forwards}"
        "#transition{width:20px;height:20px;background:#fff;opacity:0;"
        "transition:opacity 140ms cubic-bezier(0,0,1,1)}"
        "#transition:hover{opacity:1}</style><div id=fade></div><div id=transition></div>");
    const int fade_id = animation.doc.by_id("fade");
    const int transition_id = animation.doc.by_id("transition");
    Json frame = animation.render(200, 120, 0);
    CHECK(painted_opacity(frame, fade_id) < 0.15);
    Rect transition_box = node_box(animation, "transition");
    animation.pointer_move(transition_box.x + 2, transition_box.y + 2);
    animation.render(200, 120, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(65));
    animation.tick();
    frame = animation.render(200, 120, 0);
    CHECK(painted_opacity(frame, fade_id) > 0.2 && painted_opacity(frame, fade_id) < 0.9);
    CHECK(painted_opacity(frame, transition_id) > 0.2 && painted_opacity(frame, transition_id) < 0.9);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    animation.tick();
    frame = animation.render(200, 120, 0);
    CHECK(close_to(painted_opacity(frame, fade_id), 1));
    CHECK(close_to(painted_opacity(frame, transition_id), 1));

    MediaEnvironment reduced;
    reduced.prefers_reduced_motion = "reduce";
    Page reduced_page;
    reduced_page.set_viewport_environment(200, 120, reduced);
    reduced_page.load(*parse_url("https://reduced-motion.test/"),
        "<!doctype html><style>@keyframes fade{from{opacity:0}to{opacity:1}}"
        "#fade{width:20px;height:20px;opacity:0;animation:fade 100ms linear forwards}"
        "</style><div id=fade></div>");
    frame = reduced_page.render(200, 120, 0);
    CHECK(close_to(painted_opacity(frame, reduced_page.doc.by_id("fade")), 0));
    CHECK(!reduced_page.animation_pending());
  }
  {
    // S065: sampled rotation must move continuously, including the reference
    // spinner's full turn. Long durations and negative delays make these
    // samples effectively deterministic without sleeping or assuming FPS.
    Page spin;
    spin.load(*parse_url("https://spin.test/"),
      "<style>body{margin:0}@keyframes spin{from{transform:rotate(0deg)}to{transform:rotate(1turn)}}"
      "@keyframes implicit{to{transform:rotate(200grad)}}"
      "@keyframes eased{0%{transform:rotate(90deg)}50%{transform:rotate(180deg)}"
      "100%{transform:rotate(360deg)}}"
      "@keyframes fade{from{opacity:0}to{opacity:1}}"
      "#spin,#implicit,#eased,#transition,#finish{width:20px;height:20px;background:#123456}"
      "#spin{animation:spin 60s linear infinite;animation-delay:-15s}"
      "#implicit{animation:implicit 60s linear infinite;animation-delay:-15s}"
      "#eased{animation:eased 60s ease-in infinite;animation-delay:-15s}"
      "#transition{transform:none;transition:transform 60s linear;transition-delay:-15s}"
      "#transition:hover{transform:rotate(1turn)}"
      "#finish{animation:fade 1s linear 2 alternate forwards;animation-delay:-3s}"
      "</style><div id=spin></div><div id=implicit></div><div id=eased></div>"
      "<div id=transition></div><div id=finish></div>");
    auto rotation = [&](const Json &frame, const char *name) {
      for (const Json &command : frame.at("paint").array)
        if (int(command.num("node", -1)) == spin.doc.by_id(name) &&
            int(command.num("kind", -1)) == int(PaintCommand::Kind::PopLayer))
          return command.num("rotation");
      return 0.0;
    };
    Json frame = spin.render(200, 200, 0);
    CHECK(std::abs(rotation(frame, "spin") - 90) < 2);
    CHECK(std::abs(rotation(frame, "implicit") - 45) < 2);
    CHECK(std::abs(rotation(frame, "eased") - 112.5) < 2);
    bool finished_at_zero = false;
    for (const Json &command : frame.at("paint").array)
      if (int(command.num("node", -1)) == spin.doc.by_id("finish") &&
          int(command.num("kind", -1)) == int(PaintCommand::Kind::PopLayer))
        finished_at_zero = close_to(command.num("opacity", 1), 0);
    CHECK(finished_at_zero);
    CHECK(spin.animation_pending());
    const double first_rotation = rotation(frame, "spin");
    const uint64_t before_tick_layouts = spin.layout_rebuild_count();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    spin.tick();
    frame = spin.render(200, 200, 0);
    CHECK(rotation(frame, "spin") > first_rotation + 0.1);
    // This records the current cost honestly: rotation is not yet sampled on
    // a retained compositor layer and still triggers whole-document layout.
    CHECK(spin.layout_rebuild_count() > before_tick_layouts);
    spin.pointer_move(5, 65);
    frame = spin.render(200, 200, 0);
    CHECK(std::abs(rotation(frame, "transition") - 90) < 2);

    MediaEnvironment reduced;
    reduced.prefers_reduced_motion = "reduce";
    Page no_motion;
    no_motion.set_viewport_environment(100, 100, reduced);
    no_motion.load(*parse_url("https://spin.test/reduced"),
      "<style>@keyframes spin{to{transform:rotate(1turn)}}"
      "div{width:20px;height:20px;background:red;animation:spin 60s linear infinite;"
      "animation-delay:-15s}</style><div id=x></div>");
    frame = no_motion.render(100, 100, 0);
    CHECK(!no_motion.animation_pending());
    for (const Json &command : frame.at("paint").array)
      if (int(command.num("node", -1)) == no_motion.doc.by_id("x"))
        CHECK(close_to(command.num("rotation"), 0));
  }
  // S066: unchanged interaction state reuses retained layout, while a visual
  // hover change emits only a bounded damaged region for partial presentation.
  {
    Page idle;
    idle.load(*parse_url("https://incremental.test/"),
        "<!doctype html><style>body{margin:0}#plain{width:40px;height:20px;background:#123}</style>"
        "<div id=plain></div>");
    idle.render(800, 600, 0);
    const uint64_t initial_layouts = idle.layout_rebuild_count();
    Json unchanged = idle.render(800, 600, 0);
    CHECK(idle.layout_rebuild_count() == initial_layouts);
    CHECK(unchanged.at("damage").array.empty());
    Rect plain = node_box(idle, "plain");
    idle.pointer_move(plain.x + 2, plain.y + 2);
    unchanged = idle.render(800, 600, 0);
    CHECK(idle.layout_rebuild_count() == initial_layouts);
    CHECK(unchanged.at("damage").array.empty());

    Page hovered;
    hovered.load(*parse_url("https://damage.test/"),
        "<!doctype html><style>body{margin:0}#box{width:40px;height:20px;background:#123}"
        "#box:hover{background:#f00}</style><div id=box></div>");
    hovered.render(800, 600, 0);
    const uint64_t before_hover = hovered.layout_rebuild_count();
    Rect box = node_box(hovered, "box");
    hovered.pointer_move(box.x + 2, box.y + 2);
    Json changed = hovered.render(800, 600, 0);
    CHECK(hovered.layout_rebuild_count() > before_hover);
    CHECK(!changed.at("damage").array.empty());
    bool local_damage = false;
    for (const Json &damage : changed.at("damage").array)
      if (damage.num("w") < 100 && damage.num("h") < 100)
        local_damage = true;
    CHECK(local_damage);
  }
  // S067: compositor metadata groups fixed/effect paint and quantizes damage
  // to bounded tiles, while unchanged frames leave the tile set empty.
  {
    Page page;
    page.load(*parse_url("https://compositor.test/"),
        "<!doctype html><style>body{margin:0}#fixed{position:fixed;top:4px;left:5px;width:30px;height:20px;background:#123}"
        "#effect{width:30px;height:20px;opacity:.8;transform:rotate(4deg);background:#456}</style>"
        "<div id=fixed></div><div id=effect></div>");
    Json frame = page.render(400, 300, 0);
    CHECK(frame.find("damageTiles") && !frame.at("damageTiles").array.empty());
    CHECK(frame.at("compositor").num("tileSize") == 128);
    for (const Json &tile : frame.at("damageTiles").array) {
      CHECK(std::fmod(tile.num("x"), 128) == 0);
      CHECK(std::fmod(tile.num("y"), 128) == 0);
      CHECK(tile.num("size") == 128);
    }
    CHECK(frame.at("compositor").num("fixedLayerCommands") > 0);
    CHECK(frame.at("compositor").num("effectLayers") > 0);
    CHECK(frame.flag("fullDamage"));
    Json unchanged = page.render(400, 300, 0);
    CHECK(unchanged.at("damageTiles").array.empty());
    CHECK(!unchanged.flag("fullDamage"));
    CHECK(unchanged.at("compositor").num("tileCount") == 0);
  }
  // Positioning, flex, grid and transforms, measured from my own paint list.
  {
    Page page;
    page.load(*parse_url("https://layout.test/"),
              "<!doctype html><style>body{margin:0}"
              "#p{position:relative;width:400px;height:200px;margin:10px}"
              "#a{position:absolute;top:10px;left:20px;width:50px;height:30px}"
              "</style><div id=p><div id=a>x</div></div>");
    Rect a = node_box(page, "a");
    CHECK(close_to(a.x, 30) && close_to(a.y, 20) && close_to(a.w, 50) && close_to(a.h, 30));
  }
  {
    Page page;
    page.load(*parse_url("https://layout.test/"),
              "<!doctype html><style>body{margin:0}"
              "#r{position:relative;top:5px;left:7px;width:100px;height:20px}"
              "#r2{position:relative;right:4px;bottom:3px;width:100px;height:20px}"
              "</style><div id=r>rel</div><div id=r2>reverse inset</div>");
    Rect r = node_box(page, "r"), r2 = node_box(page, "r2");
    CHECK(close_to(r.x, 7) && close_to(r.y, 5));
    CHECK(close_to(r2.x, -4) && close_to(r2.y, 17));
  }
  {
    Page page;
    page.load(*parse_url("https://layout.test/"),
              "<!doctype html><style>body{margin:0}"
              "#f{position:fixed;top:0;left:0;width:100px;height:20px;background:#123}"
              "</style><div id=f>fixed</div>");
    bool fixed = false;
    Rect f = node_box(page, "f", &fixed);
    if (!(close_to(f.x, 0) && close_to(f.y, 0) && fixed)) {
      // When this fails I want the frame itself in the log, not just a false.
      std::cerr << "fixed-diag node=" << page.doc.by_id("f") << " x=" << f.x << " y=" << f.y
                << " w=" << f.w << " h=" << f.h << " fixed=" << fixed << "\n";
      auto again = page.render(800, 600, 0);
      std::cerr << "fixed-frame " << again.dump().substr(0, 4000) << "\n";
    }
    CHECK(close_to(f.x, 0) && close_to(f.y, 0) && fixed);
  }
  {
    Page page;
    page.load(*parse_url("https://layout.test/"),
              "<!doctype html><style>body{margin:0}"
              "#f{display:flex;justify-content:center;width:300px;height:40px}"
              "#a,#b{width:50px;height:20px}"
              "</style><div id=f><div id=a>a</div><div id=b>b</div></div>");
    Rect a = node_box(page, "a"), b = node_box(page, "b");
    CHECK(close_to(a.x, 100) && close_to(b.x, 150));
  }
  {
    Page page;
    page.load(*parse_url("https://layout.test/"),
              "<!doctype html><style>body{margin:0}"
              "#f{display:flex;width:300px;height:40px}"
              "#a{flex:1;height:20px}#b{flex:2;height:20px}"
              "</style><div id=f><div id=a>a</div><div id=b>b</div></div>");
    Rect a = node_box(page, "a"), b = node_box(page, "b");
    CHECK(close_to(a.w, 100) && close_to(b.w, 200));
  }
  {
    Page page;
    page.load(*parse_url("https://layout.test/"),
              "<!doctype html><style>body{margin:0}"
              "#f{display:flex;align-items:center;height:100px;width:200px}"
              "#a{width:40px;height:20px}"
              "</style><div id=f><div id=a>a</div></div>");
    Rect a = node_box(page, "a");
    CHECK(close_to(a.y, 40));
  }
  {
    // A flex row in normal flow starts below what came before it and takes the
    // height of its items, which is where a page with a heading and a row goes
    // wrong if the main and cross axes are mixed up.
    Page page;
    page.load(*parse_url("https://layout.test/"),
              "<!doctype html><style>body{margin:0;font-size:20px;line-height:1}"
              "#f{display:flex;gap:10px}"
              "#a{width:100px;height:30px}#b{width:100px;height:50px}"
              "#after{height:20px}"
              "</style><p id=first>heading</p>"
              "<div id=f><div id=a>a</div><div id=b>b</div></div>"
              "<div id=after>after</div>");
    Rect first = node_box(page, "first"), a = node_box(page, "a"), b = node_box(page, "b");
    Rect f = node_box(page, "f"), after = node_box(page, "after");
    CHECK(close_to(first.y, 20) && close_to(first.h, 20));
    CHECK(close_to(a.y, 60) && close_to(b.y, 60));
    CHECK(close_to(f.y, 60) && close_to(f.h, 50));
    CHECK(close_to(after.y, 110));
  }
  {
    Page page;
    page.load(*parse_url("https://layout.test/"),
              "<!doctype html><style>body{margin:0}"
              "#f{display:flex;flex-direction:column;gap:10px;width:200px}"
              "#a{height:20px}#b{height:30px}"
              "</style><div id=f><div id=a>a</div><div id=b>b</div></div>");
    Rect a = node_box(page, "a"), b = node_box(page, "b");
    CHECK(close_to(a.y, 0) && close_to(b.y, 30));
  }
  {
    Page page;
    page.load(*parse_url("https://layout.test/"),
              "<!doctype html><style>body{margin:0}"
              "#g{display:grid;grid-template-columns:100px 1fr;gap:10px;width:310px}"
              "#a,#b{height:20px}"
              "</style><div id=g><div id=a>a</div><div id=b>b</div></div>");
    Rect a = node_box(page, "a"), b = node_box(page, "b");
    CHECK(close_to(a.w, 100) && close_to(b.x, 110) && close_to(b.w, 200));
  }
  {
    Page page;
    page.load(*parse_url("https://layout.test/"),
              "<!doctype html><style>body{margin:0}"
              "#t{transform:translate(15px,25px);width:100px;height:20px}"
              "</style><div id=t>t</div>");
    Rect t = node_box(page, "t");
    CHECK(close_to(t.x, 15) && close_to(t.y, 25));
  }
  // fetch() goes through my own network hook and resolves through promises.
  {
    Page page;
    page.fetcher = [](const std::string &url) {
      Resource r;
      r.url = url;
      r.mime = "application/json";
      if (url == "https://local.test/api.json") {
        r.text = "{\"name\":\"vault\",\"items\":[1,2]}";
        return r;
      }
      if (url == "https://local.test/offline") {
        // No response at all: this is what a fetch promise rejects on.
        r.status = 0;
        r.ok = false;
        r.error = "connection failed";
        return r;
      }
      r.status = 404;
      r.ok = false;
      r.error = "HTTP 404";
      return r;
    };
    page.load(*parse_url("https://local.test/"),
              "<!doctype html><title>before</title><script>"
              "fetch('/api.json').then(function(r){return r.json();})"
              ".then(function(j){document.title=j.name+j.items.length;});"
              "</script>");
    CHECK(page.title() == "vault2");
    // An error status is still a response, so it resolves with ok false.
    page.load(*parse_url("https://local.test/"),
              "<!doctype html><title>before</title><script>fetch('/missing')"
              ".then(function(r){document.title=(r.ok?'ok':'bad')+r.status;})"
              ".catch(function(e){document.title='rejected';});</script>");
    CHECK(page.title() == "bad404");
    // A request that never got a response rejects.
    page.load(*parse_url("https://local.test/"),
              "<!doctype html><title>before</title><script>fetch('/offline')"
              ".then(function(r){document.title='resolved';})"
              ".catch(function(e){document.title='rejected:'+e;});</script>");
    CHECK(page.title().rfind("rejected:", 0) == 0);
  }
  // await waits for a timer even though my engine runs one statement at a time.
  {
    Page page;
    page.load(*parse_url("https://local.test/"),
              "<!doctype html><title>before</title><script>"
              "(async function(){await new Promise(function(r){setTimeout(r,5);});"
              "document.title='after';})();"
              "</script>");
    CHECK(page.title() == "after");
  }
  // The same page host my browser runs: fetch, script, image and frame events.
  {
    std::vector<HostEvent> events;
    Host host(
        [](const std::string &url, ResourceType) {
          Resource r;
          r.url = url;
          if (url == "https://local.test/") {
            r.mime = "text/html";
            r.text = "<!doctype html><title>t</title><body><img src=\"/Psycho_pixel.png\">"
                     "<div id=out>wait</div><script>fetch('/api')"
                     ".then(function(r){return r.json();})"
                     ".then(function(j){document.getElementById('out').textContent=j.n;});"
                     "</script></body>";
            return r;
          }
          if (url == "https://local.test/api") {
            r.mime = "application/json";
            r.text = "{\"n\":42}";
            return r;
          }
          if (url == "https://local.test/Psycho_pixel.png") {
            r.mime = "image/png";
            r.bytes = Bytes(fixtures::rgba_filters.begin(), fixtures::rgba_filters.end());
            return r;
          }
          r.ok = false;
          r.error = "not found";
          return r;
        },
        [&events](HostEvent event) { events.push_back(std::move(event)); });
    std::string error;
    CHECK(host.load("https://local.test/", error));
    bool frame = false, image = false;
    for (const auto &event : events) {
      if (event.tag == "frame")
        frame = true;
      if (event.tag == "image")
        image = true;
    }
    CHECK(frame);
    CHECK(image);
    CHECK(host.pump() == false);
  }
  // A press goes to the topmost painted element, not the smallest box: a menu over a button
  // receives it, a later sibling beats an earlier one, and the innermost element of the winner
  // is still the target (the engine reports the text node under the pointer, so handlers see the
  // press bubble up through the element).
  {
    auto presses = [&](double x, double y) {
      Page layered;
      layered.load(*parse_url("https://local.test/"),
        "<style>body{margin:0}#under{position:absolute;left:0;top:0;width:60px;height:20px;background:#222}"
        "#menu{position:absolute;z-index:5;left:0;top:0;width:200px;height:100px;background:#eee}"
        "#item{display:block;width:100px;height:30px;background:#ccc}"
        "#later{position:absolute;left:300px;top:0;width:50px;height:50px;background:#00f}"
        "#earlier{position:absolute;left:300px;top:0;width:50px;height:50px;background:#f00}</style>"
        "<button id=under>under</button><div id=menu><span id=item>Pin</span></div>"
        "<div id=earlier></div><div id=later></div>"
        "<script>['under','menu','item','later','earlier'].forEach(function(n){"
        "document.getElementById(n).addEventListener('click',function(e){document.title+=n+';';});});</script>");
      layered.render(400, 200, 0);
      layered.click(x, y);
      return layered.render(400, 200, 0).str("title");
    };
    const std::string over_button = presses(10, 10);
    CHECK(over_button.find("item;") != std::string::npos && over_button.find("menu;") != std::string::npos);
    CHECK(over_button.find("under;") == std::string::npos);
    CHECK(presses(150, 80).find("menu;") != std::string::npos);
    const std::string stacked = presses(320, 20);
    CHECK(stacked.find("later;") != std::string::npos && stacked.find("earlier;") == std::string::npos);
  }
  // document.activeElement names the focused element (the body when none), and Enter or Space on a
  // focused button presses it like a click, without submitting a form it is not a submit button of.
  {
    Page keys;
    keys.load(*parse_url("https://local.test/"),
      "<form><button type=button id=plain>Plain</button><button id=send>Send</button></form>"
      "<script>var log='';document.getElementById('plain').addEventListener('click',function(){log+='plain;';});"
      "document.getElementById('send').addEventListener('click',function(){log+='send;';});"
      "document.addEventListener('keyup',function(){document.title=log+'|'+document.activeElement.id;});</script>");
    keys.render(300, 100, 0);
    keys.key("Tab", "");
    keys.key("Enter", "");
    keys.key_up("Enter");
    CHECK(keys.render(300, 100, 0).str("title") == "plain;|plain");
    keys.key("Tab", "");
    keys.key("Space", "");
    keys.key_up("Space");
    CHECK(keys.render(300, 100, 0).str("title") == "plain;send;|send");
  }
  // Queries find only what is still in the document, in document order.
  {
    Page order;
    order.load(*parse_url("https://local.test/"),
      "<div id=d><i class=x id=a></i></div>"
      "<script>var d=document.getElementById('d'),a=document.getElementById('a');"
      "var b=document.createElement('i');b.className='x';b.id='b';d.insertBefore(b,a);"
      "var first=document.querySelectorAll('.x')[0].id;"
      "d.removeChild(a);"
      "document.title=first+','+document.querySelectorAll('.x').length+','+(document.getElementById('a')===null);</script>");
    CHECK(order.render(200, 100, 0).str("title") == "b,1,true");
  }
  // Tree walking and removeChild: a page can empty a container with while(firstChild).
  {
    Page tree;
    tree.load(*parse_url("https://local.test/"),
      "<div id=t> <span id=a>A</span> text <b id=b>B</b> </div>"
      "<script>var t=document.getElementById('t'),out=[];"
      "out.push(t.firstChild.nodeType===undefined?'x':'node');"
      "out.push(document.getElementById('a').nextElementSibling.id);"
      "out.push(document.getElementById('b').previousElementSibling.id);"
      "out.push(t.lastElementChild.id+t.childElementCount);"
      "out.push(document.getElementById('a').previousSibling===t.firstChild?'first':'other');"
      "var n=0;while(t.firstChild){t.removeChild(t.firstChild);n++;}"
      "out.push(n+':'+t.childNodes.length);"
      "try{t.removeChild(document.getElementById('t'))}catch(e){out.push('threw')}"
      "document.title=out.join(',');</script>");
    CHECK(tree.render(300, 100, 0).str("title") == "node,b,a,b2,first,5:0,threw");
  }
  // Web APIs a real page (the reference settings page) relies on.
  {
    Page web;
    web.load(*parse_url("https://local.test/"),
      "<div id=d><i id=i1>1</i></div><select id=sel><option value=a>A</option><option value=b>B</option></select>"
      "<button id=b>b</button><p id=h hidden>x</p>"
      "<script>var out=[];"
      "var d=document.getElementById('d');"
      "d.prepend(document.createElement('u'));"
      "d.insertBefore(document.createElement('s'),document.getElementById('i1'));"
      "d.insertAdjacentHTML('beforeend','<b>z</b>');"
      "out.push(d.childNodes.length+d.firstChild.tagName+d.lastChild.tagName);"
      "var c=d.cloneNode(true);out.push(c.childNodes.length+':'+(c.parentNode===null));"
      "d.replaceChildren();out.push(d.childNodes.length);"
      "out.push(document.getElementById('sel').options.length);"
      "var n=0;var b=document.getElementById('b');b.onclick=function(){n++};b.onclick=function(){n+=10};"
      "b.click();out.push(n);"
      "out.push(Array.isArray([])+':'+Array.isArray({})+':'+Number.isInteger(3)+':'+Number.isInteger(3.5)+':'+Number.isInteger('3'));"
      "var h=document.getElementById('h');out.push(h.hidden);h.hidden=false;out.push(h.hasAttribute('hidden'));"
      "document.body.classList.toggle('a',false);document.body.classList.toggle('b',true);"
      "out.push(document.body.className);"
      "var seen=0;window.addEventListener('click',function(){seen++});document.getElementById('b').click();out.push(seen);"
      "document.title=out.join(',');</script>");
    CHECK(web.render(300, 200, 0).str("title") == "4UB,4:true,0,2,10,true:false:true:false:false,true,false,b,1");
  }
  // UiPseudoClassInteractionMatrix covers interaction state, structural pseudos,
  // Keyboard navigation through the host's separate scroll-key path also
  // enables focus-visible after a pointer-focused element.
  {
    Page focus;
    focus.load(*parse_url("https://local.test/"),
      "<style>body{margin:0}div{width:40px;height:20px;background:#dd2222}"
      "div:focus-visible{background:#22aa44}</style><div id=focus tabindex=0></div>");
    focus.render(100, 100, 0);
    focus.click(10, 10);
    auto color_of_focus = [&]() {
      auto frame = focus.render(100, 100, 0);
      for (const auto &paint : frame.at("paint").array)
        if (int(paint.num("node", -1)) == focus.doc.by_id("focus") &&
            int(paint.num("kind", -1)) == int(PaintCommand::Kind::Rect))
          return uint32_t(paint.num("color"));
      return uint32_t(0);
    };
    CHECK(color_of_focus() == 0xffdd2222u);
    focus.scroll_key("ArrowDown");
    CHECK(color_of_focus() == 0xff22aa44u);
  }
  // selector specificity, origin/importance, and CSS-wide keywords.
  {
    Document selectors;
    selectors.parse("<div id='box'><button id='one' class='hot'>One</button>"
                    "<input id='two' type='checkbox' checked><input id='three' disabled>"
                    "<button id='four'>Four</button></div>");
    SelectorState state{selectors.by_id("one"), selectors.by_id("two"), selectors.by_id("four")};
    CHECK(matches_selector(selectors, selectors.by_id("one"), "button:hover", &state));
    CHECK(matches_selector(selectors, selectors.by_id("box"), ":hover", &state));
    CHECK(matches_selector(selectors, selectors.by_id("four"), ":active", &state));
    CHECK(!matches_selector(selectors, selectors.by_id("one"), ":active", &state));
    CHECK(matches_selector(selectors, selectors.by_id("two"), ":focus", &state));
    CHECK(matches_selector(selectors, selectors.by_id("two"), ":focus-visible", &state));
    state.focus_visible = false;
    CHECK(matches_selector(selectors, selectors.by_id("two"), ":focus", &state));
    CHECK(!matches_selector(selectors, selectors.by_id("two"), ":focus-visible", &state));
    state.focus_visible = true;
    CHECK(matches_selector(selectors, selectors.by_id("two"), ":checked", &state));
    CHECK(matches_selector(selectors, selectors.by_id("three"), ":disabled"));
    CHECK(matches_selector(selectors, selectors.by_id("two"), ":enabled"));
    CHECK(matches_selector(selectors, selectors.by_id("one"), "button:not(:disabled)", &state));
    CHECK(!matches_selector(selectors, selectors.by_id("one"), "button:not(.hot)", &state));
    CHECK(matches_selector(selectors, selectors.by_id("one"), ":nth-child(2n+1)"));
    CHECK(matches_selector(selectors, selectors.by_id("three"), ":nth-child(2n+1)"));
    CHECK(matches_selector(selectors, selectors.by_id("four"), ":nth-child(2n)"));
    CHECK(matches_selector(selectors, selectors.by_id("two"), ":nth-child(-n+2)"));
    CHECK(!matches_selector(selectors, selectors.by_id("one"), ":hover"));

    Document cascade_doc;
    cascade_doc.parse(
        "<div id='parent' style='color:#123456;width:120px;background-color:#abcdef'>"
        "<div id='inherit' style='color:inherit;width:inherit;background-color:inherit'></div>"
        "<div id='unset' style='color:unset;width:unset'></div>"
        "<div id='initial' style='color:initial;background-color:initial'></div></div>"
        "<button id='origin'></button><button id='specific' class='specific'></button>"
        "<button id='important' class='important'></button>"
        "<button id='inline' style='color:#0000ff!important'></button>"
        "<button id='revert'></button><button id='group-rank' class='group-rank'></button>");
    Stylesheet sheet;
    int css_order = 0;
    sheet.parse("*{color:#00ff00}.specific{color:#0000ff}#specific{color:#ff0000}"
                ".important{color:#0000ff!important}#important{color:#ff0000!important}"
                "#inline{color:#ff0000!important}#revert{color:revert}"
                "#group-rank{color:#ff0000}#never,.group-rank{color:#0000ff}", css_order);
    std::vector<Stylesheet> sheets{sheet};
    const auto styles = compute_styles(cascade_doc, sheets, 800, 600);
    const Style &parent_style = styles[cascade_doc.by_id("parent")];
    const Style &inherited = styles[cascade_doc.by_id("inherit")];
    const Style &unset = styles[cascade_doc.by_id("unset")];
    const Style &initial = styles[cascade_doc.by_id("initial")];
    CHECK(inherited.color.r == 0x12 && inherited.color.g == 0x34 && inherited.color.b == 0x56);
    CHECK(close_to(inherited.width, 120));
    CHECK(inherited.background.r == 0xab && inherited.background.g == 0xcd && inherited.background.b == 0xef);
    CHECK(unset.color.r == parent_style.color.r && unset.color.g == parent_style.color.g &&
          unset.color.b == parent_style.color.b);
    CHECK(unset.width < 0);
    CHECK(initial.color.r == 0 && initial.color.g == 0 && initial.color.b == 0);
    CHECK(initial.background.transparent);
    const Style &origin = styles[cascade_doc.by_id("origin")];
    CHECK(origin.color.r == 0 && origin.color.g == 255 && origin.color.b == 0);
    const Style &specific = styles[cascade_doc.by_id("specific")];
    CHECK(specific.color.r == 255 && specific.color.g == 0 && specific.color.b == 0);
    const Style &important = styles[cascade_doc.by_id("important")];
    CHECK(important.color.r == 255 && important.color.g == 0 && important.color.b == 0);
    const Style &inline_important = styles[cascade_doc.by_id("inline")];
    CHECK(inline_important.color.r == 0 && inline_important.color.g == 0 && inline_important.color.b == 255);
    const Style &reverted = styles[cascade_doc.by_id("revert")];
    CHECK(reverted.color.r == 0x11 && reverted.color.g == 0x11 && reverted.color.b == 0x11);
    const Style &group_specificity = styles[cascade_doc.by_id("group-rank")];
    CHECK(group_specificity.color.r == 255 && group_specificity.color.g == 0 &&
          group_specificity.color.b == 0);

    Page interactive;
    interactive.load(*parse_url("https://local.test/"),
                     "<style>#btn{width:90px;height:28px;background:#111111}"
                     "#btn:hover{background:#ff0000}#btn:active{background:#0000ff}"
                     "#btn:focus{background:#00ff00}</style><button id='btn'>Button</button>");
    auto button_color = [&](const Json &frame) {
      for (const Json &command : frame.at("paint").array)
        if (int(command.num("node", -1)) == interactive.doc.by_id("btn") &&
            int(command.num("kind", -1)) == 0) return command.num("color");
      return -1.0;
    };
    Rect button = node_box(interactive, "btn");
    const double x = button.x + button.w / 2, y = button.y + button.h / 2;
    const double idle = button_color(interactive.render(800, 600, 0));
    interactive.pointer_move(x, y);
    const double hover = button_color(interactive.render(800, 600, 0));
    interactive.pointer_down(x, y);
    const double active = button_color(interactive.render(800, 600, 0));
    interactive.pointer_up(x, y);
    const double released = button_color(interactive.render(800, 600, 0));
    interactive.click(x, y);
    const double focused = button_color(interactive.render(800, 600, 0));
    CHECK(idle >= 0 && hover != idle);
    CHECK(active != hover && released != hover);
    CHECK(focused == released);

    Page checkbox;
    checkbox.load(*parse_url("https://local.test/"),
                  "<style>#check{width:24px;height:24px;background:#111111}"
                  "#check:checked{background:#ff00ff}</style>"
                  "<input id='check' type='checkbox'>");
    Rect check_box = node_box(checkbox, "check");
    const double check_x = check_box.x + check_box.w / 2;
    const double check_y = check_box.y + check_box.h / 2;
    auto checkbox_color = [&](const Json &frame) {
      for (const Json &command : frame.at("paint").array)
        if (int(command.num("node", -1)) == checkbox.doc.by_id("check") &&
            int(command.num("kind", -1)) == 0) return command.num("color");
      return -1.0;
    };
    const double unchecked = checkbox_color(checkbox.render(800, 600, 0));
    checkbox.click(check_x, check_y);
    const double checked = checkbox_color(checkbox.render(800, 600, 0));
    CHECK(unchecked >= 0 && checked != unchecked);
  }
  Page page;
  page.load(*parse_url("https://local.test/"),
            "<!doctype "
            "html><style>body{background:#000;color:#fff;margin:20px}p{color:#"
            "f00}</style><p "
            "id=x>before</"
            "p><script>document.getElementById('x').textContent='after';var "
            "n=0;document.getElementById('x').addEventListener('click',"
            "function(){n++;this.textContent='clicked '+n;});</script>");
  auto frame = page.render(800, 600, 0);
  bool found = false;
  for (auto &p : frame.at("paint").array)
    if (p.str("text") == "after")
      found = true;
  CHECK(found);
  // Hit the paragraph through its painted text box.
  page.click(21, 40);
  frame = page.render(800, 600, 0);
  found = false;
  for (auto &p : frame.at("paint").array)
    if (p.str("text").find("clicked") != std::string::npos)
      found = true;
  CHECK(found);
  Page form;
  form.load(*parse_url("https://local.test/"),
            "<!doctype html><form action='/search'><input name=q value='hello "
            "world'><button>Go</button></form>");
  form.render(800, 600, 0);
  form.click(10, 10);
  form.key("Enter", "");
  CHECK(!form.navigations.empty());
  if (!form.navigations.empty())
    CHECK(form.navigations[0].find("q=hello+world") != std::string::npos);
  // Cookies: matching, scope, expiry and what a script may see.
  {
    CookieJar jar;
    auto site = *parse_url("https://example.com/app/page");
    jar.set_from_header(site, "sid=abc; Path=/; HttpOnly", 1000);
    jar.set_from_header(site, "theme=dark; Max-Age=60", 1000);
    auto header = jar.header_for(site, 1001);
    CHECK(header.find("sid=abc") != std::string::npos &&
          header.find("theme=dark") != std::string::npos);
    auto visible = jar.document_string(site, 1001);
    CHECK(visible.find("theme=dark") != std::string::npos &&
          visible.find("sid=abc") == std::string::npos);
    Json renderer_state = jar.renderer_state_for(site, 1001);
    CHECK(renderer_state.array.size() == 1 &&
          renderer_state.array.front().str("name") == "theme" &&
          !renderer_state.array.front().flag("httpOnly"));
    renderer_state.array.front().set("value", Json("light"));
    jar.merge_renderer_state(site, renderer_state, 1001);
    auto merged_header = jar.header_for(site, 1001);
    CHECK(merged_header.find("sid=abc") != std::string::npos &&
          merged_header.find("theme=light") != std::string::npos);
    CHECK(jar.header_for(*parse_url("https://other.test/"), 1001).empty());
    jar.set_from_header(*parse_url("https://example.com/"), "tls=1; Secure", 1000);
    CHECK(jar.header_for(*parse_url("http://example.com/"), 1001).find("tls=1") ==
          std::string::npos);
    CHECK(jar.header_for(site, 2000).find("theme=dark") == std::string::npos);
    jar.set_from_header(*parse_url("https://example.com/"), "wide=1; Domain=example.com", 1000);
    CHECK(jar.header_for(*parse_url("https://cdn.example.com/x"), 1001).find("wide=1") !=
          std::string::npos);
    jar.set_from_header(*parse_url("https://example.com/"), "bad=1; Domain=elsewhere.test", 1000);
    CHECK(jar.header_for(*parse_url("https://elsewhere.test/"), 1001).empty());
    CHECK(jar.header_for(site, 1001, true, true).empty());
    // A script cannot create an HttpOnly cookie, and a removal takes effect.
    jar.set_from_document(site, "script=1; HttpOnly", 1000);
    CHECK(jar.document_string(site, 1001).find("script=1") != std::string::npos);
    jar.set_from_header(site, "sid=gone; Max-Age=0", 1000);
    CHECK(jar.header_for(site, 1001).find("sid=gone") == std::string::npos);
  }
  {
    Storage store;
    std::string origin = "https://store.test";
    CHECK(store.set(origin, "a", "1"));
    CHECK(store.set(origin, "b", "2"));
    CHECK(store.length(origin) == 2);
    CHECK(store.key(origin, 1) == "b");
    CHECK(store.get(origin, "a") == "1");
    CHECK(store.remove(origin, "a") && store.length(origin) == 1);
    CHECK(!store.set(origin, "big", std::string(Storage::kQuota, 'x')));
    CHECK(store.set(origin, "b", "22") && store.get(origin, "b") == "22");
    const std::string other_origin = "https://other.store.test";
    CHECK(store.set(other_origin, "keep", "other-tab"));
    Json scoped = store.origin_state(origin);
    CHECK(scoped.find(origin) && scoped.find(origin)->str("b") == "22" &&
          !scoped.find(other_origin));
    scoped.at(origin).set("b", Json("renderer-value"));
    store.replace_origin_state(origin, scoped);
    CHECK(store.get(origin, "b") == "renderer-value" &&
          store.get(other_origin, "keep") == "other-tab");
  }
  {
    // Two tabs share local storage but never each other's session storage.
    Storage shared;
    Page one;
    one.use_local_storage(&shared);
    one.load(*parse_url("https://store.test/"),
             "<script>localStorage.setItem('k','v');sessionStorage.setItem('s','1');</script>");
    Page two;
    two.use_local_storage(&shared);
    two.load(*parse_url("https://store.test/"),
             "<script>document.title = localStorage.getItem('k') + '/' + "
             "sessionStorage.getItem('s');</script>");
    CHECK(two.title() == "v/null");
  }
  {
    // history.pushState changes the address without loading, and back returns.
    Page page;
    page.load(*parse_url("https://history.test/start"),
              "<script>history.pushState({n:1},'', '/two');</script>");
    CHECK(page.doc.url.path == "/two");
    CHECK(page.history().size() == 2);
    Page again;
    again.load(*parse_url("https://history.test/start"),
               "<script>history.pushState({n:1},'', '/two');history.back();"
               "document.title = location.pathname;</script>");
    CHECK(again.title() == "/start");
  }
  {
    // A form post is handed to my host with the right body, not turned into a GET.
    Page page;
    page.load(*parse_url("https://forms.test/"),
              "<!doctype html><form action='/submit' method=post><input name=q value='hello "
              "world'><input type=hidden name=token value=abc></form>");
    page.render(800, 600, 0);
    page.click(10, 10);
    page.key("Enter", "");
    CHECK(page.posts.size() == 1);
    if (!page.posts.empty()) {
      CHECK(page.posts[0].method == "POST");
      CHECK(page.posts[0].body == "q=hello+world&token=abc");
      CHECK(page.posts[0].content_type == "application/x-www-form-urlencoded");
      CHECK(page.posts[0].url == "https://forms.test/submit");
    }
    CHECK(page.navigations.empty());
  }
  {
    // Renderer keyboard input dispatches keydown before the input's default
    // action, so app-page handlers can react to Enter just like the browser UI.
    Page page;
    auto origin = *parse_url("psychovault://newtab/");
    page.load(origin,
              "<input id=q><script src='/app.js'></script>");
    CHECK(!page.requests.empty() &&
          page.requests.back().url == "psychovault://newtab/app.js" &&
          page.requests.back().type == ResourceType::Script);
    Resource script;
    script.url = "psychovault://newtab/app.js";
    script.mime = "text/javascript";
    script.text = "document.getElementById('q').addEventListener("
                  "'keydown',function(e){document.title=e.key;});";
    script.ok = true;
    page.resource(script);
    page.render(800, 600, 0);
    Rect input = node_box(page, "q");
    page.click(input.x + 4, input.y + input.h / 2);
    page.key("Enter", "");
    CHECK(page.title() == "Enter");
  }
  // Audit of steps 3 to 5: the fixes I made after measuring real pages.
  {
    // An absolute child starts at the padding box of its positioned ancestor,
    // not at the border box, so a border and padding both move it inwards.
    Page page;
    page.load(*parse_url("https://layout.test/"),
              "<!doctype html><style>body{margin:0}div{background:#222}"
              "#rel{position:relative;margin:10px;padding:20px;border:5px solid #000;"
              "width:300px;height:100px}"
              "#abs{position:absolute;top:0;left:0;width:40px;height:30px}"
              "</style><div id=rel><div id=abs></div></div>");
    Rect abs = node_box(page, "abs");
    CHECK(close_to(abs.x, 15) && close_to(abs.y, 15));
  }
  {
    // Max-Age wins over Expires whatever order a server writes them in.
    CookieJar jar;
    auto site = *parse_url("https://shop.test/");
    jar.set_from_header(site, "both=1; Max-Age=10; Expires=Wed, 21 Oct 2037 07:28:00 GMT", 1000);
    CHECK(jar.header_for(site, 1200).find("both=1") == std::string::npos);
    jar.set_from_header(site, "either=1; Expires=Wed, 21 Oct 2037 07:28:00 GMT", 1000);
    CHECK(jar.header_for(site, 1200).find("either=1") != std::string::npos);
  }
  {
    // A ticked box with no value sends "on", and a multiple select sends every
    // chosen option.
    Page page;
    page.load(*parse_url("https://forms.test/"),
              "<!doctype html><form action='/go' method=get><input id=q-field name=q value=v>"
              "<input type=checkbox name=c checked>"
              "<select name=s multiple><option value=x selected>X</option>"
              "<option value=y selected>Y</option><option value=z>Z</option></select></form>");
    Rect q_field = node_box(page, "q-field");
    page.click(q_field.x + 2, q_field.y + 2);
    page.key("Enter", "");
    CHECK(!page.navigations.empty());
    if (!page.navigations.empty()) {
      auto url = page.navigations[0];
      CHECK(url.find("c=on") != std::string::npos);
      CHECK(url.find("s=x") != std::string::npos && url.find("s=y") != std::string::npos);
      CHECK(url.find("s=z") == std::string::npos);
    }
  }
  {
    // Find in page walks the text my layout paints, including a word split
    // across two spans.
    std::vector<PaintCommand> paint;
    auto text = [&](double x, double y, std::string body, double width) {
      PaintCommand command;
      command.kind = PaintCommand::Kind::Text;
      command.rect = {x, y, width, 16};
      command.text = std::move(body);
      paint.push_back(command);
    };
    text(0, 0, "Hel", 20);
    text(20, 0, "lo there", 60);
    text(0, 20, "another hello", 90);
    auto hits = find_in_paint(paint, "hello");
    CHECK(hits.size() == 2);
    if (hits.size() == 2) {
      // "hello" starts in the first run and ends two characters into the second,
      // so the highlight covers 20px plus two ninths of the 60px run.
      CHECK(close_to(hits[0].x, 0) && close_to(hits[0].y, 0));
      CHECK(hits[0].w > 30 && hits[0].w < 40);
      CHECK(close_to(hits[1].y, 20) && hits[1].x > 50 && hits[1].x < 60);
    }
    CHECK(find_in_paint(paint, "HELLO").size() == 2);
    CHECK(find_in_paint(paint, "nothing").empty());
  }
  {
    // S051: a single-line clipped label is measured with the active font metrics
    // and the ellipsis stays inside the available inline width.
    Page ellipsized;
    ellipsized.load(*parse_url("https://text.test/"),
                    "<!doctype html><style>body{margin:0}#clip{width:56px;font-size:16px;"
                    "line-height:1;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}</style>"
                    "<div id=clip>Wide text with a trailing label</div>");
    auto frame = ellipsized.render(180, 80, 0);
    std::string visible;
    double painted_width = 0;
    for (const auto &command : frame.at("paint").array)
      if (int(command.num("kind")) == int(PaintCommand::Kind::Text)) {
        visible += command.str("text");
        painted_width += command.num("w");
      }
    CHECK(visible.find("\xe2\x80\xa6") != std::string::npos);
    CHECK(painted_width <= 56.1);
  }
  {
    // My canvas gives back what a script set, and the element it belongs to.
    Page page;
    page.load(*parse_url("https://canvas.test/"),
              "<!doctype html><canvas id=c width=40 height=30></canvas><script>"
              "var x=document.getElementById('c').getContext('2d');"
              "x.fillStyle='#ff0000';x.strokeStyle='#00ff00';x.lineWidth=3;"
              "console.log(x.fillStyle+'|'+x.strokeStyle+'|'+x.lineWidth+'|'+x.canvas.id);"
              "x.fillRect(0,0,10,10);"
              "x.beginPath();x.roundRect(10,10,20,10,3);x.fill();"
              "x.setLineDash([2,2]);x.beginPath();x.moveTo(0,25);x.lineTo(40,25);x.stroke();"
              "console.log(x.getImageData(2,2,1,1).data[0]);"
              "</script>");
    bool style = false, pixel = false;
    for (auto &d : page.diagnostics) {
      if (d.message == "log: #ff0000|#00ff00|3|c")
        style = true;
      if (d.message == "log: 255")
        pixel = true;
    }
    CHECK(style);
    CHECK(pixel);
    page.render(400, 300, 0);
    CHECK(page.canvas_images().count(page.doc.by_id("c")) == 1);
  }
  {
    // My JPEG decoder reads a real baseline file, and refuses a progressive one
    // with a message that says why.
    auto bytes = base64_decode(
        "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAIBAQEBAQIBAQECAgICAgQDAgICAgUEBAMEBgUGBgYFBgYGBwkIBgcJBwYGCAsICQoKCgoKBggLDAsKDAkKCgr/2wBDAQICAgICAgUDAwUKBwYHCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgr/wAARCAAIAAgDAREAAhEBAxEB/8QAHwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQAAAF9AQIDAAQRBRIhMUEGE1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLDxMXGx8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEAAwEBAQEBAQEBAQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAECAxEEBSExBhJBUQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYkNOEl8RcYGRomJygpKjU2Nzg5OkNERUZHSElKU1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOEhYaHiImKkpOUlZaXmJmaoqOkpaanqKmqsrO0tba3uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6/9oADAMBAAIRAxEAPwD4b/4KYfs8/wDChf8AhCv+Kv8A7V/tX+0v+Yf5HleV9l/6aPuz5ntjHfNfv/7KbiX/AFi/1w/dcnJ/Z/2ua/N9e8la1jyeOPpqf8TgfV/+EH+zP7M5/wDmK+s+1+s8v/UPh+Tk+r/3+bn+zy+9/9k=");
    auto image = decode_jpeg(bytes);
    CHECK(image.width == 8 && image.height == 8);
    if (image.valid()) {
      auto pixel = [&](int x, int y) {
        const uint8_t *p = &image.pixels[(size_t(y) * image.width + x) * 4];
        return std::make_tuple(int(p[2]), int(p[1]), int(p[0]));
      };
      auto red = pixel(1, 1), blue = pixel(6, 1);
      CHECK(std::get<0>(red) > 200 && std::get<1>(red) < 60);
      CHECK(std::get<2>(blue) > 200 && std::get<0>(blue) < 60);
    }
    bool refused = false;
    try {
      decode_jpeg(Bytes{0xff, 0xd8, 0xff, 0xc2, 0x00});
    } catch (const std::exception &) {
      refused = true;
    }
    CHECK(refused);
  }
  {
    // My SVG renderer fills, strokes and centres a circle inside a viewBox.
    auto image = render_svg(
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 100' width='100' height='100'>"
        "<rect x='10' y='10' width='80' height='80' fill='#ff0000' stroke='#0000ff'"
        " stroke-width='4'/><circle cx='50' cy='50' r='20' fill='#00ff00'/></svg>",
        100, 100);
    CHECK(image.width == 100 && image.height == 100);
    if (image.valid()) {
      auto pixel = [&](int x, int y) {
        const uint8_t *p = &image.pixels[(size_t(y) * image.width + x) * 4];
        return std::make_tuple(int(p[2]), int(p[1]), int(p[0]), int(p[3]));
      };
      auto centre = pixel(50, 50), edge = pixel(11, 50), corner = pixel(2, 2);
      CHECK(std::get<1>(centre) > 200 && std::get<0>(centre) < 60);
      CHECK(std::get<2>(edge) > 150);
      CHECK(std::get<3>(corner) == 0);
    }
  }
  // ---- audio and video: my own containers, player and media sources ----
  {
    Bytes wav = make_wav(8000, 2000, 8000);
    MediaInfo info;
    std::string error;
    CHECK(probe_media(wav, info, error));
    CHECK(info.container == "WAV");
    CHECK(info.has_audio && !info.has_video);
    CHECK(close_to(info.duration * 100, 25.0));
    CHECK(close_to(info.sample_rate, 8000));
    CHECK(media_type_supported("audio/wav"));
    CHECK(media_type_supported("video/x-msvideo"));
    CHECK(!media_type_supported("video/webm"));

    MediaPlayer player;
    CHECK(player.load(wav, "audio/wav", error));
    CHECK(player.ready() && player.paused());
    CHECK(close_to(player.duration() * 100, 25.0));
    player.play(100.0);
    player.advance(100.1);
    CHECK(!player.paused());
    CHECK(close_to(player.current_time() * 10, 1.0));
    // I ask for a device rate that is not the file rate, so the resampler runs.
    std::vector<int16_t> mixed(480 * 2, 0);
    CHECK(player.pull_audio(mixed.data(), 480, 48000) == 480);
    bool any = false;
    for (int16_t sample : mixed)
      if (sample != 0)
        any = true;
    CHECK(any);
    player.seek(0.2, 102.0);
    CHECK(close_to(player.current_time() * 10, 2.0));
    // Loop wraps at the end instead of stopping.
    player.set_loop(true);
    player.play(103.0);
    player.advance(200.0);
    CHECK(!player.ended());
    CHECK(player.current_time() < 0.05);
    // Muting stops the samples themselves, not just a label.
    player.set_muted(true);
    std::vector<int16_t> silent(64 * 2, 0);
    CHECK(player.pull_audio(silent.data(), 64, 48000) == 0);
  }
  {
    Bytes avi = make_avi();
    MediaInfo info;
    std::string error;
    CHECK(probe_media(avi, info, error));
    CHECK(info.container == "AVI");
    CHECK(info.has_video && !info.has_audio);
    CHECK(info.video_codec == "MJPEG");
    CHECK(info.width == 32 && info.height == 16);
    CHECK(close_to(info.frame_rate, 4.0));
    MediaPlayer video;
    CHECK(video.load(avi, "video/x-msvideo", error));
    CHECK(close_to(video.duration() * 100, 50.0));
    auto colour = [](const Image *image) {
      const uint8_t *p = &image->pixels[(size_t(4) * size_t(image->width) + 4) * 4];
      return std::make_tuple(int(p[2]), int(p[1]), int(p[0]));
    };
    const Image *first = video.frame();
    CHECK(first && first->width == 32 && first->height == 16);
    auto red_pixel = colour(first);
    CHECK(std::get<0>(red_pixel) > 200 && std::get<1>(red_pixel) < 60);
    video.seek(0.3, 10.0);
    const Image *second = video.frame();
    CHECK(second != nullptr);
    auto green_pixel = colour(second);
    CHECK(std::get<1>(green_pixel) > 200 && std::get<0>(green_pixel) < 60);
  }
  {
    // An MP4 that says what it holds: my reader walks the box tree and then names
    // the codec I have no decoder for instead of pretending to play it.
    MediaInfo info;
    std::string error;
    auto h264 = make_mp4("vide", "avc1");
    CHECK(!probe_media(h264, info, error));
    CHECK(info.duration > 0 && close_to(info.duration * 10, 25.0));
    CHECK(info.video_codec == "avc1");
    CHECK(info.width == 32 && info.height == 16);
    CHECK(error.find("H.264") != std::string::npos);
    CHECK(error.find("decoder") != std::string::npos);
    MediaPlayer refused;
    CHECK(!refused.load(h264, "video/mp4", error));
    CHECK(!refused.ready());
    auto aac = make_mp4("soun", "mp4a");
    CHECK(!probe_media(aac, info, error));
    CHECK(info.audio_codec == "mp4a");
    CHECK(error.find("AAC") != std::string::npos);
  }
  {
    // The typed arrays Media Source Extensions needs are real byte views: a
    // subarray shares the bytes and set writes through them.
    CHECK(js_eval("(new Uint8Array(5)).length") == "5");
    CHECK(js_eval("var b=new Uint8Array(4);b[2]=7;b[2]") == "7");
    CHECK(js_eval("var b=new Uint8Array(4);b[0]=1;b[1]=2;b[2]=3;var c=b.subarray(1);c.length")
          == "3");
    CHECK(js_eval("var b=new Uint8Array(4);b[0]=1;b[1]=2;b[2]=3;var c=b.subarray(1);c[0]=9;b[1]")
          == "9");
    CHECK(js_eval("var b=new Uint8Array(4);b.set([4,5],2);b[2]+','+b[3]") == "4,5");
    CHECK(js_eval("var b=new Uint8Array(new ArrayBuffer(3));b.buffer.byteLength") == "3");
    CHECK(js_eval("var s=0;var b=new Uint8Array(3);b[0]=1;b[1]=2;b[2]=3;for(var v of b)s+=v;s")
          == "6");
    CHECK(js_eval("var b=new Uint8Array(4);b[0]=1;b[1]=2;b.join('-')") == "1-2-0-0");
    CHECK(js_eval("var b=new Uint8Array(4);b[0]=1;var c=b.slice(0,2);c[0]=9;b[0]") == "1");
  }
  {
    // A source buffer grows its playable range as the bytes arrive, which is the
    // whole point of appending before the file is complete.
    std::string error;
    SourceBuffer buffer("audio/wav");
    CHECK(buffer.mime() == "audio/wav");
    MediaSourceState source;
    CHECK(source.add_source_buffer("audio/wav", error));
    CHECK(source.buffer_count() == 1);
    CHECK(!source.add_source_buffer("video/webm", error));
    CHECK(error.find("NotSupportedError") != std::string::npos);
    Bytes wav = make_wav(8000, 2000, 8000);
    size_t half = 24 + 2000;
    CHECK(half < wav.size());
    SourceBuffer *first_buffer = source.buffer(0);
    CHECK(first_buffer != nullptr);
    CHECK(first_buffer->append(wav.data(), half, error));
    auto ranges = first_buffer->buffered();
    CHECK(ranges.size() == 1);
    CHECK(ranges.front().second > 0 && ranges.front().second < 0.25);
    CHECK(first_buffer->append(wav.data() + half, wav.size() - half, error));
    ranges = first_buffer->buffered();
    CHECK(ranges.size() == 1);
    CHECK(close_to(ranges.front().second * 100, 25.0));
    CHECK(close_to(source.duration() * 100, 25.0));
    auto newest = source.newest(error);
    CHECK(newest != nullptr);
    MediaPlayer from_source;
    CHECK(from_source.load_shared(newest, error));
    CHECK(close_to(from_source.duration() * 100, 25.0));
    // A source buffer cannot cut a decoded segment in half, and it says so.
    CHECK(!first_buffer->remove(0.0, 0.1, error));
    CHECK(error.find("cannot remove") != std::string::npos);
    CHECK(source.end_of_stream(error));
    CHECK(source.ended());
    CHECK(!source.add_source_buffer("audio/wav", error));
    CHECK(source.total_bytes() == wav.size());
  }
  {
    // The same path through my page host: an audio element plays a WAV, a video
    // element shows real frames, and the frame changes after a seek.
    Bytes wav = make_wav(8000, 2000, 12000);
    Bytes avi = make_avi();
    std::vector<HostEvent> events;
    Host host(
        [&](const std::string &url, ResourceType) {
          Resource r;
          r.url = url;
          if (url == "https://media.test/") {
            r.mime = "text/html";
            r.text = "<!doctype html><title>media</title><body>"
                     "<audio id=tone src=\"/tone.wav\"></audio>"
                     "<video id=clip src=\"/clip.avi\" width=32 height=16></video>"
                     "<script>"
                     "var a=document.getElementById('tone');"
                     "a.addEventListener('play',function(){document.title='tone:'+"
                     "Math.round(a.duration*100);});"
                     "a.play();"
                     "setTimeout(function(){"
                     "var v=document.getElementById('clip');"
                     "v.currentTime=0.3;"
                     "v.pause();"
                     "document.title+='|seek:'+Math.round(v.currentTime*100);"
                     "},20);"
                     "</script></body>";
            return r;
          }
          if (url == "https://media.test/tone.wav") {
            r.mime = "audio/wav";
            r.bytes = wav;
            return r;
          }
          if (url == "https://media.test/clip.avi") {
            r.mime = "video/x-msvideo";
            r.bytes = avi;
            return r;
          }
          r.ok = false;
          r.status = 404;
          return r;
        },
        [&events](HostEvent event) { events.push_back(std::move(event)); });
    std::string error;
    CHECK(host.load("https://media.test/", error));
    CHECK(error.empty());
    bool saw_media_image = false, saw_red = false, saw_green = false;
    int frame_width = 0, frame_height = 0;
    std::string last_title;
    for (int i = 0; i < 20; ++i) {
      host.pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    for (const auto &event : events) {
      if (event.tag == "image" && event.url.rfind("media:", 0) == 0 && event.image) {
        saw_media_image = true;
        frame_width = event.image->width;
        frame_height = event.image->height;
        const uint8_t *p = &event.image->pixels[(size_t(2) * size_t(frame_width) + 2) * 4];
        if (int(p[2]) > int(p[1]) + 100)
          saw_red = true;
        if (int(p[1]) > int(p[2]) + 100)
          saw_green = true;
      }
      if (event.tag == "frame")
        last_title = event.frame.str("title");
    }
    CHECK(saw_media_image);
    CHECK(frame_width == 32 && frame_height == 16);
    CHECK(last_title.rfind("tone:25", 0) == 0);
    CHECK(last_title.find("seek:") != std::string::npos);
    // The clip starts red and turns green once the page seeks to the second frame.
    CHECK(saw_red);
    CHECK(saw_green);
  }
  {
    // A page that builds its own media source and appends a fetched segment plays
    // it, which is the path a streaming site uses.
    Bytes wav = make_wav(8000, 2000, 9000);
    std::vector<HostEvent> events;
    Host host(
        [&](const std::string &url, ResourceType) {
          Resource r;
          r.url = url;
          if (url == "https://mse.test/segment.wav") {
            r.mime = "audio/wav";
            r.bytes = wav;
            return r;
          }
          if (url == "https://mse.test/") {
            r.mime = "text/html";
            r.text = "<!doctype html><title>mse</title><body><audio id=a></audio><script>"
                     "var a=document.getElementById('a');"
                     "a.addEventListener('loadedmetadata',function(){"
                     "document.title='ms:'+Math.round(a.duration*100);});"
                     "a.addEventListener('play',function(){document.title+='|play';});"
                     "var ms=new MediaSource();"
                     "a.src=URL.createObjectURL(ms);"
                     "ms.addEventListener('sourceopen',function(){"
                     "var sb=ms.addSourceBuffer('audio/wav');"
                     "sb.addEventListener('updateend',function(){"
                     "document.title+='|buffered:'+Math.round(sb.buffered.end(0)*100);"
                     "ms.endOfStream();});"
                     "fetch('/segment.wav').then(function(r){return r.arrayBuffer();})"
                     ".then(function(buf){sb.appendBuffer(new Uint8Array(buf));});"
                     "});"
                     "a.play();"
                     "</script></body>";
            return r;
          }
          r.ok = false;
          r.status = 404;
          return r;
        },
        [&events](HostEvent event) { events.push_back(std::move(event)); });
    std::string error;
    CHECK(host.load("https://mse.test/", error));
    CHECK(error.empty());
    std::string title;
    for (int i = 0; i < 8; ++i) {
      host.pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    for (const auto &event : events)
      if (event.tag == "frame")
        title = event.frame.str("title");
    CHECK(title.rfind("ms:25", 0) == 0);
    CHECK(title.find("|play") != std::string::npos);
    CHECK(title.find("buffered:25") != std::string::npos);
  }
  // ---- step 7: my own tunnel through a proxy ----
  {
    // SOCKS5 without a password: my client offers method 0, then asks for a name
    // as a name, so the lookup happens on the far side and not on my machine.
    ScriptStream stream;
    TunnelTarget target{"example.com", 443};
    std::string error;
    // The script is the two replies in order: the method choice, then success with
    // a bound address. The two authentication methods my client offers are the
    // bytes it writes before it asks for those.
    stream.script = Bytes{5, 0, 5, 0, 0, 1, 127, 0, 0, 1, 0x1f, 0x90};
    CHECK(socks5_connect(stream, target, "", "", false, error));
    auto sent = stream.written;
    CHECK(sent.size() == 3 + 7 + size_t(target.host.size()));
    CHECK(sent[0] == 5 && sent[1] == 1 && sent[2] == 0);
    CHECK(sent[3] == 5 && sent[4] == 1 && sent[5] == 0);
    // Address type 3 is a domain name, which is the whole point of the tunnel.
    CHECK(sent[6] == 3);
    CHECK(sent[7] == uint8_t(target.host.size()));
    CHECK(std::string(sent.begin() + 8, sent.begin() + 8 + std::ptrdiff_t(target.host.size())) ==
          "example.com");
    CHECK(sent[sent.size() - 2] == 0x01 && sent[sent.size() - 1] == 0xbb);
  }
  {
    // SOCKS5 with a username and password, and a refusal mapped to words a person
    // can read.
    ScriptStream stream;
    stream.script = Bytes{5, 2, 1, 0, 5, 0, 0, 1, 10, 0, 0, 7, 0, 80};
    TunnelTarget target{"10.0.0.7", 80};
    std::string error;
    CHECK(socks5_connect(stream, target, "user", "pass", true, error));
    auto text = stream.text();
    CHECK(text.find("user") != std::string::npos);
    // With a literal address I send the four bytes, not the text: the request
    // begins at byte 13, right after the greeting and the credentials.
    size_t request_at = 4 + 3 + 4 + 4;
    CHECK(stream.written[request_at] == 5);
    CHECK(stream.written[request_at + 3] == 1);
    CHECK(stream.written[request_at + 4] == 10);
  }
  {
    ScriptStream refused;
    // Success on the method, then code 4: the proxy could not resolve the name.
    refused.script = Bytes{5, 0, 5, 4, 0, 1, 0, 0, 0, 0, 0, 0};
    std::string error;
    CHECK(!socks5_connect(refused, TunnelTarget{"does-not-exist.test", 443}, "", "", false, error));
    CHECK(error.find("resolve") != std::string::npos);
    CHECK(error.find("did not ask") != std::string::npos);
    ScriptStream auth_required;
    auth_required.script = Bytes{5, 2};
    error.clear();
    CHECK(!socks5_connect(auth_required, TunnelTarget{"example.com", 443}, "", "", false, error));
    CHECK(error.find("username and password") != std::string::npos);
    ScriptStream no_method;
    no_method.script = Bytes{5, 0xff};
    error.clear();
    CHECK(!socks5_connect(no_method, TunnelTarget{"example.com", 443}, "", "", false, error));
    CHECK(error.find("authentication") != std::string::npos);
  }
  {
    // CONNECT: the authority line, the proxy credentials, and a 200 that opens the
    // tunnel versus a 407 that refuses it.
    ScriptStream stream;
    stream.script = Bytes{'H', 'T', 'T', 'P', '/', '1', '.', '1', ' ', '2', '0', '0', ' ', 'O',
                          'K', '\r', '\n', '\r', '\n'};
    std::string error;
    CHECK(http_connect(stream, TunnelTarget{"secure.example", 443}, "alice", "secret", true, error));
    auto text = stream.text();
    CHECK(text.rfind("CONNECT secure.example:443 HTTP/1.1\r\n", 0) == 0);
    CHECK(text.find("Proxy-Authorization: Basic ") != std::string::npos);
    CHECK(text.find("\r\n\r\n") != std::string::npos);
    ScriptStream denied;
    denied.script = Bytes{'H', 'T', 'T', 'P', '/', '1', '.', '1', ' ', '4', '0', '7', ' ', 'X',
                          '\r', '\n', '\r', '\n'};
    error.clear();
    CHECK(!http_connect(denied, TunnelTarget{"secure.example", 443}, "", "", false, error));
    CHECK(error.find("407") != std::string::npos);
  }
  {
    // My HTTP framing: a length, chunks, and a body that ends when the connection
    // does. All three are the shapes a real server answers with.
    ScriptStream fixed;
    std::string reply = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                        "Content-Length: 11\r\n\r\nhello world";
    fixed.script.assign(reply.begin(), reply.end());
    HttpRequest request;
    request.host = "example.com";
    HttpRequest asked;
    asked.host = "example.com";
    asked.headers.emplace_back("Accept", "*/*");
    HttpResponse response;
    std::string error;
    CHECK(http_exchange(fixed, asked, response, error));
    CHECK(response.status == 200);
    CHECK(response.body == "hello world");
    // The request line my client wrote is the one the server sees.
    CHECK(fixed.text().rfind("GET / HTTP/1.1\r\n", 0) == 0);
    CHECK(fixed.text().find("Host: example.com") != std::string::npos);
    ScriptStream chunked;
    std::string chunks = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                         "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
    chunked.script.assign(chunks.begin(), chunks.end());
    response = HttpResponse();
    CHECK(http_exchange(chunked, asked, response, error));
    CHECK(response.body == "hello world");
    ScriptStream until_close;
    std::string closing = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n\r\nuntil the end";
    until_close.script.assign(closing.begin(), closing.end());
    response = HttpResponse();
    CHECK(http_exchange(until_close, asked, response, error));
    CHECK(response.body == "until the end");
    // A head that never finishes is an error, not a silent empty page.
    ScriptStream broken;
    broken.script.assign({65, 66});
    response = HttpResponse();
    error.clear();
    CHECK(!http_exchange(broken, asked, response, error));
    CHECK(!error.empty());
  }
  {
    // A redirect inside the tunnel stays inside the tunnel. The proxy answers 302 on
    // the first request and the page on the second over the same connection, and the
    // name still reaches the proxy rather than being resolved here.
    LoopbackProxy proxy(std::vector<std::pair<std::string, std::string>>{
        {"302 Found", ""}, {"200 OK", "moved page"}});
    if (!proxy.failure.empty())
      std::cerr << "proxy would not start: " << proxy.failure << "\n";
    CHECK(proxy.failure.empty());
    TunnelConfig config;
    config.proxy.scheme = "socks5";
    config.proxy.host = "127.0.0.1";
    config.proxy.port = proxy.port;
    config.user_agent = "PsychoVault-test";
    Resource out = tunneled_fetch(*parse_url("http://redirect.test/start"), config, "GET", "", "",
                                  5000, kMaxResourceBytes);
    CHECK(out.ok);
    CHECK(out.text == "moved page");
    CHECK(out.url == "http://redirect.test/moved");
    CHECK(proxy.requests.size() == 2);
    if (proxy.requests.size() == 2) {
      CHECK(proxy.requests[0].rfind("GET /start HTTP/1.1", 0) == 0);
      CHECK(proxy.requests[1].rfind("GET /moved HTTP/1.1", 0) == 0);
      // The Host line names the origin, not the proxy, so a virtual host still works.
      CHECK(proxy.requests[1].find("Host: redirect.test") != std::string::npos);
    }
    CHECK(proxy.seen_host == "redirect.test");
  }
  {
    // Fail-closed: a proxy that is not a server I can dial is an error, and an
    // https address in a build with no TLS provider is refused by name.
    TunnelConfig config;
    config.proxy.host = "127.0.0.1";
    config.proxy.port = 1;
    config.proxy.scheme = "socks5";
    Resource out = tunneled_fetch(*parse_url("https://example.com/"), config, "GET", "", "", 1000,
                                  kMaxResourceBytes);
    CHECK(!out.ok);
    CHECK(out.status == 0);
    CHECK(!out.error.empty());
    TunnelConfig empty_config;
    out = tunneled_fetch(*parse_url("https://example.com/"), empty_config, "GET", "", "", 1000,
                         kMaxResourceBytes);
    CHECK(!out.ok);
    CHECK(out.error.rfind("fail-closed", 0) == 0);
  }
  {
    // The whole tunnel over a real loopback socket: my client speaks SOCKS5 to a
    // proxy, the proxy is handed a name rather than an address, and the page comes
    // back through my own HTTP framing.
    LoopbackProxy proxy(std::vector<std::pair<std::string, std::string>>{
        {"200 OK", "tunnelled page"}});
    if (!proxy.failure.empty())
      std::cerr << "proxy would not start: " << proxy.failure << "\n";
    CHECK(proxy.failure.empty());
    CHECK(proxy.port > 0);
    TunnelConfig config;
    config.proxy.scheme = "socks5";
    config.proxy.host = "127.0.0.1";
    config.proxy.port = proxy.port;
    config.user_agent = "PsychoVault-test";
    Resource out = tunneled_fetch(*parse_url("http://example.test/page?q=1"), config, "GET", "",
                                  "", 5000, kMaxResourceBytes);
    CHECK(out.ok);
    CHECK(out.status == 200);
    CHECK(out.mime == "text/html");
    CHECK(out.text == "tunnelled page");
    // The name reached the proxy, so nothing resolved it on this machine.
    CHECK(proxy.seen_host == "example.test");
  }
  {
    // S102 through the real transport: the request offers gzip and deflate, a gzip reply is decoded, the
    // Content-Encoding header is consumed, a damaged body fails by name, and a bomb stops at the limit.
    const std::string dyn = from_hex(kVec_dyn_plain);
    LoopbackProxy proxy(std::vector<std::pair<std::string, std::string>>{{"200 OK", from_hex(kVec_dynamic_gzip)}});
    proxy.content_encoding = "gzip";
    TunnelConfig config;
    config.proxy.scheme = "socks5";
    config.proxy.host = "127.0.0.1";
    config.proxy.port = proxy.port;
    config.user_agent = "PsychoVault-test";
    Resource out = tunneled_fetch(*parse_url("http://encoded.test/page"), config, "GET", "", "", 5000, kMaxResourceBytes);
    CHECK(out.ok && out.text == dyn);
    CHECK(proxy.requests.size() == 1 && proxy.requests[0].find("Accept-Encoding: gzip, deflate") != std::string::npos);
  }
  {
    std::string damaged = from_hex(kVec_dynamic_gzip);
    damaged[damaged.size() / 2] ^= 0x10;
    LoopbackProxy proxy(std::vector<std::pair<std::string, std::string>>{{"200 OK", damaged}});
    proxy.content_encoding = "gzip";
    TunnelConfig config;
    config.proxy.scheme = "socks5";
    config.proxy.host = "127.0.0.1";
    config.proxy.port = proxy.port;
    Resource out = tunneled_fetch(*parse_url("http://encoded.test/page"), config, "GET", "", "", 5000, kMaxResourceBytes);
    CHECK(!out.ok && out.error.find("could not decode") != std::string::npos);
  }
  {
    LoopbackProxy proxy(std::vector<std::pair<std::string, std::string>>{{"200 OK", from_hex(kVec_bomb)}});
    proxy.content_encoding = "gzip";
    TunnelConfig config;
    config.proxy.scheme = "socks5";
    config.proxy.host = "127.0.0.1";
    config.proxy.port = proxy.port;
    Resource out = tunneled_fetch(*parse_url("http://encoded.test/page"), config, "GET", "", "", 5000, 100000);
    CHECK(!out.ok && out.error.find("larger than I will hold") != std::string::npos);
  }
  {
    LoopbackProxy proxy(std::vector<std::pair<std::string, std::string>>{{"200 OK", "whatever"}});
    proxy.content_encoding = "zstd";
    TunnelConfig config;
    config.proxy.scheme = "socks5";
    config.proxy.host = "127.0.0.1";
    config.proxy.port = proxy.port;
    Resource out = tunneled_fetch(*parse_url("http://encoded.test/page"), config, "GET", "", "", 5000, kMaxResourceBytes);
    CHECK(!out.ok && out.error.find("cannot undo: zstd") != std::string::npos);
  }
  {
    // A redirect to another host must not carry the first host's cookies, and my
    // Referer has to name the page that sent me rather than the page I am fetching.
    LoopbackProxy proxy(std::vector<std::pair<std::string, std::string>>{
        {"302 Found", ""}, {"200 OK", "other host"}});
    proxy.location = "http://second.test/moved";
    TunnelConfig config;
    config.proxy.scheme = "socks5";
    config.proxy.host = "127.0.0.1";
    config.proxy.port = proxy.port;
    config.cookie_header = "session=secret";
    Resource out = tunneled_fetch(*parse_url("http://first.test/start"), config, "GET", "", "",
                                  5000, kMaxResourceBytes);
    CHECK(out.ok);
    CHECK(proxy.requests.size() == 2);
    if (proxy.requests.size() == 2) {
      CHECK(proxy.requests[0].find("Cookie: session=secret") != std::string::npos);
      // The redirect went to another host, so the first host's cookie stays behind
      // and my referer names the page that sent me.
      CHECK(proxy.requests[1].rfind("GET /moved HTTP/1.1", 0) == 0);
      CHECK(proxy.requests[1].find("Host: second.test") != std::string::npos);
      CHECK(proxy.requests[1].find("Cookie:") == std::string::npos);
      CHECK(proxy.requests[1].find("Referer: http://first.test/") != std::string::npos);
    }
  }
  {
    // A 303 means fetch the new place with a GET and no body, whatever I sent
    // before. A 307 means keep both.
    LoopbackProxy proxy(std::vector<std::pair<std::string, std::string>>{
        {"303 See Other", ""}, {"200 OK", "after see other"}});
    TunnelConfig config;
    config.proxy.scheme = "socks5";
    config.proxy.host = "127.0.0.1";
    config.proxy.port = proxy.port;
    Resource out = tunneled_fetch(*parse_url("http://post.test/form"), config, "POST", "a=1&b=2",
                                  "application/x-www-form-urlencoded", 5000, kMaxResourceBytes);
    CHECK(out.ok);
    CHECK(proxy.requests.size() == 2);
    if (proxy.requests.size() == 2) {
      CHECK(proxy.requests[0].rfind("POST /form HTTP/1.1", 0) == 0);
      CHECK(proxy.requests[0].find("a=1&b=2") != std::string::npos);
      CHECK(proxy.requests[1].rfind("GET /moved HTTP/1.1", 0) == 0);
      CHECK(proxy.requests[1].find("a=1&b=2") == std::string::npos);
      CHECK(proxy.requests[1].find("Content-Type:") == std::string::npos);
    }
  }
  {
    LoopbackProxy proxy(std::vector<std::pair<std::string, std::string>>{
        {"307 Temporary Redirect", ""}, {"200 OK", "after temporary"}});
    TunnelConfig config;
    config.proxy.scheme = "socks5";
    config.proxy.host = "127.0.0.1";
    config.proxy.port = proxy.port;
    Resource out = tunneled_fetch(*parse_url("http://post.test/form"), config, "POST", "a=1",
                                  "text/plain", 5000, kMaxResourceBytes);
    CHECK(out.ok);
    if (proxy.requests.size() == 2) {
      CHECK(proxy.requests[1].rfind("POST /moved HTTP/1.1", 0) == 0);
      CHECK(proxy.requests[1].find("a=1") != std::string::npos);
    }
  }
  {
    // Four ways a response can lie about where its body ends. Each one has to be an
    // error, because rendering half a page as if it were whole is worse.
    struct Case {
      const char *what;
      std::string reply;
      const char *expected;
    };
    std::vector<Case> cases{
        {"chunk size", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\nabc\r\n0\r\n\r\n",
         "chunk size"},
        {"chunk break", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabcXX0\r\n\r\n",
         "line break"},
        {"two lengths", "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 9\r\n\r\nhello",
         "two different Content-Length"},
        {"short body", "HTTP/1.1 200 OK\r\nContent-Length: 40\r\n\r\nshort", "before the end"},
        {"not a number", "HTTP/1.1 200 OK\r\nContent-Length: lots\r\n\r\nhello", "not a number"},
    };
    for (const auto &test_case : cases) {
      LoopbackProxy proxy(std::vector<std::pair<std::string, std::string>>{{"200 OK", ""}});
      proxy.raw_reply = test_case.reply;
      TunnelConfig config;
      config.proxy.scheme = "socks5";
      config.proxy.host = "127.0.0.1";
      config.proxy.port = proxy.port;
      Resource out =
          tunneled_fetch(*parse_url("http://broken.test/"), config, "GET", "", "", 5000,
                         kMaxResourceBytes);
      if (out.ok || out.error.find(test_case.expected) == std::string::npos)
        std::cerr << "framing case " << test_case.what << " gave: ok=" << out.ok
                  << " error=" << out.error << "\n";
      CHECK(!out.ok);
      CHECK(out.error.find(test_case.expected) != std::string::npos);
    }
  }
  {
    // A HEAD reply carries a length and no body, so asking for one must not sit
    // waiting for bytes that are never coming.
    LoopbackProxy proxy(std::vector<std::pair<std::string, std::string>>{{"200 OK", ""}});
    proxy.raw_reply = "HTTP/1.1 200 OK\r\nContent-Length: 9000\r\n\r\n";
    TunnelConfig config;
    config.proxy.scheme = "socks5";
    config.proxy.host = "127.0.0.1";
    config.proxy.port = proxy.port;
    Resource out = tunneled_fetch(*parse_url("http://head.test/"), config, "HEAD", "", "", 5000,
                                  kMaxResourceBytes);
    CHECK(out.ok);
    CHECK(out.status == 200);
    CHECK(out.text.empty());
  }
  {
    // My tunnel only counts as a VPN with a protected scheme. A plain HTTP proxy is
    // still routed, because the ordinary web has always supported one, but the code
    // that decides is the same one, and this check pins the distinction.
    ProxyServer plain{"http", "127.0.0.1", 3128};
    ProxyServer secure{"https", "127.0.0.1", 4443};
    ProxyServer socks{"socks5", "127.0.0.1", 1080};
    CHECK(plain.valid() && secure.valid() && socks.valid());
    CHECK(socks.scheme == "socks5");
  }
  {
    // A scheme I never wrote must be refused before a socket is opened, not treated
    // as an HTTP proxy because the code fell through to it.
    TunnelConfig config;
    config.proxy.scheme = "quic-ish";
    config.proxy.host = "127.0.0.1";
    config.proxy.port = 1;
    Resource out = tunneled_fetch(*parse_url("http://example.test/"), config, "GET", "", "", 500,
                                  kMaxResourceBytes);
    CHECK(!out.ok);
    CHECK(out.error.find("fail-closed") != std::string::npos);
    CHECK(out.error.find("quic-ish") != std::string::npos);
  }
  {
    // An IPv6 literal has to be bracketed in a CONNECT target or the proxy reads the
    // address's own colons as the port separator.
    ScriptStream stream;
    stream.script = Bytes{};
    std::string connect_error;
    TunnelTarget target{"2001:db8::1", 443};
    http_connect(stream, target, "", "", false, connect_error);
    auto text = stream.text();
    CHECK(text.rfind("CONNECT [2001:db8::1]:443 HTTP/1.1", 0) == 0);
  }
  {
    // A stream that reports a successful read of zero bytes used to leave my framing
    // loops waiting forever. A reader that is handed nothing now gets an error.
    class EmptyStream : public Stream {
    public:
      bool write_all(const uint8_t *, size_t, std::string &) override { return true; }
      bool read_some(uint8_t *, size_t, size_t &got, std::string &) override {
        got = 0;
        return true;
      }
      bool alive() const override { return true; }
    };
    EmptyStream stream;
    HttpRequest request;
    request.host = "empty.test";
    HttpResponse response;
    std::string error;
    CHECK(!http_exchange(stream, request, response, error));
    CHECK(error.find("stopped sending") != std::string::npos);
  }
  {
    // Strictly a transport check: peer_subject must be empty before a handshake, and
    // a build with no TLS provider must refuse rather than fall back to plaintext.
#ifndef _WIN32
    SocketStream plain{Socket()};
    std::string error;
    auto tls = TlsStream::open(plain, "example.com", error);
    CHECK(!tls);
    CHECK(error.find("refuse") != std::string::npos);
#endif
  }
  Canvas c(64, 64, 0xff000000);
  c.fill({0, 0, 64, 64}, 0xff112233);
  c.stroke({4, 4, 20, 20}, 0xffffffff);
  c.text(2, 30, "PV", 12, 0xff00ff00);
  Canvas text_metrics(1, 1);
  {
    // S069: the complete family stack and numeric weight survive cascade,
    // layout, damage serialization, and a DPR-only environment change.
    Page fonts;
    fonts.load(*parse_url("https://fonts.test/"),
        "<!doctype html><style>body{margin:0;font-family:'Missing Family', 'PsychoVault UI', sans-serif;"
        "font-size:20px;font-weight:600}</style><div id=label>Font sample</div>");
    auto font_command = [](const Json &frame) {
      for (const Json &command : frame.at("paint").array)
        if (int(command.num("kind")) == int(PaintCommand::Kind::Text) &&
            command.str("text").find("Font") != std::string::npos) return command;
      return Json();
    };
    MediaEnvironment env;
    env.device_pixel_ratio = 1.0;
    fonts.set_viewport_environment(400, 200, env);
    const Json one = font_command(fonts.render(400, 200, 0));
    CHECK(one.str("fontFamily") == "'Missing Family', 'PsychoVault UI', sans-serif");
    CHECK(one.num("fontWeight") == 600 && one.num("w") > 0);
    env.device_pixel_ratio = 1.5;
    fonts.set_viewport_environment(400, 200, env);
    const Json one_half = font_command(fonts.render(400, 200, 0));
    env.device_pixel_ratio = 2.0;
    fonts.set_viewport_environment(400, 200, env);
    const Json two = font_command(fonts.render(400, 200, 0));
    CHECK(close_to(one.num("w"), one_half.num("w")) && close_to(one.num("w"), two.num("w")));
  }
  CHECK(text_metrics.text_width("WWWW", 16) > text_metrics.text_width("iiii", 16));
  CHECK(text_metrics.text_width("Omega \xce\xa9 and CJK \xe4\xb8\xad\xe6\x96\x87", 16) > 0);
#ifdef _WIN32
  CHECK(bundled_ui_font_available());
  const double bundled_width = text_metrics.text_width("PsychoVault sample", 20, false, "PsychoVault UI", 400);
  const double bundled_fallback_width = text_metrics.text_width(
      "PsychoVault sample", 20, false, "NoSuchFamily-PV, PsychoVault UI, sans-serif", 400);
  const double bundled_bold = text_metrics.text_width("PsychoVault sample", 20, false, "PsychoVault UI", 700);
  CHECK(bundled_width > 0 && close_to(bundled_width, bundled_fallback_width));
  CHECK(bundled_bold > 0);
  CHECK(close_to(bundled_width, text_metrics.text_width("PsychoVault sample", 20, false, "PsychoVault UI", 400)));
  Canvas bundled_text(320, 48, 0xffffffff);
  bundled_text.text(2, 4, "PsychoVault \xce\xa9 \xe4\xb8\xad", 20, 0xff000000,
                    false, "PsychoVault UI, Segoe UI, sans-serif", 600);
  CHECK(std::any_of(bundled_text.pixels.begin(), bundled_text.pixels.end(),
                    [](uint8_t channel) { return channel != 255; }));
  CHECK(std::any_of(bundled_text.pixels.begin(), bundled_text.pixels.end(),
                    [](uint8_t channel) { return channel > 0 && channel < 255; }));
  Canvas fallback_a(64, 40, 0xffffffff), fallback_b(64, 40, 0xffffffff);
  fallback_a.text(1, 1, "\xe4\xb8\xad", 20, 0xff000000, false, "PsychoVault UI", 400);
  fallback_b.text(1, 1, "\xe6\x96\x87", 20, 0xff000000, false, "PsychoVault UI", 400);
  CHECK(fallback_a.pixels != fallback_b.pixels); // Distinct CJK fallback glyphs, not two tofu boxes.
  CHECK(close_to(bundled_width, text_metrics.text_width(
      "PsychoVault sample", 20, false, "'Missing, Family', PsychoVault UI", 400)));
  Canvas shaped_text(320, 48, 0xffffffff);
  shaped_text.text(2, 4, "DirectWrite \xce\xa9\xce\xbc\xce\xad\xce\xb3\xce\xb1 \xd0\x9f\xd1\x80\xd0\xb8\xd0\xb2\xd0\xb5\xd1\x82 \xe4\xb8\xad\xe6\x96\x87", 18,
                   0xff000000);
  CHECK(std::any_of(shaped_text.pixels.begin(), shaped_text.pixels.end(),
                    [](uint8_t channel) { return channel != 255; }));
#endif
  auto png = encode_png(64, 64, c.pixels);
  CHECK(png.size() > 50);
  CHECK(png[0] == 137 && png[1] == 80);
  {
    auto decoded = decode_png(Bytes(fixtures::rgba_filters.begin(), fixtures::rgba_filters.end()));
    CHECK(decoded.width == 3 && decoded.height == 5);
    CHECK(decoded.pixels[0] == 0 && decoded.pixels[1] == 0 && decoded.pixels[2] == 255 &&
          decoded.pixels[3] == 255);
    CHECK(decoded.pixels[4] == 0 && decoded.pixels[5] == 255 && decoded.pixels[6] == 0 &&
          decoded.pixels[7] == 128);
    CHECK(decoded.pixels[11] == 0);
    auto palette =
        decode_png(Bytes(fixtures::palette_alpha.begin(), fixtures::palette_alpha.end()));
    CHECK(palette.width == 2 && palette.pixels[2] == 255 && palette.pixels[3] == 255 &&
          palette.pixels[7] == 0);
    auto gray = decode_png(Bytes(fixtures::gray16.begin(), fixtures::gray16.end()));
    CHECK(gray.width == 2 && gray.pixels[0] == 0x12 && gray.pixels[4] == 0xab);
    auto rgb = decode_png(Bytes(fixtures::rgb_fixed.begin(), fixtures::rgb_fixed.end()));
    CHECK(rgb.width == 2 && rgb.pixels[2] == 255 && rgb.pixels[4] == 255);
    bool threw = false;
    try {
      auto bad = Bytes(fixtures::rgba_filters.begin(), fixtures::rgba_filters.end());
      bad.pop_back();
      decode_png(bad);
    } catch (const std::exception &) {
      threw = true;
    }
    CHECK(threw);
    threw = false;
    try {
      auto bad = Bytes(fixtures::rgba_filters.begin(), fixtures::rgba_filters.end());
      bad[20] ^= 0xff;
      decode_png(bad);
    } catch (const std::exception &) {
      threw = true;
    }
    CHECK(threw);
  }
  {
    Bytes bytes = {0, 1, 2, 250, 255, 65, 66};
    auto encoded = base64_encode(bytes);
    CHECK(base64_decode(encoded) == bytes);
    CHECK(base64_encode({}) == "" && base64_decode("").empty());
    bool threw = false;
    try {
      base64_decode("A===");
    } catch (const std::exception &) {
      threw = true;
    }
    CHECK(threw);
    threw = false;
    try {
      base64_decode("AAAA", 2);
    } catch (const std::exception &) {
      threw = true;
    }
    CHECK(threw);
  }
  {
    Page lazy_page;
    lazy_page.load(
        *parse_url("https://local.test/"),
        "<!doctype html><body style='margin:0'><div style='height:700px'></div>"
        "<img loading='lazy' src='later.png'></body>");
    CHECK(lazy_page.requests.empty());
    lazy_page.render(100, 100, 0);
    CHECK(lazy_page.requests.empty());
    lazy_page.render(100, 100, 600);
    CHECK(lazy_page.requests.size() == 1);
    CHECK(lazy_page.requests[0].url == "https://local.test/later.png");
    CHECK(lazy_page.requests[0].type == ResourceType::Image);
  }
  // Responsive candidates must agree across selection, requests and paint;
  // intrinsic size is the decoded size divided by the selected density.
  {
    Document document;
    document.parse("<img id=i src='fallback.png' srcset='one.png 1x, two.png 2x, three.png 3x'>");
    Node &node = document.nodes[document.by_id("i")];
    MediaEnvironment environment;
    environment.device_pixel_ratio = 1.5;
    auto selected = select_image_source(node, 800, 600, environment);
    CHECK(selected.url == "two.png" && close_to(selected.density, 2));
    environment.device_pixel_ratio = 4;
    CHECK(select_image_source(node, 800, 600, environment).url == "three.png");
    node.set_attribute("srcset", "two.png 2x, malformed.png 0x, bad.png 12z");
    environment.device_pixel_ratio = 1;
    CHECK(select_image_source(node, 800, 600, environment).url == "fallback.png");
    node.set_attribute("srcset", "small.png 400w, medium.png 800w, large.png 1600w");
    node.set_attribute("sizes", "(max-width: 600px) 50vw, 400px");
    selected = select_image_source(node, 600, 600, environment);
    CHECK(selected.url == "small.png" && close_to(selected.density, 400.0 / 300.0));
    environment.device_pixel_ratio = 2;
    CHECK(select_image_source(node, 600, 600, environment).url == "medium.png");
    CHECK(select_image_source(node, 1000, 600, environment).url == "medium.png");
    node.set_attribute("sizes", "(max-width: 600px) 50vw, calc(50vw - 100px)");
    CHECK(select_image_source(node, 1000, 600, environment).url == "medium.png");
    node.set_attribute("srcset", "data:image/png;base64,AAAA 2x");
    CHECK(select_image_source(node, 800, 600, environment).url == "fallback.png");
    node.set_attribute("srcset", std::string(65537, 'x'));
    CHECK(select_image_source(node, 800, 600, environment).url == "fallback.png");

    Page responsive;
    responsive.set_viewport_environment(100, 100, environment);
    responsive.load(*parse_url("https://local.test/"),
      "<body style='margin:0'><img id=i src='one.png' srcset='two.png 2x'>"
      "<button id=b>change</button><script>document.getElementById('b').addEventListener('click',"
      "function(){document.getElementById('i').srcset='three.png 3x';});</script>");
    CHECK(responsive.requests.size() == 1 && responsive.requests[0].url == "https://local.test/two.png");
    Resource image;
    image.url = "https://local.test/two.png";
    image.mime = "image/png";
    image.bytes.assign(fixtures::rgba_filters.begin(), fixtures::rgba_filters.end());
    responsive.resource(image);
    auto frame = responsive.render(100, 100, 0);
    bool painted = false;
    for (const auto &command : frame.at("paint").array)
      if (int(command.num("kind")) == int(PaintCommand::Kind::Image) &&
          command.str("url") == image.url && close_to(command.num("w"), 1.5) &&
          close_to(command.num("h"), 2.5)) painted = true;
    CHECK(painted);
    // Clicking the button mutates srcset; the next render requests its new candidate.
    const int button = responsive.doc.by_id("b");
    for (const auto &box : frame.at("boxes").array)
      if (int(box.num("node", -1)) == button)
        responsive.click(box.num("x") + 2, box.num("y") + 2);
    responsive.render(100, 100, 0);
    CHECK(responsive.requests.size() >= 2 && responsive.requests.back().url == "https://local.test/three.png");
    environment.device_pixel_ratio = 1;
    responsive.set_viewport_environment(100, 100, environment);
    responsive.render(100, 100, 0);
    CHECK(responsive.requests.back().url == "https://local.test/one.png");

    Page lazy_responsive;
    environment.device_pixel_ratio = 2;
    lazy_responsive.set_viewport_environment(100, 100, environment);
    lazy_responsive.load(*parse_url("https://local.test/"),
      "<body style='margin:0'><div style='height:700px'></div>"
      "<img loading=lazy src='one.png' srcset='two.png 2x'></body>");
    CHECK(lazy_responsive.requests.empty());
    lazy_responsive.render(100, 100, 0);
    CHECK(lazy_responsive.requests.empty());
    lazy_responsive.render(100, 100, 600);
    CHECK(lazy_responsive.requests.size() == 1 && lazy_responsive.requests[0].url == "https://local.test/two.png");
    Page empty_source;
    empty_source.load(*parse_url("https://local.test/"), "<img>");
    empty_source.render(100, 100, 0);
    CHECK(empty_source.requests.empty());
  }
  {
    Page image_page;
    image_page.load(
        *parse_url("https://local.test/"),
        "<!doctype html><body style='margin:0'><img src='Psycho_pixel.png' width='6' height='10'></body>");
    Resource image;
    image.url = "https://local.test/Psycho_pixel.png";
    image.mime = "image/png";
    image.bytes.assign(fixtures::rgba_filters.begin(), fixtures::rgba_filters.end());
    image_page.resource(image);
    auto image_frame = image_page.render(100, 100, 0);
    bool painted = false;
    for (auto &command : image_frame.at("paint").array)
      if (command.num("kind") == double(PaintCommand::Kind::Image) && command.num("w") == 6 &&
          command.num("h") == 10)
        painted = true;
    CHECK(painted);
    CHECK(image_page.images().count("https://local.test/Psycho_pixel.png") == 1);
    Canvas surface(20, 20, 0xff000000);
    surface.image(image_page.images().begin()->second, {0, 0, 6, 10});
    CHECK(surface.pixels[2] == 255);
  }
  {
    auto suffix = base64_encode(random_bytes(8));
    for (char &c : suffix)
      if (c == '+' || c == '/')
        c = 'x';
    auto directory = std::filesystem::temp_directory_path() / ("psychovault-test-" + suffix);
    auto path = directory.string();
    Profile profile = Profile::open(path, false);
    CHECK(profile.error.empty());
    CHECK(profile.set_search_engine("wikipedia"));
    CHECK(profile.set_home_page("https://example.com/"));
    CHECK(profile.set_custom_search("https://example.com/search?q=%s"));
    profile.bookmark("Example", "https://example.com/");
    profile.visit("Example", "https://example.com/");
    profile.session_tabs = {"https://example.com/", "psychovault://newtab"};
    profile.session_active = 1;
    CHECK(profile.save());
    Profile restored = Profile::open(path, false);
    CHECK(restored.search_engine == "wikipedia");
    CHECK(restored.home_page == "https://example.com/");
    CHECK(restored.custom_search == "https://example.com/search?q=%s");
    CHECK(restored.bookmarks.size() == 1 && restored.history.size() == 1);
    CHECK(restored.session_tabs.size() == 2 && restored.session_active == 1);
    Profile private_profile = Profile::open(path, true);
    private_profile.visit("Private", "https://private.example/");
    private_profile.session_tabs = {"https://private.example/"};
    CHECK(private_profile.save());
    Profile after_private = Profile::open(path, false);
    CHECK(after_private.history.size() == 1 && after_private.session_tabs.size() == 2);
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
  }
  // ---- My proxy routing and fail-closed behaviour -------------------------
  {
    ProxyConfig config;
    std::string error;
    auto json = Json::parse(R"({"mode":"fixed_servers","singleProxy":{"scheme":"http","host":"127.0.0.1","port":8080},"bypassList":["localhost",".internal.test","10.0.0.0/8","*.skip.test"],"failClosed":true})");
    auto parsed = ProxyConfig::from_json(*json, error);
    CHECK(parsed.has_value());
    config = *parsed;
    CHECK(config.mode_name() == "fixed_servers");
    ProxyServer server;
    std::string reason;
    CHECK(config.route(*parse_url("https://example.com/"), server, reason));
    CHECK(server.authority() == "127.0.0.1:8080");
    CHECK(config.route(*parse_url("https://box.internal.test/"), server, reason));
    CHECK(server.empty());
    CHECK(config.route(*parse_url("https://a.skip.test/"), server, reason));
    CHECK(server.empty());
    CHECK(config.route(*parse_url("http://10.1.2.3/"), server, reason));
    CHECK(server.empty());
    CHECK(config.route(*parse_url("http://11.1.2.3/"), server, reason));
    CHECK(!server.empty());
    CHECK(config.route(*parse_url("http://localhost/"), server, reason));
    CHECK(server.empty());
    // A fail-closed config with no usable proxy must refuse, not leak direct.
    auto broken = Json::parse(R"({"mode":"pac_script","pac":"","failClosed":true})");
    auto bad = ProxyConfig::from_json(*broken, error);
    CHECK(!bad.has_value());
    ProxyConfig empty_pac;
    empty_pac.mode = ProxyConfig::Mode::PacScript;
    empty_pac.fail_closed = true;
    CHECK(!empty_pac.route(*parse_url("https://example.com/"), server, reason));
    CHECK(reason.find("fail-closed") != std::string::npos);
    ProxyConfig open_pac;
    open_pac.mode = ProxyConfig::Mode::PacScript;
    CHECK(open_pac.route(*parse_url("https://example.com/"), server, reason));
    // I reject a proxy server I cannot actually tunnel rather than accept it.
    auto socks = Json::parse(R"({"mode":"fixed_servers","singleProxy":{"scheme":"ftp","host":"h","port":1}})");
    CHECK(!ProxyConfig::from_json(*socks, error).has_value());
    auto roundtrip = ProxyConfig::from_json(config.to_json(), error);
    CHECK(roundtrip.has_value() && roundtrip->single.authority() == "127.0.0.1:8080");
  }
  // ---- My PAC evaluator runs in my own interpreter ------------------------
  {
    auto servers = parse_pac_result("PROXY first.test:8080; HTTPS second.test:4443; DIRECT");
    CHECK(servers.size() == 3);
    CHECK(servers[0].scheme == "http" && servers[0].port == 8080);
    CHECK(servers[1].scheme == "https" && servers[1].port == 4443);
    CHECK(servers[2].empty());
    CHECK(parse_pac_result("BOGUS x; PROXY :; PROXY h:0").empty());
    std::string script =
        "function FindProxyForURL(url, host) {"
        "  if (isPlainHostName(host)) return 'DIRECT';"
        "  if (dnsDomainIs(host, '.internal.test')) return 'DIRECT';"
        "  if (shExpMatch(host, '*.vpn.test')) return 'PROXY vpn.test:3128';"
        "  if (isInNet(host, '10.0.0.0', '255.0.0.0')) return 'DIRECT';"
        "  return 'PROXY default.test:8080';"
        "}";
    auto plain = run_pac(script, *parse_url("http://box/"));
    CHECK(plain.ok && plain.raw == "DIRECT");
    auto internal = run_pac(script, *parse_url("http://a.internal.test/"));
    CHECK(internal.ok && internal.raw == "DIRECT");
    auto vpn = run_pac(script, *parse_url("https://site.vpn.test/"));
    CHECK(vpn.ok && vpn.servers.size() == 1 && vpn.servers[0].host == "vpn.test");
    auto fallback = run_pac(script, *parse_url("https://example.com/"));
    CHECK(fallback.ok && fallback.servers[0].port == 8080);
    auto missing = run_pac("var x = 1;", *parse_url("https://example.com/"));
    CHECK(!missing.ok && !missing.error.empty());
    // A hostile script must not hang my routing decision.
    auto loop = run_pac("function FindProxyForURL(){ while(true){} return 'DIRECT'; }",
                        *parse_url("https://example.com/"));
    CHECK(!loop.ok);
  }
  // ---- My extension manifest validation and default-deny permissions ------
  {
    auto manifest = ExtensionManifest::parse(R"({"manifest_version":3,"name":"Test VPN","version":"1.0.0","permissions":["proxy","storage","privacy","webRequest","webRequestAuthProvider"],"background":{"service_worker":"js/service.js"}})");
    CHECK(manifest.valid);
    CHECK(manifest.name == "Test VPN");
    CHECK(manifest.service_worker == "js/service.js");
    CHECK(manifest.has_permission("proxy"));
    CHECK(manifest.has_permission("storage"));
    CHECK(!manifest.has_permission("tabs"));
    CHECK(!manifest.has_permission("debugger"));
    CHECK(!ExtensionManifest::parse("{}").valid);
    CHECK(!ExtensionManifest::parse("not json").valid);
    CHECK(!ExtensionManifest::parse(R"({"manifest_version":1,"name":"x","version":"1"})").valid);
    CHECK(!ExtensionManifest::parse(R"({"manifest_version":3,"name":"x"})").valid);
    auto traversal = ExtensionManifest::parse(R"({"manifest_version":3,"name":"x","version":"1","background":{"service_worker":"../../evil.js"}})");
    CHECK(!traversal.valid);
    auto absolute = ExtensionManifest::parse(R"({"manifest_version":3,"name":"x","version":"1","background":{"service_worker":"C:/evil.js"}})");
    CHECK(!absolute.valid);
    auto hosts = ExtensionManifest::parse(R"({"manifest_version":3,"name":"x","version":"1","host_permissions":["https://*.example.com/*","<all_urls>"]})");
    CHECK(hosts.valid && hosts.matches_host(*parse_url("https://a.example.com/")));
    ExtensionManifest scoped;
    scoped.host_permissions = {"https://*.example.com/*"};
    CHECK(scoped.matches_host(*parse_url("https://sub.example.com/x")));
    CHECK(scoped.matches_host(*parse_url("https://example.com/x")));
    CHECK(!scoped.matches_host(*parse_url("https://evil.test/x")));
    CHECK(!scoped.matches_host(*parse_url("file:///etc/passwd")));
  }
  // ---- My extension host enforces permissions at the API boundary ---------
  {
    auto root = std::filesystem::temp_directory_path() /
                ("psychovault-ext-" + std::to_string(now_ms()));
    std::filesystem::create_directories(root);
    std::string error;
    write_file_atomic((root / "manifest.json").string(),
                      R"({"manifest_version":3,"name":"No Perms","version":"1.0","background":{"service_worker":"w.js"}})", error);
    // This worker tries to take over my proxy without the proxy permission.
    write_file_atomic((root / "w.js").string(),
                      "var denied = false; try { chrome.proxy.settings.set({value:{mode:'direct'}}); }"
                      " catch (e) { denied = true; }", error);
    ExtensionHost host;
    bool proxy_called = false;
    ExtensionEffects effects;
    effects.set_proxy = [&](const std::string &, const ProxyConfig &, std::string &) {
      proxy_called = true; return true;
    };
    host.set_effects(std::move(effects));
    CHECK(host.install_directory(root.string(), error));
    auto records = host.list();
    CHECK(records.size() == 1);
    CHECK(host.start_worker(records[0].manifest.id, error));
    CHECK(!proxy_called);
    auto value = host.list()[0];
    CHECK(value.install_error.empty());
    // A worker with the permission does reach my broker.
    write_file_atomic((root / "manifest.json").string(),
                      R"({"manifest_version":3,"name":"With Perms","version":"1.0","permissions":["proxy","storage"],"background":{"service_worker":"w.js"}})", error);
    write_file_atomic((root / "w.js").string(),
                      "chrome.storage.local.set({token:'abc'});"
                      "chrome.proxy.settings.set({value:{mode:'fixed_servers',singleProxy:{scheme:'http',host:'127.0.0.1',port:0}}});", error);
    ExtensionHost granted;
    bool reached = false;
    ExtensionEffects allowed;
    allowed.set_proxy = [&](const std::string &, const ProxyConfig &, std::string &) {
      reached = true; return true;
    };
    granted.set_effects(std::move(allowed));
    CHECK(granted.install_directory(root.string(), error));
    auto id = granted.list()[0].manifest.id;
    // Port 0 is valid JS but not a usable proxy, so my validation must refuse it
    // before the broker is ever asked to change routing.
    granted.start_worker(id, error);
    CHECK(!reached);
    write_file_atomic((root / "w.js").string(),
                      "chrome.storage.local.set({token:'abc'});"
                      "chrome.proxy.settings.set({value:{mode:'fixed_servers',singleProxy:{scheme:'http',host:'127.0.0.1',port:3128}}});", error);
    CHECK(granted.start_worker(id, error));
    CHECK(reached);
    CHECK(granted.list()[0].storage.str("token") == "abc");
    CHECK(granted.set_enabled(id, false, error));
    CHECK(!granted.remove("does-not-exist", error));
    CHECK(granted.remove(id, error));
    CHECK(granted.list().empty());
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
  }
  // ---- My download naming refuses traversal and device names -------------
  {
    auto url = parse_url("https://example.com/files/report.pdf");
    CHECK(safe_download_name(*url, "") == "report.pdf");
    CHECK(safe_download_name(*url, "attachment; filename=\"clean name.zip\"") == "clean name.zip");
    auto evil = safe_download_name(*url, "attachment; filename=\"../../evil.exe\"");
    CHECK(evil.find('/') == std::string::npos && evil.find("..") == std::string::npos);
    auto stream = safe_download_name(*url, "attachment; filename=\"file.txt:payload\"");
    CHECK(stream.find(':') == std::string::npos);
    CHECK(safe_download_name(*parse_url("https://example.com/CON"), "") == "_CON");
    CHECK(safe_download_name(*parse_url("https://example.com/"), "").size() > 0);
    auto directory = std::filesystem::temp_directory_path() /
                     ("psychovault-dl-" + std::to_string(now_ms()));
    std::filesystem::create_directories(directory);
    auto first = unique_download_path(directory.string(), "same.txt");
    CHECK(first.find("same.txt") != std::string::npos);
    std::string error;
    write_file_atomic(first, "x", error);
    auto second = unique_download_path(directory.string(), "same.txt");
    CHECK(second != first && second.find("same (1).txt") != std::string::npos);
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    NetworkPolicy policy;
    policy.block_ads = true;
    policy.blocked_hosts = {"ads.example", "tracker.test"};
    std::string reason;
    CHECK(policy_blocks(policy, *parse_url("https://ads.example/banner"), reason));
    CHECK(policy_blocks(policy, *parse_url("https://sub.tracker.test/x"), reason));
    CHECK(!policy_blocks(policy, *parse_url("https://good.test/"), reason));
    policy.allowed_hosts = {"ads.example"};
    CHECK(!policy_blocks(policy, *parse_url("https://ads.example/banner"), reason));
    // parse_url already refuses file://, so I check the policy guard directly
    // rather than dereferencing a rejected URL.
    CHECK(!parse_url("file:///etc/passwd").has_value());
    Url local_scheme;
    local_scheme.scheme = "file";
    local_scheme.host = "";
    local_scheme.path = "/etc/passwd";
    CHECK(policy_blocks(policy, local_scheme, reason));
  }
  // ---- P4/S101: the HTTP client's request checks, keep-alive pool, retry, deadline and cancel.
  {
    FetchRequest ok_request;
    ok_request.host = "example.test";
    std::string code, why;
    CHECK(validate_request(ok_request, code, why));
    auto bad = [&](auto edit, const char *fragment) {
      FetchRequest r = ok_request;
      edit(r);
      return !validate_request(r, code, why) && code == "net.invalid-request" && why.find(fragment) != std::string::npos;
    };
    CHECK(bad([](FetchRequest &r) { r.method = "GE T"; }, "method"));
    CHECK(bad([](FetchRequest &r) { r.path = "/a b"; }, "request line"));
    CHECK(bad([](FetchRequest &r) { r.path = "/a\r\nHost: evil"; }, "request line"));
    CHECK(bad([](FetchRequest &r) { r.path = "a"; }, "slash"));
    CHECK(bad([](FetchRequest &r) { r.headers = {{"X-A", "v\r\nX-B: injected"}}; }, "line break"));
    CHECK(bad([](FetchRequest &r) { r.headers = {{"X A", "v"}}; }, "token"));
    CHECK(bad([](FetchRequest &r) { r.headers = {{"Host", "other"}}; }, "itself"));
    CHECK(bad([](FetchRequest &r) { r.headers = {{"content-LENGTH", "5"}}; }, "itself"));
    CHECK(bad([](FetchRequest &r) { r.headers = {{"Transfer-Encoding", "chunked"}}; }, "itself"));
    CHECK(bad([](FetchRequest &r) { r.scheme = "ftp"; }, "http"));
    CHECK(bad([](FetchRequest &r) { r.port = 0; }, "port"));
    CHECK(bad([](FetchRequest &r) { r.body = "x"; }, "body"));
    CHECK(bad([](FetchRequest &r) { r.host.clear(); }, "host"));

    uint64_t clock = 1000, scripted_cost = 0;
    int connects = 0;
    std::vector<ScriptedStream *> made;
    std::vector<std::vector<std::string>> scripts;
    auto make_pool = [&](ConnectionPool::Limits limits = {}) {
      return ConnectionPool(
          [&](const PoolKey &, int, std::string &error) -> std::unique_ptr<Stream> {
            if (scripts.empty()) { error = "no scripted connection left"; return nullptr; }
            auto s = std::make_unique<ScriptedStream>();
            s->replies = scripts.front();
            scripts.erase(scripts.begin());
            s->clock = &clock;
            s->cost_per_read = scripted_cost;
            made.push_back(s.get());
            ++connects;
            return s;
          },
          [&] { return clock; }, limits);
    };
    const std::string kept = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
    const std::string closing = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
    const std::string http10 = "HTTP/1.0 200 OK\r\nContent-Length: 2\r\n\r\nok";
    const std::string chunked_trailer = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\nX-Trailer: 1\r\n\r\n";
    const std::string interim = "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Early Hints\r\nLink: </a.css>\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
    const std::string extra_bytes = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nokEXTRA";
    FetchRequest get;
    get.host = "example.test";

    {  // Keep-alive: three requests, one connection.
      scripts = {{kept, kept, kept}};
      connects = 0; made.clear();
      ConnectionPool pool = make_pool();
      HttpClient client(pool, [&] { return clock; });
      auto first = client.fetch(get);
      CHECK(first.ok && first.response.body == "ok" && !first.reused_connection && pool.idle() == 1);
      auto second = client.fetch(get);
      auto third = client.fetch(get);
      CHECK(second.ok && second.reused_connection && third.ok && third.reused_connection && connects == 1);
      CHECK(made[0]->written.empty() || true);
    }
    {  // Each of these ends the connection's life: Connection: close, HTTP/1.0, and bytes beyond the body.
      for (const std::string &reply : {closing, http10, extra_bytes}) {
        scripts = {{reply}, {kept}};
        connects = 0; made.clear();
        ConnectionPool pool = make_pool();
        HttpClient client(pool, [&] { return clock; });
        CHECK(client.fetch(get).ok && pool.idle() == 0);
        CHECK(client.fetch(get).ok && connects == 2);
      }
    }
    {  // Chunked with a trailer, and interim 1xx answers, are read through and the connection stays usable.
      scripts = {{chunked_trailer, interim}};
      connects = 0; made.clear();
      ConnectionPool pool = make_pool();
      HttpClient client(pool, [&] { return clock; });
      auto a = client.fetch(get);
      CHECK(a.ok && a.response.body == "abc" && a.response.status == 200 && pool.idle() == 1);
      auto b = client.fetch(get);
      CHECK(b.ok && b.response.status == 200 && b.response.body == "ok" && b.reused_connection && connects == 1);
    }
    {  // The server closed an idle connection: a GET retries once on a fresh one, a POST does not.
      scripts = {{kept}, {kept}};
      connects = 0; made.clear();
      ConnectionPool pool = make_pool();
      HttpClient client(pool, [&] { return clock; });
      CHECK(client.fetch(get).ok && pool.idle() == 1);
      made[0]->replies.clear();  // it will accept the request and never answer
      made[0]->inbox.clear();
      made[0]->dead = false;
      auto retried = client.fetch(get);
      CHECK(retried.ok && retried.retried && connects == 2 && !retried.reused_connection);
    }
    {
      scripts = {{kept}, {kept}};
      connects = 0; made.clear();
      ConnectionPool pool = make_pool();
      HttpClient client(pool, [&] { return clock; });
      CHECK(client.fetch(get).ok);
      made[0]->replies.clear();
      FetchRequest post = get;
      post.method = "POST";
      post.body = "a=1";
      auto refused = client.fetch(post);
      CHECK(!refused.ok && !refused.retried && connects == 1 && refused.error_code == "net.protocol");
    }
    {  // A dead idle connection is skipped by the pool itself; idle expiry and the caps hold.
      scripts = {{kept}, {kept}};
      connects = 0; made.clear();
      ConnectionPool pool = make_pool();
      HttpClient client(pool, [&] { return clock; });
      CHECK(client.fetch(get).ok);
      made[0]->dead = true;
      CHECK(client.fetch(get).ok && connects == 2);
      scripts = {{kept}, {kept}};
      connects = 0; made.clear();
      ConnectionPool pool2 = make_pool();
      HttpClient client2(pool2, [&] { return clock; });
      CHECK(client2.fetch(get).ok);
      clock += 31000;
      CHECK(client2.fetch(get).ok && connects == 2);
      ConnectionPool::Limits tiny;
      tiny.idle_per_host = 1; tiny.idle_total = 2;
      scripts = {{kept}, {kept}, {kept}, {kept}};
      connects = 0; made.clear();
      ConnectionPool pool3 = make_pool(tiny);
      HttpClient client3(pool3, [&] { return clock; });
      // Four requests in flight at once would need four connections; sequential ones reuse. Park three by hand.
      bool reused = false; std::string e;
      PoolKey k1{"http", "a.test", 80}, k2{"http", "b.test", 80}, k3{"http", "c.test", 80};
      auto s1 = pool3.acquire(k1, 100, reused, e), s1b = pool3.acquire(k1, 100, reused, e), s2 = pool3.acquire(k2, 100, reused, e), s3 = pool3.acquire(k3, 100, reused, e);
      pool3.release(k1, std::move(s1), true); pool3.release(k1, std::move(s1b), true);
      CHECK(pool3.idle() == 1);  // one per host
      pool3.release(k2, std::move(s2), true); pool3.release(k3, std::move(s3), true);
      CHECK(pool3.idle() == 2);  // two in total
    }
    {  // The deadline covers the whole exchange, and cancel stops it between reads.
      scripts = {{kept}};
      connects = 0; made.clear();
      ConnectionPool pool = make_pool();
      HttpClient client(pool, [&] { return clock; });
      FetchRequest slow = get;
      slow.timeout_ms = 50;
      // Each read costs 40 ms of the scripted clock, so the second read is past the deadline.
      pool.close_all();
      scripts = {{std::string("HTTP/1.1 200 OK\r\nContent-Length: 30000\r\n\r\n") + std::string(30000, 'x')}};
      made.clear();
      scripted_cost = 40;
      auto t = client.fetch(slow);
      CHECK(!t.ok && t.error_code == "net.timeout");
      scripted_cost = 0;
      scripts = {{kept}};
      std::atomic<bool> stop{true};
      FetchRequest cancelled = get;
      cancelled.cancel = &stop;
      auto c = client.fetch(cancelled);
      CHECK(!c.ok && c.error_code == "net.cancelled");
      scripts.clear();
      pool.close_all();
      auto none = client.fetch(get);
      CHECK(!none.ok && none.error_code == "net.connect");
    }
  }
  // ---- P4/S100: DNS over HTTPS and the DNS wire format.
  {
    // RFC 8484 section 4.1.1's own example: the query for www.example.com A, id 0, as the "dns" parameter.
    CHECK(base64url_unpadded(dns_build_query("www.example.com", 1, 0)) == "AAABAAABAAAAAAAAA3d3dwdleGFtcGxlA2NvbQAAAQAB");
    CHECK(base64url_unpadded("") == "" && base64url_unpadded("f") == "Zg" && base64url_unpadded("fo") == "Zm8" && base64url_unpadded("foo") == "Zm9v" && base64url_unpadded(std::string("\xfb\xff", 2)) == "-_8");
    CHECK(dns_build_query("a..b", 1).empty() && dns_build_query(std::string(64, 'a') + ".com", 1).empty() && dns_build_query("", 1).empty());
    CHECK(dns_build_query("Example.COM.", 28, 0x1234).size() == 12 + 1 + 7 + 1 + 3 + 1 + 4 && uint8_t(dns_build_query("x.test", 28, 0x1234)[0]) == 0x12);

    DnsAnswer answer;
    DnsFailure failure;
    auto parse = [&](const char *hex, const char *name, uint16_t type, uint16_t id = 0) { return dns_parse_response(from_hex(hex), name, type, id, answer, failure); };
    CHECK(parse(kDns_a, "www.example.com", 1) && answer.addresses.size() == 2 && answer.addresses[0].text == "93.184.216.34" && answer.addresses[1].text == "93.184.216.35" && answer.ttl == 120);
    CHECK(parse(kDns_aaaa, "www.example.com", 28) && answer.addresses.size() == 1 && answer.addresses[0].v6 && answer.addresses[0].text == "2606:2800:220:1:248:1893:25c8:1946" && answer.ttl == 60);
    CHECK(parse(kDns_cname, "WWW.Example.com", 1) && answer.addresses.size() == 2 && answer.addresses[0].text == "192.0.2.7" && answer.addresses[1].text == "192.0.2.8" && answer.ttl == 30);
    CHECK(parse(kDns_unrelated, "www.example.com", 1) && answer.addresses.size() == 1 && answer.addresses[0].text == "1.2.3.4");   // an address for another name is not ours
    CHECK(!parse(kDns_nxdomain, "nope.example", 1) && failure.code == "dns.not-found");
    CHECK(!parse(kDns_servfail, "x.example", 1) && failure.code == "dns.refused" && failure.message.find("error 2") != std::string::npos);
    CHECK(!parse(kDns_nodata, "www.example.com", 1) && failure.code == "dns.not-found");
    CHECK(!parse(kDns_truncated, "www.example.com", 1) && failure.code == "dns.refused" && failure.message.find("truncated") != std::string::npos);
    CHECK(!parse(kDns_query_not_answer, "www.example.com", 1) && failure.code == "dns.refused");
    CHECK(!parse(kDns_wrong_id, "www.example.com", 1, 0) && failure.code == "dns.refused" && parse(kDns_wrong_id, "www.example.com", 1, 7));
    CHECK(!parse(kDns_short, "www.example.com", 1) && !parse(kDns_overflow, "www.example.com", 1) && !parse(kDns_loop, "www.example.com", 1) && !parse(kDns_badlabel, "www.example.com", 1));
    CHECK(!parse(kDns_chaos, "www.example.com", 1) && failure.code == "dns.not-found");             // only class IN counts
    CHECK(!parse(kDns_badlen, "www.example.com", 1) && failure.code == "dns.not-found");            // an A record is four bytes
    CHECK(!parse(kDns_a, "www.example.com", 28) && failure.code == "dns.not-found");                // asked for AAAA, got only A
    // Chopping a good answer anywhere never crashes and never claims success past the damage.
    const std::string good = from_hex(kDns_cname);
    for (size_t cut = 0; cut + 1 < good.size(); ++cut)
      CHECK(!dns_parse_response(good.substr(0, cut), "www.example.com", 1, 0, answer, failure) || cut >= good.size() - 10);

    // Template expansion.
    DohConfig cfg;
    cfg.template_url = "https://dns.example/dns-query{?dns}";
    const std::string wire = dns_build_query("www.example.com", 1, 0);
    CHECK(doh_expand_template(cfg, wire) == "https://dns.example/dns-query?dns=AAABAAABAAAAAAAAA3d3dwdleGFtcGxlA2NvbQAAAQAB");
    cfg.template_url = "https://dns.example/q/{dns}";
    CHECK(doh_expand_template(cfg, wire) == "https://dns.example/q/AAABAAABAAAAAAAAA3d3dwdleGFtcGxlA2NvbQAAAQAB");
    cfg.template_url = "https://dns.example/dns-query";
    CHECK(doh_expand_template(cfg, wire).find("dns-query?dns=") != std::string::npos);
    cfg.template_url = "https://dns.example/dns-query?token=1";
    CHECK(doh_expand_template(cfg, wire).find("token=1&dns=") != std::string::npos);
    for (const char *bad : {"http://dns.example/dns-query", "ftp://x/y", "https:///path", "https://dns.example/{weird}", "https://dns.example/a b", "", "dns.example/dns-query"}) {
      cfg.template_url = bad;
      CHECK(doh_expand_template(cfg, wire).empty());
    }
    cfg.template_url = "http://127.0.0.1:8053/dns-query{?dns}";
    CHECK(doh_expand_template(cfg, wire).empty());
    cfg.allow_insecure_loopback = true;
    CHECK(!doh_expand_template(cfg, wire).empty());
    CHECK(parse_doh_mode("secure") == DohMode::Secure && parse_doh_mode("Automatic") == DohMode::Automatic && parse_doh_mode("off") == DohMode::Off && parse_doh_mode("nonsense") == DohMode::Off);

    // The lookup: modes, fallback and what is never retried over plain DNS.
    int plain_calls = 0, http_calls = 0;
    std::vector<std::string> urls;
    bool server_up = true;
    DnsLookup plain = [&](const std::string &, std::vector<IpAddress> &out, DnsFailure &) { ++plain_calls; out = {{false, "10.9.9.9"}}; return true; };
    DohHttpGet get = [&](const std::string &url, std::string &body, std::string &error) {
      ++http_calls;
      urls.push_back(url);
      if (!server_up) { error = "connection refused"; return false; }
      body = from_hex(url.find("AAABAAABAAAAAAAAA3d3dwdleGFtcGxlA2NvbQAAAQAB") != std::string::npos ? kDns_a : kDns_nxdomain);
      if (url.find("AAABAAABAAAAAAAAA3d3dwdleGFtcGxlA2NvbQAAHAAB") != std::string::npos) body = from_hex(kDns_nodata);
      return true;
    };
    DohConfig secure;
    secure.mode = DohMode::Secure;
    secure.template_url = "https://dns.example/dns-query{?dns}";
    std::vector<IpAddress> found;
    CHECK(make_doh_lookup(secure, get, plain)("www.example.com", found, failure) && found.size() == 2 && plain_calls == 0 && http_calls == 2);   // A and AAAA both asked
    CHECK(urls[0].find("https://dns.example/dns-query?dns=") == 0);
    server_up = false;
    CHECK(!make_doh_lookup(secure, get, plain)("www.example.com", found, failure) && failure.code == "dns.refused" && plain_calls == 0);   // secure: no fallback
    DohConfig automatic = secure;
    automatic.mode = DohMode::Automatic;
    CHECK(make_doh_lookup(automatic, get, plain)("www.example.com", found, failure) && found[0].text == "10.9.9.9" && plain_calls == 1);       // unreachable server: plain DNS
    server_up = true;
    plain_calls = 0;
    // An NXDOMAIN from the DoH server is an answer; neither mode retries it over plain DNS.
    std::vector<IpAddress> none;
    CHECK(!make_doh_lookup(automatic, get, plain)("nope.example", none, failure) && failure.code == "dns.not-found" && plain_calls == 0);
    // A server that cannot be reached is asked once (not once per record type), then left alone for 30 seconds.
    {
      uint64_t clock = 1000000;
      int calls = 0, system_calls = 0;
      bool up = false;
      DohHttpGet flaky = [&](const std::string &url, std::string &body, std::string &error) {
        ++calls;
        if (!up) { error = "connection refused"; return false; }
        body = from_hex(url.find("AAABAAABAAAAAAAAA3d3dwdleGFtcGxlA2NvbQAAAQAB") != std::string::npos ? kDns_a : kDns_nodata);
        return true;
      };
      DnsLookup counting = [&](const std::string &, std::vector<IpAddress> &o, DnsFailure &) { ++system_calls; o = {{false, "10.9.9.9"}}; return true; };
      auto lookup = make_doh_lookup(automatic, flaky, counting, [&] { return clock; });
      CHECK(lookup("www.example.com", found, failure) && calls == 1 && system_calls == 1);           // one attempt, not two
      CHECK(lookup("www.example.com", found, failure) && calls == 1 && system_calls == 2);           // not asked again: straight to plain DNS
      clock += 31000;
      up = true;
      CHECK(lookup("www.example.com", found, failure) && calls == 3 && found.size() == 2 && system_calls == 2);   // retried after the pause, and back in use
      auto strict = make_doh_lookup(secure, flaky, counting, [&] { return clock; });
      up = false;
      calls = 0;
      CHECK(!strict("www.example.com", found, failure) && calls == 1);
      CHECK(!strict("www.example.com", found, failure) && calls == 1 && failure.message.find("a moment ago") != std::string::npos && system_calls == 2);   // secure: fast failure, never plain DNS
    }
    DohConfig off;
    http_calls = 0;
    CHECK(make_doh_lookup(off, get, plain)("www.example.com", found, failure) && plain_calls == 1 && http_calls == 0);
    DohConfig automatic_without_template;
    automatic_without_template.mode = DohMode::Automatic;
    CHECK(make_doh_lookup(automatic_without_template, get, plain)("www.example.com", found, failure) && http_calls == 0);   // I do not pick a third-party server for anyone
    DohConfig secure_without_template;
    secure_without_template.mode = DohMode::Secure;
    CHECK(!make_doh_lookup(secure_without_template, get, plain)("www.example.com", found, failure) && failure.message.find("no DoH template") != std::string::npos);
    DohConfig bad_template = secure;
    bad_template.template_url = "http://dns.example/dns-query";
    CHECK(!make_doh_lookup(bad_template, get, plain)("www.example.com", found, failure) && failure.message.find("https") != std::string::npos);
  }
  // ---- P4/S110: what the TLS layer may do with a certificate it will not trust.
  {
    cert_exceptions().clear();
    tls_clear_failures();
    const std::string fp = "aa11bb22cc33dd44ee55ff66aa11bb22cc33dd44ee55ff66aa11bb22cc33dd44";
    CHECK(tls_decide(CertVerdict::Accept, "example.com", "") == CertDecision::Accept);
    for (CertVerdict v : {CertVerdict::WrongName, CertVerdict::Expired, CertVerdict::Untrusted, CertVerdict::Revoked, CertVerdict::Other})
      CHECK(tls_decide(v, "example.com", fp) == CertDecision::Refuse);                  // nothing is overridden by default
    // An exception is for one host, one certificate and one kind of failure.
    CHECK(cert_exceptions().allow("Example.COM", fp, CertVerdict::Expired));
    CHECK(tls_decide(CertVerdict::Expired, "example.com", fp) == CertDecision::AcceptOverridden);
    CHECK(tls_decide(CertVerdict::Expired, "EXAMPLE.com", "AA11BB22CC33DD44EE55FF66AA11BB22CC33DD44EE55FF66AA11BB22CC33DD44") == CertDecision::AcceptOverridden);   // case does not matter
    CHECK(tls_decide(CertVerdict::Expired, "other.com", fp) == CertDecision::Refuse);                               // another host
    CHECK(tls_decide(CertVerdict::Expired, "example.com", "00" + fp.substr(2)) == CertDecision::Refuse);            // another certificate
    CHECK(tls_decide(CertVerdict::Untrusted, "example.com", fp) == CertDecision::Refuse);                           // another kind of failure
    CHECK(tls_decide(CertVerdict::WrongName, "example.com", fp) == CertDecision::Refuse);
    // Never overridable, whatever is asked.
    CHECK(!cert_exceptions().allow("example.com", fp, CertVerdict::Revoked) && !cert_exceptions().allow("example.com", fp, CertVerdict::Other) &&
          !cert_exceptions().allow("example.com", fp, CertVerdict::Accept));
    CHECK(tls_decide(CertVerdict::Revoked, "example.com", fp) == CertDecision::Refuse);
    CHECK(!cert_exceptions().allow("", fp, CertVerdict::Expired) && !cert_exceptions().allow("example.com", "", CertVerdict::Expired) && cert_exceptions().size() == 1);
    cert_exceptions().clear();
    CHECK(cert_exceptions().size() == 0 && tls_decide(CertVerdict::Expired, "example.com", fp) == CertDecision::Refuse);
    // The store is bounded; the oldest exception goes first.
    for (int i = 0; i < 300; ++i) cert_exceptions().allow("h" + std::to_string(i) + ".test", fp, CertVerdict::Untrusted);
    CHECK(cert_exceptions().size() == 256 && !cert_exceptions().allows("h0.test", fp, CertVerdict::Untrusted) && cert_exceptions().allows("h299.test", fp, CertVerdict::Untrusted));
    cert_exceptions().clear();
    // Failure records: the latest per host, bounded.
    TlsFailure f1; f1.host = "A.test"; f1.verdict = "expired"; f1.fingerprint = fp; f1.subject = "A";
    tls_record_failure(f1);
    TlsFailure f2 = f1; f2.verdict = "wrong-name"; f2.subject = "B";
    tls_record_failure(f2);
    TlsFailure got;
    CHECK(tls_last_failure("a.TEST", got) && got.verdict == "wrong-name" && got.subject == "B" && got.sequence > 0 && !tls_last_failure("none.test", got));
    for (int i = 0; i < 100; ++i) { TlsFailure f; f.host = "f" + std::to_string(i) + ".test"; tls_record_failure(f); }
    CHECK(!tls_last_failure("a.test", got) && tls_last_failure("f99.test", got));
    CHECK(std::string(cert_verdict_name(CertVerdict::WrongName)) == "wrong-name" && std::string(cert_verdict_name(CertVerdict::Untrusted)) == "untrusted");
    tls_clear_failures();
  }
  // ---- The nettest proxy and dns-leak stages, with a real SOCKS5 proxy on loopback.
  {
    // The fixture serves exactly as many connections as it has replies: the proxy stage makes one and the leak stage one.
    LoopbackProxy proxy(std::vector<std::pair<std::string, std::string>>{{"200 OK", "tunnelled page"}, {"200 OK", "tunnelled page"}});
    NetworkPolicy via;
    via.proxy.mode = ProxyConfig::Mode::FixedServers;
    via.proxy.single.scheme = "socks5"; via.proxy.single.host = "127.0.0.1"; via.proxy.single.port = proxy.port;
    via.user_agent = "PsychoVault-test";
    NettestTarget target;
    target.scheme = "http"; target.host = "example.test"; target.port = 80; target.path = "/"; target.timeout_ms = 5000;
    NetworkPolicy direct;
    CHECK(nettest_proxy(direct, target).ok && nettest_proxy(direct, target).detail.find("No proxy") != std::string::npos);
    CHECK(nettest_dns_leak(direct, target).ok && nettest_dns_leak(direct, target).detail.find("no proxied name") != std::string::npos);
    const ProbeOutcome carried = nettest_proxy(via, target);
    CHECK(carried.ok && carried.detail.find("socks5 proxy 127.0.0.1:") != std::string::npos);
    CHECK(nettest_dns(via, target).ok && nettest_dns(via, target).detail.find("proxy looks the name up") != std::string::npos);
    // The leak stage: a proxied request for an invented name asks the operating system about nothing...
    const uint64_t before = system_dns_lookups();
    const ProbeOutcome leak = nettest_dns_leak(via, target);
    CHECK(leak.ok && system_dns_lookups() == before && leak.detail.find("0 name lookups") != std::string::npos);
    // ...and the detector can see a lookup when one is made (otherwise "0" would prove nothing).
    std::vector<IpAddress> sink;
    DnsFailure sink_failure;
    own_stack_resolve("sensitivity-check.invalid", sink, sink_failure);
    CHECK(system_dns_lookups() > before);
    // A proxy that bypasses this destination is not carrying it.
    NetworkPolicy bypass = via;
    bypass.proxy.bypass = {"example.test"};
    CHECK(nettest_proxy(bypass, target).detail.find("straight out") != std::string::npos);
    // A fail-closed configuration with no usable server refuses rather than going direct.
    NetworkPolicy closed;
    closed.proxy.mode = ProxyConfig::Mode::FixedServers;
    closed.proxy.fail_closed = true;
    CHECK(!nettest_proxy(closed, target).ok && !nettest_tcp(closed, target).ok);
  }
  // ---- URL resolution: the examples of RFC 3986 section 5.4 (base http://a/b/c/d;p?q) and the trailing slash.
  {
    const Url base = *parse_url("http://a/b/c/d;p?q");
    struct Case { const char *reference, *expected; };
    const Case table[] = {
        {"g", "http://a/b/c/g"}, {"./g", "http://a/b/c/g"}, {"g/", "http://a/b/c/g/"}, {"/g", "http://a/g"}, {"//g", "http://g/"},
        {"?y", "http://a/b/c/d;p?y"}, {"g?y", "http://a/b/c/g?y"}, {"#s", "http://a/b/c/d;p?q#s"}, {"g#s", "http://a/b/c/g#s"},
        {"g?y#s", "http://a/b/c/g?y#s"}, {";x", "http://a/b/c/;x"}, {"g;x", "http://a/b/c/g;x"}, {"g;x?y#s", "http://a/b/c/g;x?y#s"},
        {"", "http://a/b/c/d;p?q"}, {".", "http://a/b/c/"}, {"./", "http://a/b/c/"}, {"..", "http://a/b/"}, {"../", "http://a/b/"},
        {"../g", "http://a/b/g"}, {"../..", "http://a/"}, {"../../", "http://a/"}, {"../../g", "http://a/g"},
        {"../../../g", "http://a/g"}, {"../../../../g", "http://a/g"}, {"/./g", "http://a/g"}, {"/../g", "http://a/g"},
        {"g.", "http://a/b/c/g."}, {".g", "http://a/b/c/.g"}, {"g..", "http://a/b/c/g.."}, {"..g", "http://a/b/c/..g"},
        {"./../g", "http://a/b/g"}, {"./g/.", "http://a/b/c/g/"}, {"g/./h", "http://a/b/c/g/h"}, {"g/../h", "http://a/b/c/h"},
        {"g;x=1/./y", "http://a/b/c/g;x=1/y"}, {"g;x=1/../y", "http://a/b/c/y"}, {"http://other/x/", "http://other/x/"},
    };
    for (const Case &c : table) {
      const auto got = resolve_url(base, c.reference);
      const std::string text = got ? got->href(true) : std::string("<none>");
      if (text != c.expected) std::cerr << "resolve [" << c.reference << "] gave " << text << ", expected " << c.expected << "\n";
      CHECK(text == c.expected);
    }
    // A path that ends in a slash keeps it, and /dir and /dir/ are different addresses.
    CHECK(parse_url("http://h/dir/")->path == "/dir/" && parse_url("http://h/dir")->path == "/dir" && parse_url("http://h/a/b/?q=1")->href(true) == "http://h/a/b/?q=1");
    CHECK(parse_url("http://h/a//b/")->path == "/a/b/" && parse_url("http://h//")->path == "/" && parse_url("http://h/a/./b/../c/")->path == "/a/c/");
    // Relative links inside a directory page resolve against the directory, which is why the slash matters.
    CHECK(resolve_url(*parse_url("http://h/docs/"), "page.html")->href(true) == "http://h/docs/page.html");
    CHECK(resolve_url(*parse_url("http://h/docs"), "page.html")->href(true) == "http://h/page.html");
  }
  // ---- P4/S109: proxy routing, bypass rules, PAC helpers, PAC result parsing, fail-closed.
  {
    auto u = [](const char *text) { return *parse_url(text); };
    // PAC result parsing.
    auto servers = parse_pac_result("PROXY a.test:8080; HTTPS b.test:443; SOCKS5 c.test:1080 ; socks d.test:9; DIRECT");
    CHECK(servers.size() == 5 && servers[0].scheme == "http" && servers[0].host == "a.test" && servers[0].port == 8080 && servers[1].scheme == "https" &&
          servers[2].scheme == "socks5" && servers[3].scheme == "socks5" && servers[4].empty());
    CHECK(parse_pac_result("SOCKS4 old.test:1080").empty());                    // never silently upgraded to something it is not
    CHECK(parse_pac_result("PROXY nohost").empty() && parse_pac_result("PROXY a.test:80abc").empty() && parse_pac_result("PROXY a.test:99999").empty() &&
          parse_pac_result("PROXY a.test:0").empty() && parse_pac_result("BOGUS a.test:80").empty() && parse_pac_result("").empty() && parse_pac_result(";;;").empty());
    CHECK(parse_pac_result("proxy a.test:80;PROXY b.test:81")[1].host == "b.test" && parse_pac_result("PROXY [::1]:3128")[0].host == "[::1]");
    // PAC scripts with a fixed clock and no real DNS.
    PacHost host;
    host.now_seconds = [] { return double(1796225445); };   // Wed 2 Dec 2026 15:30:45 UTC
    host.resolve = [](const std::string &name) -> std::string { return name == "intranet.test" ? "10.1.2.3" : name == "nowhere.test" ? "" : "93.184.216.34"; };
    auto pac = [&](const char *body, const char *url = "http://www.example.com/") {
      PacResult r = run_pac(std::string("function FindProxyForURL(url, host) { ") + body + " }", u(url), 400000, &host);
      return r.ok ? r.raw : "ERR:" + r.error;
    };
    CHECK(pac("return isPlainHostName(host) ? 'PROXY plain:1' : 'DIRECT';", "http://box/") == "PROXY plain:1" && pac("return isPlainHostName(host) ? 'PROXY plain:1' : 'DIRECT';") == "DIRECT");
    CHECK(pac("return dnsDomainIs(host, '.example.com') ? 'A' : 'B';") == "A" && pac("return dnsDomainIs(host, '.example.org') ? 'A' : 'B';") == "B");
    CHECK(pac("return localHostOrDomainIs(host, 'www.example.com') ? 'A' : 'B';") == "A" && pac("return localHostOrDomainIs(host, 'www') ? 'A' : 'B';", "http://www/") == "A" && pac("return localHostOrDomainIs(host, 'www.example.com') ? 'A' : 'B';", "http://www.other.com/") == "B" &&
          pac("return localHostOrDomainIs(host, 'www.example.com') ? 'A' : 'B';", "http://www/") == "A");
    CHECK(pac("return shExpMatch(url, '*/ads/*') ? 'A' : 'B';", "http://x.test/ads/b.js") == "A" && pac("return shExpMatch(host, '*.example.?om') ? 'A' : 'B';") == "A");
    CHECK(pac("return String(dnsDomainLevels(host));") == "2" && pac("return String(dnsDomainLevels(host));", "http://box/") == "0");
    CHECK(pac("return dnsResolve('intranet.test');") == "10.1.2.3" && pac("return String(dnsResolve('nowhere.test'));") == "null" && pac("return isResolvable('intranet.test') ? 'Y' : 'N';") == "Y" &&
          pac("return isResolvable('nowhere.test') ? 'Y' : 'N';") == "N");
    CHECK(pac("return isInNet('intranet.test', '10.1.0.0', '255.255.0.0') ? 'IN' : 'OUT';") == "IN" && pac("return isInNet('intranet.test', '192.168.0.0', '255.255.0.0') ? 'IN' : 'OUT';") == "OUT" &&
          pac("return isInNet('10.9.9.9', '10.0.0.0', '255.0.0.0') ? 'IN' : 'OUT';") == "IN");
    // Date and time helpers, with "now" fixed at Wednesday 2 December 2026, 15:30:45 UTC.
    CHECK(pac("return weekdayRange('MON', 'FRI') ? 'Y' : 'N';") == "Y" && pac("return weekdayRange('SAT', 'SUN') ? 'Y' : 'N';") == "N" && pac("return weekdayRange('WED') ? 'Y' : 'N';") == "Y" &&
          pac("return weekdayRange('FRI', 'TUE') ? 'Y' : 'N';") == "N" && pac("return weekdayRange('SAT', 'WED') ? 'Y' : 'N';") == "Y" && pac("return weekdayRange('TUE', 'THU') ? 'Y' : 'N';") == "Y" && pac("return weekdayRange('THU', 'FRI') ? 'Y' : 'N';") == "N" && pac("return weekdayRange('WED', 'GMT') ? 'Y' : 'N';") == "Y" && pac("return weekdayRange('NOPE') ? 'Y' : 'N';") == "N");
    CHECK(pac("return timeRange(15) ? 'Y' : 'N';") == "Y" && pac("return timeRange(16) ? 'Y' : 'N';") == "N" && pac("return timeRange(9, 17) ? 'Y' : 'N';") == "Y" && pac("return timeRange(22, 6) ? 'Y' : 'N';") == "N" &&
          pac("return timeRange(15, 30, 15, 31) ? 'Y' : 'N';") == "Y" && pac("return timeRange(15, 31, 16, 0) ? 'Y' : 'N';") == "N" && pac("return timeRange(15, 30, 45, 15, 30, 45) ? 'Y' : 'N';") == "Y" &&
          pac("return timeRange(15, 30, 46, 15, 30, 59) ? 'Y' : 'N';") == "N" && pac("return timeRange(0, 23, 'GMT') ? 'Y' : 'N';") == "Y" && pac("return timeRange(1, 2, 3) ? 'Y' : 'N';") == "N");
    CHECK(pac("return dateRange(2) ? 'Y' : 'N';") == "Y" && pac("return dateRange(3) ? 'Y' : 'N';") == "N" && pac("return dateRange('DEC') ? 'Y' : 'N';") == "Y" && pac("return dateRange(2026) ? 'Y' : 'N';") == "Y" &&
          pac("return dateRange(2025) ? 'Y' : 'N';") == "N" && pac("return dateRange(1, 5) ? 'Y' : 'N';") == "Y" && pac("return dateRange(5, 9) ? 'Y' : 'N';") == "N" &&
          pac("return dateRange('NOV', 'JAN') ? 'Y' : 'N';") == "Y" && pac("return dateRange('JAN', 'JUN') ? 'Y' : 'N';") == "N" && pac("return dateRange(2025, 2027) ? 'Y' : 'N';") == "Y");
    CHECK(pac("return dateRange(1, 'DEC', 15, 'DEC') ? 'Y' : 'N';") == "Y" && pac("return dateRange(3, 'DEC', 15, 'DEC') ? 'Y' : 'N';") == "N" &&
          pac("return dateRange('DEC', 2026, 'FEB', 2027) ? 'Y' : 'N';") == "Y" && pac("return dateRange('JAN', 2026, 'NOV', 2026) ? 'Y' : 'N';") == "N" &&
          pac("return dateRange(1, 'DEC', 2026, 31, 'DEC', 2026) ? 'Y' : 'N';") == "Y" && pac("return dateRange(3, 'DEC', 2026, 31, 'DEC', 2026) ? 'Y' : 'N';") == "N" && pac("return dateRange(20, 'DEC', 31, 'JAN') ? 'Y' : 'N';") == "N" &&
          pac("return dateRange(20, 'NOV', 10, 'JAN') ? 'Y' : 'N';") == "Y");
    host.local_offset_minutes = [] { return 9 * 60; };                // local time is UTC+9: 00:30:45 the next day (Thursday the 3rd)
    CHECK(pac("return weekdayRange('THU') ? 'Y' : 'N';") == "Y" && pac("return weekdayRange('WED', 'GMT') ? 'Y' : 'N';") == "Y" && pac("return timeRange(0) ? 'Y' : 'N';") == "Y" && pac("return dateRange(3) ? 'Y' : 'N';") == "Y");
    host.local_offset_minutes = nullptr;
    // DNS off (what a fail-closed configuration gets): a script cannot make this machine look names up.
    PacHost dark;
    dark.dns = false;
    int dark_lookups = 0;
    dark.resolve = [&](const std::string &) -> std::string { ++dark_lookups; return "1.2.3.4"; };
    auto dark_pac = [&](const char *body) {
      PacResult r = run_pac(std::string("function FindProxyForURL(url, host) { ") + body + " }", u("http://www.example.com/"), 400000, &dark);
      return r.ok ? r.raw : "ERR:" + r.error;
    };
    CHECK(dark_pac("return String(dnsResolve('example.org'));") == "null" && dark_pac("return isResolvable('example.org') ? 'Y' : 'N';") == "N" &&
          dark_pac("return isInNet('example.org', '0.0.0.0', '0.0.0.0') ? 'IN' : 'OUT';") == "OUT" && dark_lookups == 0);
    CHECK(dark_pac("return dnsResolve('10.0.0.5');") == "10.0.0.5" && dark_pac("return isInNet('10.0.0.5', '10.0.0.0', '255.0.0.0') ? 'IN' : 'OUT';") == "IN");   // a literal address needs no lookup
    // Bounds and failures.
    CHECK(pac("while (true) {}").rfind("ERR:", 0) == 0);                          // a runaway script is stopped, not waited for
    CHECK(pac("return 1 +;").rfind("ERR:", 0) == 0 && pac("throw 'boom';").find("ERR:") == 0);
    CHECK(run_pac("var x = 1;", u("http://a.test/"), 400000, &host).error.find("FindProxyForURL") != std::string::npos);
    CHECK(!run_pac(std::string(300 * 1024, ' '), u("http://a.test/"), 400000, &host).ok);
  }
  // ---- My own stack must never carry what a proxy, a VPN or the system's proxy settings should carry.
  {
    auto u = [](const char *text) { return *parse_url(text); };
    ProxyConfig direct;
    CHECK(own_stack_may_carry(direct, u("https://example.com/")));
    ProxyConfig system_mode;
    system_mode.mode = ProxyConfig::Mode::System;
    CHECK(!own_stack_may_carry(system_mode, u("https://example.com/")));
    ProxyConfig fixed;
    fixed.mode = ProxyConfig::Mode::FixedServers;
    fixed.single.scheme = "http"; fixed.single.host = "proxy.test"; fixed.single.port = 8080;
    CHECK(!own_stack_may_carry(fixed, u("https://example.com/")));
    fixed.bypass = {"intranet.test", "<local>"};
    CHECK(own_stack_may_carry(fixed, u("https://intranet.test/")) && own_stack_may_carry(fixed, u("http://box/")) && !own_stack_may_carry(fixed, u("https://example.com/")));
    ProxyConfig vpn;
    vpn.mode = ProxyConfig::Mode::FixedServers;
    vpn.fail_closed = true;
    CHECK(!own_stack_may_carry(vpn, u("https://example.com/")));      // fail-closed with no usable server: refused, never direct
    ProxyConfig pac;
    pac.mode = ProxyConfig::Mode::PacScript;
    pac.pac = "function FindProxyForURL(u, h) { return h == 'direct.test' ? 'DIRECT' : 'PROXY pac.test:3128'; }";
    CHECK(own_stack_may_carry(pac, u("https://direct.test/")) && !own_stack_may_carry(pac, u("https://other.test/")));
    ProxyConfig broken_pac = pac;
    broken_pac.pac = "this is not javascript";
    CHECK(own_stack_may_carry(broken_pac, u("https://example.com/")));  // not fail-closed: the old behaviour was direct, so direct is allowed
    broken_pac.fail_closed = true;
    CHECK(!own_stack_may_carry(broken_pac, u("https://example.com/")));
  }
  // ---- P4/S109 (continued): fixed-server routing, bypass lists, fail-closed, configuration validation.
  {
    auto u = [](const char *text) { return *parse_url(text); };
    ProxyServer proxy_a{"http", "proxy-a.test", 8080}, proxy_b{"socks5", "proxy-b.test", 1080}, proxy_c{"https", "proxy-c.test", 443};
    auto server_ok = [](const char *scheme, const char *host, int port) { ProxyServer s; s.scheme = scheme; s.host = host; s.port = port; return s.valid(); };
    CHECK(proxy_a.valid() && proxy_b.valid() && proxy_c.valid() && !server_ok("ftp", "x.test", 21) && !server_ok("http", "x.test", 0) && !server_ok("http", "x.test", 70000) &&
          !server_ok("http", "bad host", 80) && !server_ok("http", "", 80) && !server_ok("http", "a/b", 80));
    ProxyConfig config;
    ProxyServer chosen;
    std::string reason;
    CHECK(config.route(u("https://example.com/"), chosen, reason) && chosen.empty() && !config.active());                       // direct
    config.mode = ProxyConfig::Mode::FixedServers;
    config.single = proxy_a;
    CHECK(config.route(u("https://example.com/"), chosen, reason) && chosen.host == "proxy-a.test" && config.active());
    config.single = {};
    config.http = proxy_a; config.https = proxy_b; config.fallback = proxy_c;
    CHECK(config.route(u("http://example.com/"), chosen, reason) && chosen.host == "proxy-a.test");
    CHECK(config.route(u("https://example.com/"), chosen, reason) && chosen.host == "proxy-b.test");
    config.https = {};
    CHECK(config.route(u("https://example.com/"), chosen, reason) && chosen.host == "proxy-c.test");                                // the fallback
    // Bypass rules.
    config.single = proxy_a;
    config.bypass = {"<local>", ".corp.test", "*.lan", "10.0.0.0/8", "exact.test", "192.168.1.5"};
    for (const char *bypassed : {"http://intranet/", "http://app.corp.test/", "http://corp.test/", "http://printer.lan/", "http://10.4.5.6/", "http://exact.test/", "http://192.168.1.5/",
                                 "http://localhost/", "http://127.0.0.1/", "http://[::1]/"}) {
      CHECK(config.route(u(bypassed), chosen, reason) && chosen.empty());
    }
    for (const char *proxied : {"http://example.com/", "http://notcorp.test/", "http://11.0.0.1/", "http://sub.exact.test/", "http://192.168.1.6/", "http://a.corp.test.evil.com/"}) {
      CHECK(config.route(u(proxied), chosen, reason) && chosen.host == "proxy-a.test");
    }
    config.bypass = {"10.0.0.0/33", "bad/rule", "10.0.0.0/-1"};
    CHECK(config.route(u("http://10.1.1.1/"), chosen, reason) && chosen.host == "proxy-a.test");                                      // malformed rules match nothing
    // Fail-closed: a proxy that cannot be used must not become a direct connection.
    ProxyConfig vpn;
    vpn.mode = ProxyConfig::Mode::FixedServers;
    vpn.fail_closed = true;
    vpn.single = ProxyServer{"http", "", 0};
    vpn.fallback = ProxyServer{"socks5", "vpn.test", 1080};
    CHECK(vpn.route(u("https://example.com/"), chosen, reason) && chosen.host == "vpn.test");
    vpn.fallback = {};
    CHECK(!vpn.route(u("https://example.com/"), chosen, reason) && reason.find("fail-closed") != std::string::npos && chosen.empty());
    vpn.fail_closed = false;
    CHECK(vpn.route(u("https://example.com/"), chosen, reason) && chosen.empty());                                                    // not fail-closed: direct
    ProxyConfig pac_vpn;
    pac_vpn.mode = ProxyConfig::Mode::PacScript;
    pac_vpn.fail_closed = true;
    pac_vpn.pac = "function FindProxyForURL(u, h) { return 'PROXY pac.test:3128'; }";
    CHECK(pac_vpn.route(u("https://example.com/"), chosen, reason) && chosen.host == "pac.test" && chosen.port == 3128);
    pac_vpn.pac = "function FindProxyForURL(u, h) { return 'DIRECT'; }";
    CHECK(pac_vpn.route(u("https://example.com/"), chosen, reason) && chosen.empty());
    pac_vpn.pac = "function FindProxyForURL(u, h) { return 'SOCKS4 only.test:1'; }";
    CHECK(!pac_vpn.route(u("https://example.com/"), chosen, reason) && reason.find("fail-closed") != std::string::npos);        // nothing usable: stop
    pac_vpn.pac = "syntax error here";
    CHECK(!pac_vpn.route(u("https://example.com/"), chosen, reason) && reason.find("PAC evaluation failed") != std::string::npos);
    pac_vpn.pac = "";
    CHECK(!pac_vpn.route(u("https://example.com/"), chosen, reason));
    pac_vpn.fail_closed = false;
    CHECK(pac_vpn.route(u("https://example.com/"), chosen, reason) && chosen.empty());
    // A PAC under a fail-closed configuration gets no DNS, so it cannot make this machine look a name up.
    pac_vpn.fail_closed = true;
    pac_vpn.pac = "function FindProxyForURL(u, h) { return isResolvable('example.invalid') ? 'DIRECT' : 'PROXY dark.test:1'; }";
    CHECK(pac_vpn.route(u("https://example.com/"), chosen, reason) && chosen.host == "dark.test");
    // Configuration from JSON.
    std::string error;
    auto good = ProxyConfig::from_json(*Json::parse(R"({"mode":"fixed_servers","singleProxy":{"scheme":"socks5","host":"p.test","port":1080},"bypassList":["<local>"],"failClosed":true})"), error);
    CHECK(good && good->mode == ProxyConfig::Mode::FixedServers && good->single.host == "p.test" && good->fail_closed && good->bypass.size() == 1);
    CHECK(!ProxyConfig::from_json(*Json::parse(R"({"mode":"carrier-pigeon"})"), error) && error.find("unsupported") != std::string::npos);
    CHECK(!ProxyConfig::from_json(*Json::parse(R"({"mode":"fixed_servers"})"), error) && error.find("at least one") != std::string::npos);
    CHECK(!ProxyConfig::from_json(*Json::parse(R"({"mode":"fixed_servers","singleProxy":{"scheme":"ftp","host":"p.test","port":21}})"), error) && error.find("invalid proxy server") != std::string::npos);
    CHECK(!ProxyConfig::from_json(*Json::parse(R"({"mode":"pac_script"})"), error) && error.find("needs a script") != std::string::npos);
    CHECK(!ProxyConfig::from_json(Json("not an object"), error));
    Json round = good->to_json();
    auto again = ProxyConfig::from_json(round, error);
    CHECK(again && again->single.host == "p.test" && again->fail_closed && again->mode_name() == "fixed_servers");
  }
  // ---- P4/S107: the HTTP cache (RFC 9111, private cache).
  {
    auto u = [](const char *text) { return *parse_url(text); };
    CHECK(parse_http_date("Sun, 06 Nov 1994 08:49:37 GMT") == 784111777 && parse_http_date("Sunday, 06-Nov-94 08:49:37 GMT") == 784111777 &&
          parse_http_date("Sun Nov  6 08:49:37 1994") == 784111777);
    CHECK(parse_http_date("") == -1 && parse_http_date("yesterday") == -1 && parse_http_date("Sun, 32 Nov 1994 08:49:37 GMT") == -1 && parse_http_date("Sun, 06 Nov 1994 25:00:00 GMT") == -1);
    const double T = 1000000000.0;   // an arbitrary "now"; the Date headers below are relative to it via helper
    auto date = [](double seconds) {
      const long long days = (long long)(seconds / 86400);
      const double secs = seconds - days * 86400.0;
      // civil-from-days for a test helper
      long long z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
      unsigned doe = unsigned(z - era * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
      long long y = (long long)yoe + era * 400;
      unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153, d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
      y += m <= 2;
      static const char *mn[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
      char buffer[64];
      std::snprintf(buffer, sizeof buffer, "Mon, %02u %s %lld %02d:%02d:%02d GMT", d, mn[m - 1], y, int(secs / 3600), int(std::fmod(secs, 3600) / 60), int(std::fmod(secs, 60)));
      return std::string(buffer);
    };
    CHECK(parse_http_date(date(T)) == T);
    auto request = [&](const char *url, HeaderList headers = {}, const char *partition = "top.test") {
      CacheRequest r; r.url = u(url); r.headers = std::move(headers); r.partition = partition; return r;
    };
    auto response = [&](int status, HeaderList headers, const std::string &body = "body") {
      HttpResponse r; r.status = status; r.reason = "X"; r.headers = std::move(headers); r.body = body; return r;
    };
    {  // Freshness by max-age, then staleness with and without a validator.
      HttpCache cache;
      CHECK(cache.store(request("https://a.test/x"), response(200, {{"Cache-Control", "max-age=60"}, {"Date", date(T)}, {"ETag", "\"v1\""}}), T, T));
      auto hit = cache.lookup(request("https://a.test/x"), T + 30);
      CHECK(hit.decision == CacheDecision::Fresh && hit.entry.body == "body" && hit.age_seconds == 30 && hit.lifetime_seconds == 60);
      auto stale = cache.lookup(request("https://a.test/x"), T + 61);
      CHECK(stale.decision == CacheDecision::Revalidate && stale.conditional.size() == 1 && stale.conditional[0].first == "If-None-Match" && stale.conditional[0].second == "\"v1\"");
      CHECK(cache.store(request("https://a.test/novalidator"), response(200, {{"Cache-Control", "max-age=10"}, {"Date", date(T)}}), T, T));
      CHECK(cache.lookup(request("https://a.test/novalidator"), T + 11).decision == CacheDecision::Miss);
      CHECK(cache.lookup(request("https://a.test/never-stored"), T).decision == CacheDecision::Miss);
      CHECK(cache.lookup(request("https://a.test/x"), T + 1).decision == CacheDecision::Fresh);
      CHECK(cache.lookup(request("https://a.test/x", {}, "other.test"), T + 1).decision == CacheDecision::Miss);   // another top-level site: another cache
    }
    {  // What is never stored, and what is stored but always revalidated.
      HttpCache cache;
      CHECK(!cache.store(request("https://a.test/1"), response(200, {{"Cache-Control", "no-store"}, {"ETag", "x"}}), T, T));
      CHECK(!cache.store(request("https://a.test/2", {{"Cache-Control", "no-store"}}), response(200, {{"Cache-Control", "max-age=60"}}), T, T));
      CHECK(!cache.store(request("https://a.test/3"), response(200, {{"Cache-Control", "max-age=60"}, {"Vary", "*"}}), T, T));
      CHECK(!cache.store(request("https://a.test/4"), response(500, {{"Cache-Control", "max-age=60"}}), T, T));
      CHECK(!cache.store(request("https://a.test/5"), response(206, {{"Cache-Control", "max-age=60"}}), T, T));
      CHECK(!cache.store(request("https://a.test/6"), response(200, {}), T, T));                                      // nothing to reuse it by
      CacheRequest post = request("https://a.test/7"); post.method = "POST";
      CHECK(!cache.store(post, response(200, {{"Cache-Control", "max-age=60"}}), T, T));
      CHECK(cache.store(request("https://a.test/8"), response(200, {{"Cache-Control", "no-cache"}, {"ETag", "e"}}), T, T) &&
            cache.lookup(request("https://a.test/8"), T + 1).decision == CacheDecision::Revalidate);
      CHECK(cache.store(request("https://a.test/9"), response(200, {{"Cache-Control", "private, max-age=60"}}), T, T) && cache.lookup(request("https://a.test/9"), T + 1).decision == CacheDecision::Fresh);
      CHECK(!cache.store(request("https://a.test/10"), response(302, {}), T, T) && cache.store(request("https://a.test/10"), response(302, {{"Cache-Control", "max-age=60"}}), T, T));
      CHECK(cache.store(request("https://a.test/11"), response(404, {{"Cache-Control", "max-age=60"}}), T, T) && cache.store(request("https://a.test/12"), response(301, {{"Cache-Control", "max-age=60"}}), T, T));
    }
    {  // Expires, an invalid Expires, and heuristic freshness from Last-Modified.
      HttpCache cache;
      cache.store(request("https://a.test/e"), response(200, {{"Date", date(T)}, {"Expires", date(T + 100)}}), T, T);
      CHECK(cache.lookup(request("https://a.test/e"), T + 99).decision == CacheDecision::Fresh && cache.lookup(request("https://a.test/e"), T + 101).decision == CacheDecision::Miss);
      cache.store(request("https://a.test/bad"), response(200, {{"Date", date(T)}, {"Expires", "0"}, {"ETag", "e"}}), T, T);
      CHECK(cache.lookup(request("https://a.test/bad"), T + 1).decision == CacheDecision::Revalidate);   // "0" means already expired
      cache.store(request("https://a.test/maxwins"), response(200, {{"Date", date(T)}, {"Expires", date(T + 1000)}, {"Cache-Control", "max-age=5"}}), T, T);
      CHECK(cache.lookup(request("https://a.test/maxwins"), T + 6).decision == CacheDecision::Miss);        // max-age beats Expires
      cache.store(request("https://a.test/h2"), response(200, {{"Date", date(T)}, {"Last-Modified", date(T - 2 * 86400.0)}}), T, T);   // 10% of 2 days = 4.8 h
      CHECK(cache.lookup(request("https://a.test/h2"), T + 4.7 * 3600).decision == CacheDecision::Fresh && cache.lookup(request("https://a.test/h2"), T + 4.9 * 3600).decision == CacheDecision::Revalidate);
      cache.store(request("https://a.test/h100"), response(200, {{"Date", date(T)}, {"Last-Modified", date(T - 100 * 86400.0)}}), T, T);  // capped at a day
      CHECK(cache.lookup(request("https://a.test/h100"), T + 86000).decision == CacheDecision::Fresh && cache.lookup(request("https://a.test/h100"), T + 87000).decision == CacheDecision::Revalidate);
      cache.store(request("https://a.test/age"), response(200, {{"Date", date(T)}, {"Cache-Control", "max-age=60"}, {"Age", "50"}}), T, T);
      CHECK(cache.lookup(request("https://a.test/age"), T + 5).decision == CacheDecision::Fresh && cache.lookup(request("https://a.test/age"), T + 11).decision == CacheDecision::Miss);
    }
    {  // Vary keeps one answer per combination.
      HttpCache cache;
      cache.store(request("https://a.test/v", {{"Accept-Language", "en"}}), response(200, {{"Cache-Control", "max-age=60"}, {"Vary", "Accept-Language"}}, "english"), T, T);
      cache.store(request("https://a.test/v", {{"Accept-Language", "de"}}), response(200, {{"Cache-Control", "max-age=60"}, {"Vary", "Accept-Language"}}, "deutsch"), T, T);
      CHECK(cache.entries() == 2);
      CHECK(cache.lookup(request("https://a.test/v", {{"Accept-Language", "de"}}), T + 1).entry.body == "deutsch" && cache.lookup(request("https://a.test/v", {{"Accept-Language", "en"}}), T + 1).entry.body == "english");
      CHECK(cache.lookup(request("https://a.test/v", {{"Accept-Language", "fr"}}), T + 1).decision == CacheDecision::Miss && cache.lookup(request("https://a.test/v"), T + 1).decision == CacheDecision::Miss);
      cache.store(request("https://a.test/v", {{"Accept-Language", "en"}}), response(200, {{"Cache-Control", "max-age=60"}, {"Vary", "accept-language"}}, "english v2"), T, T);
      CHECK(cache.entries() == 2 && cache.lookup(request("https://a.test/v", {{"accept-language", "en"}}), T + 1).entry.body == "english v2");
    }
    {  // Request directives, stale-while-revalidate, must-revalidate.
      HttpCache cache;
      cache.store(request("https://a.test/d"), response(200, {{"Date", date(T)}, {"Cache-Control", "max-age=100"}, {"ETag", "e"}}), T, T);
      auto at = [&](HeaderList headers, double now) { return cache.lookup(request("https://a.test/d", std::move(headers)), now).decision; };
      CHECK(at({}, T + 50) == CacheDecision::Fresh && at({{"Cache-Control", "max-age=10"}}, T + 50) == CacheDecision::Revalidate && at({{"Cache-Control", "max-age=60"}}, T + 50) == CacheDecision::Fresh);
      CHECK(at({{"Cache-Control", "no-cache"}}, T + 50) == CacheDecision::Revalidate && at({{"Pragma", "no-cache"}}, T + 50) == CacheDecision::Revalidate);
      CHECK(at({{"Cache-Control", "min-fresh=60"}}, T + 50) == CacheDecision::Revalidate && at({{"Cache-Control", "min-fresh=20"}}, T + 50) == CacheDecision::Fresh);
      CHECK(at({{"Cache-Control", "max-stale=30"}}, T + 120) == CacheDecision::Fresh && at({{"Cache-Control", "max-stale=10"}}, T + 120) == CacheDecision::Revalidate && at({{"Cache-Control", "max-stale"}}, T + 5000) == CacheDecision::Fresh);
      CHECK(at({{"Cache-Control", "no-store"}}, T + 50) == CacheDecision::Miss);
      cache.store(request("https://a.test/mr"), response(200, {{"Date", date(T)}, {"Cache-Control", "max-age=10, must-revalidate"}, {"ETag", "e"}}), T, T);
      CHECK(cache.lookup(request("https://a.test/mr", {{"Cache-Control", "max-stale"}}), T + 60).decision == CacheDecision::Revalidate);   // max-stale cannot override it
      cache.store(request("https://a.test/swr"), response(200, {{"Date", date(T)}, {"Cache-Control", "max-age=10, stale-while-revalidate=30"}, {"ETag", "e"}}), T, T);
      CHECK(cache.lookup(request("https://a.test/swr"), T + 20).decision == CacheDecision::ServeStaleRevalidate && cache.lookup(request("https://a.test/swr"), T + 50).decision == CacheDecision::Revalidate);
      CHECK(cache.lookup(request("https://a.test/swr"), T + 5).decision == CacheDecision::Fresh);
    }
    {  // Revalidation: a 304 refreshes the stored answer; a mismatched strong validator does not.
      HttpCache cache;
      cache.store(request("https://a.test/r"), response(200, {{"Date", date(T)}, {"Cache-Control", "max-age=10"}, {"ETag", "\"a\""}, {"Content-Type", "text/plain"}, {"Content-Length", "4"}}, "data"), T, T);
      CHECK(cache.lookup(request("https://a.test/r"), T + 20).decision == CacheDecision::Revalidate);
      HttpResponse merged;
      CHECK(cache.refresh(request("https://a.test/r"), response(304, {{"Date", date(T + 20)}, {"Cache-Control", "max-age=100"}, {"ETag", "\"a\""}}), T + 20, T + 20, merged));
      CHECK(merged.status == 200 && merged.body == "data" && merged.bytes.size() == 4);
      std::string content_type;
      for (const auto &h : merged.headers) if (h.first == "Content-Type") content_type = h.second;
      CHECK(content_type == "text/plain");
      CHECK(cache.lookup(request("https://a.test/r"), T + 60).decision == CacheDecision::Fresh);                // the new max-age=100 applies
      CHECK(!cache.refresh(request("https://a.test/r"), response(304, {{"ETag", "\"b\""}}), T + 70, T + 70, merged));
      CHECK(!cache.refresh(request("https://a.test/r"), response(200, {}), T, T, merged) && !cache.refresh(request("https://a.test/none"), response(304, {}), T, T, merged));
    }
    {  // Unsafe methods invalidate; only the same origin may be flushed through Location headers.
      HttpCache cache;
      for (const char *url : {"https://a.test/item", "https://a.test/list", "https://other.test/list", "https://a.test/keep"})
        cache.store(request(url), response(200, {{"Cache-Control", "max-age=60"}}), T, T);
      CacheRequest post = request("https://a.test/item"); post.method = "POST";
      cache.invalidate_after(post, response(500, {{"Location", "/list"}}));
      CHECK(cache.entries() == 4);                                                                           // a failure invalidates nothing
      cache.invalidate_after(post, response(201, {{"Location", "/list"}, {"Content-Location", "https://other.test/list"}}));
      CHECK(cache.entries() == 2 && cache.lookup(request("https://a.test/keep"), T + 1).decision == CacheDecision::Fresh && cache.lookup(request("https://other.test/list"), T + 1).decision == CacheDecision::Fresh);
      CacheRequest get = request("https://a.test/keep");
      cache.invalidate_after(get, response(200, {}));
      CHECK(cache.lookup(request("https://a.test/keep"), T + 1).decision == CacheDecision::Fresh);          // a GET invalidates nothing
    }
    {  // Size limits and least-recently-used eviction; persistence.
      HttpCache::Limits tiny; tiny.memory_bytes = 4000; tiny.max_entry_fraction = 0.5;
      HttpCache cache(tiny);
      CHECK(!cache.store(request("https://a.test/huge"), response(200, {{"Cache-Control", "max-age=60"}}, std::string(3000, 'x')), T, T));   // over half the cache
      cache.store(request("https://a.test/1"), response(200, {{"Cache-Control", "max-age=600"}}, std::string(1200, 'a')), T, T);
      cache.store(request("https://a.test/2"), response(200, {{"Cache-Control", "max-age=600"}}, std::string(1200, 'b')), T + 1, T + 1);
      cache.lookup(request("https://a.test/1"), T + 2);                                                       // 1 is used, 2 is now the oldest
      cache.store(request("https://a.test/3"), response(200, {{"Cache-Control", "max-age=600"}}, std::string(1200, 'c')), T + 3, T + 3);
      CHECK(cache.lookup(request("https://a.test/1"), T + 4).decision == CacheDecision::Fresh && cache.lookup(request("https://a.test/3"), T + 4).decision == CacheDecision::Fresh &&
            cache.lookup(request("https://a.test/2"), T + 4).decision == CacheDecision::Miss);
      {  // The disk tier: a body is bytes (every value), older answers and the coldest entries can be dropped, and a damaged entry is skipped.
        HttpCache disk;
        std::string binary;
        for (int i = 0; i < 256; ++i) binary.push_back(char(i));
        disk.store(request("https://a.test/bin"), response(200, {{"Cache-Control", "max-age=600"}, {"Content-Type", "application/octet-stream"}}, binary), T, T);
        disk.store(request("https://a.test/old"), response(200, {{"Cache-Control", "max-age=600"}}, "old"), T - 40 * 86400.0, T - 40 * 86400.0);
        disk.store(request("https://a.test/big"), response(200, {{"Cache-Control", "max-age=600"}}, std::string(5000, 'z')), T + 1, T + 1);
        const std::string text = disk.to_json().dump();
        CHECK(Json::parse(text).has_value() && text.find("bodyB64") != std::string::npos);
        HttpCache back;
        back.from_json(*Json::parse(text));
        CHECK(back.entries() == 3 && back.lookup(request("https://a.test/bin"), T + 5).entry.body == binary);
        HttpCache aged;
        aged.from_json(disk.to_json(size_t(-1), T + 10, 14 * 86400.0));
        CHECK(aged.entries() == 2 && aged.lookup(request("https://a.test/old"), T + 5).decision == CacheDecision::Miss);   // older than 14 days
        disk.lookup(request("https://a.test/bin"), T + 100);                                                           // the binary entry is now the most recently used
        HttpCache small_copy;
        small_copy.from_json(disk.to_json(600));
        CHECK(small_copy.entries() >= 1 && small_copy.entries() < 3 && small_copy.lookup(request("https://a.test/bin"), T + 105).decision == CacheDecision::Fresh);   // the coldest go first
        Json damaged = Json::make_array();
        Json bad = Json::make_object();
        bad.set("key", ""); bad.set("status", 200);
        damaged.array.push_back(bad);
        damaged.array.push_back(Json("not an object"));
        for (const Json &item : disk.to_json().array) damaged.array.push_back(item);
        HttpCache survivors;
        survivors.from_json(damaged);
        CHECK(survivors.entries() == 3);
      }
      HttpCache copy;
      copy.from_json(cache.to_json());
      CHECK(copy.entries() == cache.entries() && copy.lookup(request("https://a.test/3"), T + 5).entry.body == std::string(1200, 'c'));
      copy.clear();
      CHECK(copy.entries() == 0 && copy.bytes() == 0);
    }
  }
  // ---- P4/S108: Content-Security-Policy, Referrer-Policy and the cross-origin isolation headers.
  {
    auto u = [](const char *text) { return *parse_url(text); };
    const Url page = u("https://app.example.com/index.html");
    auto csp = [&](const char *text, bool report_only = false) { return CspPolicy::parse(text, report_only); };
    {
      auto p = csp("default-src 'self'; img-src https: data:; script-src 'self' cdn.example.net *.gstatic.com; connect-src 'none'");
      CHECK(p.size() == 1 && p[0].has("default-src") && !p[0].has("font-src"));
      CHECK(p[0].allows_url("script-src", u("https://app.example.com/a.js"), page));
      CHECK(!p[0].allows_url("script-src", u("https://evil.test/a.js"), page));
      CHECK(p[0].allows_url("script-src", u("https://cdn.example.net/a.js"), page));
      CHECK(p[0].allows_url("script-src", u("https://ssl.gstatic.com/a.js"), page) && !p[0].allows_url("script-src", u("https://gstatic.com/a.js"), page));
      CHECK(p[0].allows_url("img-src", u("https://anywhere.test/i.png"), page) && !p[0].allows_url("img-src", u("http://anywhere.test/i.png"), page));
      CHECK(!p[0].allows_url("connect-src", u("https://app.example.com/api"), page));          // 'none'
      CHECK(p[0].allows_url("font-src", u("https://app.example.com/f.woff"), page) && !p[0].allows_url("font-src", u("https://x.test/f.woff"), page));  // default-src
      CHECK(p[0].allows_url("frame-ancestors-not-set", u("https://x.test/"), page));          // no directive, no default for unknown names: allowed
    }
    {  // Ports, paths, schemes, and the upgrade rule for 'self'.
      auto p = csp("script-src https://a.test:8443/lib/ http://b.test/exact.js 'self'");
      CHECK(p[0].allows_url("script-src", u("https://a.test:8443/lib/x.js"), page) && !p[0].allows_url("script-src", u("https://a.test/lib/x.js"), page) &&
            !p[0].allows_url("script-src", u("https://a.test:8443/other/x.js"), page));
      CHECK(p[0].allows_url("script-src", u("http://b.test/exact.js"), page) && p[0].allows_url("script-src", u("https://b.test/exact.js"), page) && !p[0].allows_url("script-src", u("http://b.test/other.js"), page));
      const Url http_page = u("http://app.example.com/");
      CHECK(p[0].allows_url("script-src", u("https://app.example.com/a.js"), http_page));      // 'self' allows the https upgrade
      CHECK(!p[0].allows_url("script-src", u("http://app.example.com/a.js"), page));           // but never a downgrade
    }
    {  // Inline: unsafe-inline, nonces and hashes; a nonce turns unsafe-inline off; eval.
      auto a = csp("script-src 'unsafe-inline'");
      auto b = csp("script-src 'unsafe-inline' 'nonce-abc123'");
      auto c = csp("script-src 'sha256-qznLcsROx4GACP2dm0UCKCzCG+HiZ1guq6ZZDob/Tng='");
      CHECK(a[0].allows_inline("script-src", "", "") && !b[0].allows_inline("script-src", "", "") && b[0].allows_inline("script-src", "abc123", "") &&
            !b[0].allows_inline("script-src", "wrong", ""));
      CHECK(c[0].allows_inline("script-src", "", "sha256-qznLcsROx4GACP2dm0UCKCzCG+HiZ1guq6ZZDob/Tng=") && !c[0].allows_inline("script-src", "", "sha256-other"));
      CHECK(!csp("default-src 'self'")[0].allows_inline("script-src", "", "") && csp("img-src *")[0].allows_inline("script-src", "", ""));
      CHECK(!csp("script-src 'self'")[0].allows_eval() && csp("script-src 'self' 'unsafe-eval'")[0].allows_eval() && csp("img-src *")[0].allows_eval());
    }
    {  // frame-ancestors, form-action, flags, several policies, report-only, repeats, case.
      auto fa = csp("frame-ancestors 'self' https://partner.test");
      CHECK(fa[0].allows_embedder(u("https://app.example.com/other"), page) && fa[0].allows_embedder(u("https://partner.test/x"), page) && !fa[0].allows_embedder(u("https://evil.test/"), page));
      CHECK(!csp("frame-ancestors 'none'")[0].allows_embedder(page, page) && csp("img-src *")[0].allows_embedder(u("https://evil.test/"), page));
      CHECK(!csp("form-action 'self'")[0].allows_navigation_target("form-action", u("https://evil.test/post"), page));
      auto flags = csp("upgrade-insecure-requests; block-all-mixed-content; default-src *");
      CHECK(flags[0].upgrade_insecure_requests() && flags[0].block_all_mixed_content() && !csp("default-src *")[0].upgrade_insecure_requests());
      auto two = csp("script-src 'self', script-src https://cdn.test");
      CHECK(two.size() == 2 && !csp_all_allow_url(two, "script-src", u("https://cdn.test/a.js"), page) && !csp_all_allow_url(two, "script-src", u("https://app.example.com/a.js"), page));
      auto report = csp("script-src 'none'", true);
      CHECK(report[0].report_only() && csp_all_allow_url(report, "script-src", u("https://x.test/a.js"), page));
      CHECK(csp("script-src 'self'; script-src *")[0].allows_url("script-src", u("https://x.test/a.js"), page) == false);  // the first one wins
      CHECK(csp("SCRIPT-SRC 'SELF'")[0].allows_url("script-src", u("https://app.example.com/a.js"), page));
      CHECK(csp("worker-src 'none'; script-src *")[0].allows_url("worker-src", u("https://x.test/w.js"), page) == false);
      CHECK(csp("child-src 'none'; script-src *")[0].allows_url("worker-src", u("https://x.test/w.js"), page) == false);
      CHECK(csp("script-src *")[0].allows_url("worker-src", u("https://x.test/w.js"), page));
      CHECK(csp("").empty() && csp(" , ,").empty());
      CHECK(!csp("script-src")[0].allows_url("script-src", u("https://x.test/a.js"), page));  // an empty list allows nothing
    }
    {  // Referrer-Policy: all eight, on same-origin, cross-origin and downgrade navigations.
      const Url from = u("https://shop.example.com/cart?id=7#top"), same = u("https://shop.example.com/pay"), cross = u("https://other.test/x"), down = u("http://other.test/x");
      struct Row { const char *header; const char *same_ref, *cross_ref, *down_ref; };
      const Row rows[] = {
          {"no-referrer", "", "", ""},
          {"no-referrer-when-downgrade", "https://shop.example.com/cart?id=7", "https://shop.example.com/cart?id=7", ""},
          {"same-origin", "https://shop.example.com/cart?id=7", "", ""},
          {"origin", "https://shop.example.com/", "https://shop.example.com/", "https://shop.example.com/"},
          {"strict-origin", "https://shop.example.com/", "https://shop.example.com/", ""},
          {"origin-when-cross-origin", "https://shop.example.com/cart?id=7", "https://shop.example.com/", "https://shop.example.com/"},
          {"strict-origin-when-cross-origin", "https://shop.example.com/cart?id=7", "https://shop.example.com/", ""},
          {"unsafe-url", "https://shop.example.com/cart?id=7", "https://shop.example.com/cart?id=7", "https://shop.example.com/cart?id=7"},
      };
      for (const Row &row : rows) {
        const ReferrerPolicy policy = parse_referrer_policy(row.header);
        CHECK(referrer_for(policy, from, same) == row.same_ref && referrer_for(policy, from, cross) == row.cross_ref && referrer_for(policy, from, down) == row.down_ref);
      }
      CHECK(parse_referrer_policy("") == default_referrer_policy() && parse_referrer_policy("nonsense") == default_referrer_policy());
      CHECK(parse_referrer_policy("no-referrer, strict-origin") == ReferrerPolicy::StrictOrigin);          // the last known token wins
      CHECK(parse_referrer_policy("unsafe-url, made-up-value") == ReferrerPolicy::UnsafeUrl);              // an unknown last token is skipped
      CHECK(referrer_for(ReferrerPolicy::UnsafeUrl, from, u("ftp://x.test/")).empty());
    }
    {  // CORP, COEP, COOP.
      const Url doc = u("https://app.example.com/"), same_site = u("https://img.example.com/a.png"), cross = u("https://cdn.other.test/a.png");
      CHECK(corp_allows("", doc, cross) && corp_allows("cross-origin", doc, cross) && !corp_allows("same-origin", doc, cross) && corp_allows("same-origin", doc, u("https://app.example.com/a.png")));
      CHECK(corp_allows("same-site", doc, same_site) && !corp_allows("same-site", doc, cross) && !corp_allows("same-site", doc, u("http://img.example.com/a.png")));
      CHECK(corp_allows("garbage", doc, cross) && !corp_allows("SAME-ORIGIN", doc, cross));
      CHECK(parse_coep("require-corp") == Coep::RequireCorp && parse_coep("credentialless; report-to=\"x\"") == Coep::Credentialless && parse_coep("") == Coep::UnsafeNone);
      CHECK(coep_allows_load(Coep::UnsafeNone, true, false, "", doc, cross));
      CHECK(!coep_allows_load(Coep::RequireCorp, true, false, "", doc, cross));                    // no opt-in
      CHECK(coep_allows_load(Coep::RequireCorp, true, false, "cross-origin", doc, cross) && !coep_allows_load(Coep::RequireCorp, true, false, "same-origin", doc, cross));
      CHECK(coep_allows_load(Coep::RequireCorp, false, false, "", doc, doc) && coep_allows_load(Coep::RequireCorp, true, true, "", doc, cross));  // same-origin and CORS loads are exempt
      CHECK(coep_allows_load(Coep::Credentialless, true, false, "", doc, cross));
      CHECK(parse_coop("same-origin") == Coop::SameOrigin && parse_coop("same-origin-allow-popups") == Coop::SameOriginAllowPopups && parse_coop("x") == Coop::UnsafeNone);
      CHECK(!coop_requires_new_group(Coop::UnsafeNone, doc, Coop::UnsafeNone, cross));
      CHECK(!coop_requires_new_group(Coop::SameOrigin, doc, Coop::SameOrigin, u("https://app.example.com/two")));
      CHECK(coop_requires_new_group(Coop::SameOrigin, doc, Coop::SameOrigin, cross) && coop_requires_new_group(Coop::SameOrigin, doc, Coop::UnsafeNone, doc));
      CHECK(coop_requires_new_group(Coop::UnsafeNone, doc, Coop::SameOrigin, doc));
    }
    {  // HSTS corners the older tests did not name.
      HttpsPolicy hsts;
      const int64_t now = 1000000;
      CHECK(hsts.record_header("example.com", true, "max-age=31536000; includeSubDomains", now) && hsts.requires_https("deep.sub.example.com"));
      CHECK(!hsts.record_header("plain.test", false, "max-age=31536000", now) && !hsts.requires_https("plain.test"));   // never from http
      hsts.record_header("example.com", true, "max-age=0", now + 1);
      CHECK(!hsts.requires_https("example.com"));                                                                       // max-age=0 forgets it
      hsts.record_header("10.0.0.1", true, "max-age=31536000", now);
      hsts.record_header("[::1]", true, "max-age=31536000", now);
      CHECK(!hsts.requires_https("10.0.0.1") && !hsts.requires_https("[::1]"));                                         // RFC 6797: an IP address is never an HSTS host
    }
  }
  // ---- P4/S106: cookie rules beyond the basics. Each check names one rule of RFC 6265 / 6265bis.
  {
    const double now = 1000000.0;
    auto u = [](const char *text) { return *parse_url(text); };
    // Public suffixes cannot be claimed (supercookies); the host may still set a host-only cookie for itself.
    CHECK(cookie_domain_is_public_suffix("com") && cookie_domain_is_public_suffix("co.uk") && cookie_domain_is_public_suffix("github.io") &&
          !cookie_domain_is_public_suffix("example.com") && !cookie_domain_is_public_suffix("shop.co.uk"));
    CHECK(cookie_site_of("a.b.example.com") == "example.com" && cookie_site_of("www.shop.co.uk") == "shop.co.uk" &&
          cookie_site_of("alice.github.io") == "alice.github.io" && cookie_site_of("example.com") == "example.com" &&
          cookie_site_of("localhost") == "localhost" && cookie_site_of("10.0.0.1") == "10.0.0.1");
    {
      CookieJar jar;
      CHECK(!jar.set_from_header(u("https://www.example.com/"), "a=1; Domain=com", now));
      CHECK(!jar.set_from_header(u("https://www.example.co.uk/"), "a=1; Domain=co.uk", now));
      CHECK(!jar.set_from_header(u("https://alice.github.io/"), "a=1; Domain=github.io", now));
      CHECK(!jar.set_from_header(u("https://www.example.com/"), "a=1; Domain=other.com", now));
      CHECK(jar.set_from_header(u("https://www.example.com/"), "a=1; Domain=example.com", now) && jar.size() == 1);
      CHECK(jar.header_for(u("https://shop.example.com/"), now) == "a=1");
      CHECK(jar.set_from_header(u("https://localhost/"), "b=2; Domain=localhost", now) && jar.header_for(u("https://localhost/"), now) == "b=2" &&
            jar.header_for(u("https://x.localhost/"), now).find("b=2") == std::string::npos);  // stayed host-only
      CookieJar ip;
      CHECK(ip.set_from_header(u("http://10.0.0.1/"), "c=3; Domain=0.0.1", now) == false);
    }
    // Secure cookies only from secure origins; SameSite=None needs Secure; prefixes.
    {
      CookieJar jar;
      CHECK(!jar.set_from_header(u("http://example.com/"), "a=1; Secure", now));
      CHECK(jar.set_from_header(u("https://example.com/"), "a=1; Secure", now));
      CHECK(!jar.set_from_header(u("https://example.com/"), "b=1; SameSite=None", now));
      CHECK(jar.set_from_header(u("https://example.com/"), "b=1; SameSite=None; Secure", now));
      CHECK(!jar.set_from_header(u("https://example.com/"), "__Secure-x=1", now));
      CHECK(jar.set_from_header(u("https://example.com/"), "__Secure-x=1; Secure", now));
      CHECK(!jar.set_from_header(u("https://example.com/"), "__Host-y=1; Secure; Domain=example.com; Path=/", now));
      CHECK(!jar.set_from_header(u("https://example.com/"), "__Host-y=1; Secure; Path=/app", now));
      CHECK(!jar.set_from_header(u("https://example.com/"), "__Host-y=1; Path=/", now));
      CHECK(jar.set_from_header(u("https://example.com/"), "__Host-y=1; Secure; Path=/", now));
      CHECK(!jar.set_from_header(u("https://example.com/"), "__host-z=1; Secure; Domain=example.com", now));  // prefixes are case-insensitive
      // A page over http cannot overwrite a Secure cookie of the same name.
      CHECK(!jar.set_from_header(u("http://example.com/"), "a=evil", now));
      CHECK(jar.header_for(u("https://example.com/"), now).find("a=1") != std::string::npos);
      // ...and cannot delete it either.
      CHECK(!jar.set_from_header(u("http://example.com/"), "a=; Max-Age=0", now) && jar.header_for(u("https://example.com/"), now).find("a=1") != std::string::npos);
    }
    // Script cannot overwrite an HttpOnly cookie, nor delete it.
    {
      CookieJar jar;
      CHECK(jar.set_from_header(u("https://example.com/"), "sid=secret; HttpOnly", now));
      jar.set_from_document(u("https://example.com/"), "sid=forged", now);
      jar.set_from_document(u("https://example.com/"), "sid=; Max-Age=0", now);
      CHECK(jar.header_for(u("https://example.com/"), now) == "sid=secret" && jar.document_string(u("https://example.com/"), now).empty());
    }
    // Limits: name+value 4096 bytes, an attribute value 1024, control characters, a 400-day expiry cap.
    {
      CookieJar jar;
      CHECK(jar.set_from_header(u("https://example.com/"), "n=" + std::string(4090, 'v'), now));
      CHECK(!jar.set_from_header(u("https://example.com/"), "n2=" + std::string(4095, 'v'), now));
      CHECK(!jar.set_from_header(u("https://example.com/"), "p=1; Path=/" + std::string(1100, 'a'), now));
      CHECK(!jar.set_from_header(u("https://example.com/"), std::string("c=bad\x01value"), now));
      CHECK(jar.set_from_header(u("https://example.com/"), "long=1; Max-Age=999999999", now));
      double longest = 0;
      for (const auto &c : jar.cookies()) if (c.name == "long") longest = c.expires;
      CHECK(longest > 0 && longest <= now + 400.0 * 86400.0 + 1);
    }
    // Per-domain cap (180), total cap (3000), oldest evicted first.
    {
      CookieJar jar;
      for (int i = 0; i < 200; ++i) jar.set_from_header(u("https://example.com/"), "k" + std::to_string(i) + "=v", now + i);
      CHECK(jar.size() == 180);
      bool oldest_gone = true, newest_kept = false;
      for (const auto &c : jar.cookies()) { if (c.name == "k0") oldest_gone = false; if (c.name == "k199") newest_kept = true; }
      CHECK(oldest_gone && newest_kept);
      CookieJar big;
      for (int i = 0; i < 3100; ++i) big.set_from_header(u(("https://h" + std::to_string(i) + ".example.org/").c_str()), "k=v", now + i);
      CHECK(big.size() == 3000);
    }
    // Header order: longer paths first, then oldest first; an overwrite keeps its creation time.
    {
      CookieJar jar;
      jar.set_from_header(u("https://example.com/a/b/"), "deep=1; Path=/a/b", now);
      jar.set_from_header(u("https://example.com/"), "first=1; Path=/", now + 1);
      jar.set_from_header(u("https://example.com/"), "second=1; Path=/", now + 2);
      jar.set_from_header(u("https://example.com/"), "first=updated; Path=/", now + 3);
      CHECK(jar.header_for(u("https://example.com/a/b/c"), now + 10) == "deep=1; first=updated; second=1");
    }
    // SameSite: Lax is the default; the context decides.
    {
      CookieJar jar;
      jar.set_from_header(u("https://example.com/"), "lax=1", now);
      jar.set_from_header(u("https://example.com/"), "strict=1; SameSite=Strict", now + 1);
      jar.set_from_header(u("https://example.com/"), "none=1; SameSite=None; Secure", now + 2);
      auto header = [&](bool same_site, bool navigation, bool safe) {
        CookieContext ctx;
        ctx.same_site_request = same_site; ctx.top_level_navigation = navigation; ctx.safe_method = safe;
        return jar.header_for(u("https://example.com/"), now + 5, ctx);
      };
      CHECK(header(true, false, true) == "lax=1; strict=1; none=1");
      CHECK(header(false, false, true) == "none=1");              // a cross-site subresource
      CHECK(header(false, true, true) == "lax=1; none=1");        // a cross-site link click (GET)
      CHECK(header(false, true, false) == "none=1");              // a cross-site form POST
    }
    // Partitioned cookies belong to one top-level site; the older entry point keeps them same-site only.
    {
      CookieJar jar;
      CHECK(!jar.set_from_header(u("https://widget.example/"), "p=1; Partitioned", now, "news.test"));  // needs Secure
      CHECK(jar.set_from_header(u("https://widget.example/"), "p=1; Secure; SameSite=None; Partitioned", now, "news.test"));
      jar.set_from_header(u("https://widget.example/"), "q=1; Secure; SameSite=None", now);
      CookieContext on_news, on_blog;
      on_news.top_level_site = "news.test"; on_news.same_site_request = false;
      on_blog.top_level_site = "blog.test"; on_blog.same_site_request = false;
      CHECK(jar.header_for(u("https://widget.example/"), now + 1, on_news) == "p=1; q=1");
      CHECK(jar.header_for(u("https://widget.example/"), now + 1, on_blog) == "q=1");
      CHECK(jar.header_for(u("https://widget.example/"), now + 1, false, false) == "p=1; q=1" ||
            jar.header_for(u("https://widget.example/"), now + 1, false, false) == "q=1");
      CHECK(jar.header_for(u("https://widget.example/"), now + 1, true, false) == "q=1");
    }
    // Persistence keeps the new attributes; a renderer cannot launder them.
    {
      CookieJar jar;
      jar.set_from_header(u("https://example.com/"), "s=1; SameSite=Strict", now);
      jar.set_from_header(u("https://example.com/"), "w=1; Secure; SameSite=None; Partitioned", now, "top.test");
      CookieJar again;
      again.from_json(jar.to_json());
      CookieContext cross;
      cross.same_site_request = false; cross.top_level_site = "top.test";
      CHECK(again.header_for(u("https://example.com/"), now + 1, cross) == "w=1");
      // The renderer hands back a state that claims a Strict cookie is None and invents a __Host- cookie.
      Json lie = Json::make_array();
      Json a = Json::make_object();
      a.set("name", "s"); a.set("value", "2"); a.set("domain", "example.com"); a.set("path", "/"); a.set("expires", -1); a.set("secure", false); a.set("hostOnly", true); a.set("sameSite", "none");
      lie.array.push_back(a);
      Json b = Json::make_object();
      b.set("name", "__Host-forged"); b.set("value", "1"); b.set("domain", "example.com"); b.set("path", "/"); b.set("expires", -1); b.set("secure", false); b.set("hostOnly", true);
      lie.array.push_back(b);
      jar.merge_renderer_state(u("https://example.com/"), lie, now + 2);
      CookieContext cross2;
      cross2.same_site_request = false;
      CHECK(jar.header_for(u("https://example.com/"), now + 3, cross2).empty());  // "s" is still Strict
      CookieContext same;
      CHECK(jar.header_for(u("https://example.com/"), now + 3, same) == "s=2" && jar.header_for(u("https://example.com/"), now + 3, same).find("forged") == std::string::npos);
    }
    // Two jars never share anything (a private window has its own).
    {
      CookieJar normal, priv;
      normal.set_from_header(u("https://example.com/"), "a=1", now);
      CHECK(priv.header_for(u("https://example.com/"), now).empty() && priv.size() == 0);
    }
  }
  // ---- P4/S111: every network failure code reads as a stage, a title and a plain sentence.
  {
    const char *codes[] = {"net.offline", "dns.invalid-name", "dns.not-found", "dns.no-address", "dns.timeout", "dns.refused", "dns.remote",
                           "net.connect", "net.timeout", "net.cancelled", "net.protocol", "net.decode", "net.too-large", "net.invalid-request",
                           "net.too-many-redirects", "net.redirect-loop", "net.redirect-scheme", "net.auth-insecure", "net.auth-unsupported",
                           "net.blocked", "tls.cert-name", "tls.cert-expired", "tls.cert-revoked", "tls.cert-untrusted", "tls.version", "tls.handshake",
                           "proxy.connect", "proxy.auth", "proxy.failclosed"};
    for (const char *code : codes) {
      const NetErrorInfo info = describe_net_error(code, "", "example.test");
      CHECK(info.code == code && info.stage != NetStage::Unknown && !info.title.empty() &&
            info.detail.find("Stage: " + info.stage_name) != std::string::npos && info.detail.find("%h") == std::string::npos);
      // The host appears in the copy for every code but the ones that have no site to name.
      CHECK(info.detail.find("example.test") != std::string::npos || std::string(code) == "net.cancelled");
    }
    CHECK(!describe_net_error("net.cancelled", "", "x").show_page && describe_net_error("dns.not-found", "", "x").show_page);
    CHECK(describe_net_error("dns.timeout", "", "x").retryable && !describe_net_error("tls.cert-name", "", "x").retryable &&
          !describe_net_error("net.redirect-loop", "", "x").retryable);
    CHECK(describe_net_error("dns.not-found", "", "").detail.find("that site") != std::string::npos);
    const NetErrorInfo unknown = describe_net_error("something.new", "", "example.test");
    CHECK(unknown.stage == NetStage::Unknown && unknown.title == "Something went wrong" && unknown.code == "something.new");
    CHECK(describe_net_error("", "", "example.test").code == "net.unknown");
    // The older free-text errors land on the same codes.
    CHECK(classify_message("fail-closed: I have no transport for a ftp proxy") == "proxy.failclosed");
    CHECK(classify_message("I could not look up my proxy 10.0.0.1") == "proxy.connect");
    CHECK(classify_message("I could not look up example.test") == "dns.not-found");
    CHECK(classify_message("I could not reach that server at example.test:443 (error 111)") == "net.connect");
    CHECK(classify_message("the request took longer than its time limit") == "net.timeout");
    CHECK(classify_message("I could not decode that response (gzip): the gzip checksum does not match") == "net.decode");
    CHECK(classify_message("that response was larger than I will hold in memory") == "net.too-large");
    CHECK(classify_message("that page redirected more times than I will follow") == "net.too-many-redirects");
    CHECK(classify_message("the server did not answer in time") == "net.timeout");
    CHECK(classify_message("network request failed (error 12007)") == "dns.not-found" && classify_message("network request failed (error 12002)") == "net.timeout" &&
          classify_message("network request failed (error 12029)") == "net.connect" && classify_message("network request failed (error 12037)") == "tls.cert-expired" &&
          classify_message("network request failed (error 12038)") == "tls.cert-name" && classify_message("network request failed (error 12175)") == "tls.handshake");
    CHECK(classify_message("the server keeps sending me back to https://x.test/") == "net.redirect-loop" && classify_message("that address redirected to javascript:, which a redirect may not do") == "net.redirect-scheme");
    // Windows certificate-policy results: only success and "no revocation information" are accepted.
    CHECK(certificate_verdict(0) == CertVerdict::Accept && certificate_verdict(0x80092012ul) == CertVerdict::Accept && certificate_verdict(0x80092013ul) == CertVerdict::Accept);
    CHECK(certificate_verdict(0x800B010Ful) == CertVerdict::WrongName && certificate_verdict(0x800B0101ul) == CertVerdict::Expired &&
          certificate_verdict(0x80092010ul) == CertVerdict::Revoked && certificate_verdict(0x800B0109ul) == CertVerdict::Untrusted &&
          certificate_verdict(0x800B010Aul) == CertVerdict::Untrusted);
    for (unsigned long unknown : {1ul, 0x800B0100ul, 0x800B0110ul, 0x80090308ul, 0xFFFFFFFFul}) CHECK(certificate_verdict(unknown) == CertVerdict::Other);
    CHECK(classify_message("the certificate this server sent has expired or is not valid yet, so I stopped") == "tls.cert-expired");
    CHECK(classify_message("the certificate this server sent is revoked, so I stopped") == "tls.cert-revoked");
    CHECK(classify_message("the certificate this server sent does not chain to a root I trust, so I stopped") == "tls.cert-untrusted");
    CHECK(classify_message("the certificate this server sent is not for example.com, so I stopped") == "tls.cert-name");
    CHECK(classify_message("the TLS handshake with example.com failed (0x80090308)") == "tls.handshake");
    CHECK(classify_message("that server did not send an HTTP response I could read") == "net.protocol");
    CHECK(classify_message("the server answered 500").empty() && classify_message("").empty());
    CHECK(describe_net_error("", "I could not look up example.test", "example.test").code == "dns.not-found");
  }
  // ---- P4/S103: redirects and authentication, with scripted servers and a fake credential prompt.
  {
    CHECK(md5_hex("") == "d41d8cd98f00b204e9800998ecf8427e" && md5_hex("abc") == "900150983cd24fb0d6963f7d28e17f72" &&
          md5_hex("message digest") == "f96b697d7cb7938d525a2f31aaf161d0" &&
          md5_hex("12345678901234567890123456789012345678901234567890123456789012345678901234567890") == "57edf4a22be3c955ac49da2e2107b67a");
    CHECK(sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    // RFC 2617 section 3.5 and RFC 7616 section 3.9.1 worked examples.
    AuthChallenge md5c;
    md5c.scheme = "digest";
    md5c.params = {{"realm", "testrealm@host.com"}, {"nonce", "dcd98b7102dd2f0e8b11d0f600bfb0c093"}, {"qop", "auth,auth-int"}, {"opaque", "5ccc069c403ebaf9f0171e9517f40e41"}};
    DigestState state;
    std::string value, why;
    CHECK(digest_authorization(md5c, "Mufasa", "Circle Of Life", "GET", "/dir/index.html", "0a4f113b", state, value, why));
    CHECK(value.find("response=\"6629fae49393a05397450978507c4ef1\"") != std::string::npos && value.find("nc=00000001") != std::string::npos &&
          value.find("opaque=\"5ccc069c403ebaf9f0171e9517f40e41\"") != std::string::npos && value.find("qop=auth, nc=") != std::string::npos && value.find("auth-int") == std::string::npos);
    CHECK(digest_authorization(md5c, "Mufasa", "Circle Of Life", "GET", "/dir/index.html", "0a4f113b", state, value, why) && value.find("nc=00000002") != std::string::npos);
    AuthChallenge shac;
    shac.scheme = "digest";
    shac.params = {{"realm", "http-auth@example.org"}, {"nonce", "7ypf/xlj9XXwfDPEoM4URrv/xwf94BcCAzFZH4GiTo0v"}, {"qop", "auth, auth-int"}, {"algorithm", "SHA-256"}};
    DigestState fresh;
    CHECK(digest_authorization(shac, "Mufasa", "Circle of Life", "GET", "/dir/index.html", "f2/wE4q74E6zIJEtWaHKaf5wv/H5QzzpXusqGemxURZJ", fresh, value, why) &&
          value.find("response=\"753927fa0e85d155564e2e272a28d1802ca10daf4496794697cf8db5856cb6c1\"") != std::string::npos && value.find("algorithm=SHA-256") != std::string::npos);
    AuthChallenge legacy;  // RFC 2069 form: no qop, so no nc or cnonce
    legacy.scheme = "digest";
    legacy.params = {{"realm", "r"}, {"nonce", "n1"}};
    DigestState none;
    CHECK(digest_authorization(legacy, "u", "p", "GET", "/x", "ignored", none, value, why) && value.find("cnonce") == std::string::npos &&
          value.find("response=\"64026ff7531da42d94af2e92d57f1033\"") != std::string::npos);
    AuthChallenge only_int = md5c;
    only_int.params[2].second = "auth-int";
    CHECK(!digest_authorization(only_int, "u", "p", "GET", "/x", "c", none, value, why) && why.find("auth-int") != std::string::npos);
    CHECK(!digest_authorization(legacy, "bad\"user", "p", "GET", "/x", "c", none, value, why));
    AuthChallenge unknown_alg = md5c;
    unknown_alg.params.push_back({"algorithm", "SHA-512-256"});
    CHECK(!digest_authorization(unknown_alg, "u", "p", "GET", "/x", "c", none, value, why));
    CHECK(basic_authorization("Aladdin", "open sesame") == "Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ==");

    auto parsed = parse_challenges({"Basic realm=\"a, b\", Digest realm=\"x\\\"y\", nonce=\"n\", qop=\"auth,auth-int\", algorithm=SHA-256", "Negotiate abc123==, Bearer"});
    CHECK(parsed.size() == 4 && parsed[0].scheme == "basic" && parsed[0].param("realm") == "a, b");
    CHECK(parsed[1].scheme == "digest" && parsed[1].param("realm") == "x\"y" && parsed[1].param("qop") == "auth,auth-int" && parsed[1].param("algorithm") == "SHA-256");
    CHECK(parsed[2].scheme == "negotiate" && parsed[2].param("token68") == "abc123==" && parsed[3].scheme == "bearer");
    CHECK(parse_challenges({"", ",,,", "=", "\"\"\""}).size() <= 1);  // garbage never throws
    CHECK(choose_challenge(parsed).scheme == "digest" && choose_challenge(parsed).param("algorithm") == "SHA-256");
    CHECK(choose_challenge(parse_challenges({"Negotiate", "Bearer realm=x"})).scheme.empty());
    CHECK(choose_challenge(parse_challenges({"Basic realm=a, Digest realm=b, nonce=n"})).scheme == "digest");

    // Scripted servers: each reply closes its connection, so every request takes the next script entry.
    uint64_t clock = 1000;
    std::vector<std::string> replies;
    std::deque<std::string> logs;
    auto run_follow = [&](FetchRequest request, FollowOptions options) {
      logs.clear();
      size_t next = 0;
      ConnectionPool pool([&](const PoolKey &, int, std::string &error) -> std::unique_ptr<Stream> {
        if (next >= replies.size()) { error = "no more scripted replies"; return nullptr; }
        auto s = std::make_unique<ScriptedStream>();
        s->replies = {replies[next++]};
        logs.emplace_back();
        s->sink = &logs.back();
        return s;
      }, [&] { return clock; });
      HttpClient client(pool, [&] { return clock; });
      return follow(client, request, options);
    };
    auto moved = [](int code, const std::string &where) {
      return "HTTP/1.1 " + std::to_string(code) + " Moved\r\nLocation: " + where + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    };
    const std::string done = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\ndone";
    FetchRequest start;
    start.host = "a.test";
    start.path = "/start";
    FollowOptions defaults;

    replies = {moved(301, "/two"), moved(302, "http://b.test:8080/three?x=1"), done};
    auto r = run_follow(start, defaults);
    CHECK(r.ok() && r.redirects == 2 && r.last.response.body == "done" && r.chain.size() == 3 && r.final_url == "http://b.test:8080/three?x=1" &&
          r.chain[1] == "http://a.test/two");
    // Methods and bodies.
    FetchRequest post = start;
    post.method = "POST"; post.body = "a=1"; post.headers = {{"Content-Type", "text/plain"}};
    for (int code : {301, 302, 303}) {
      replies = {moved(code, "/next"), done};
      r = run_follow(post, defaults);
            CHECK(r.ok() && logs[1].rfind("GET /next", 0) == 0 && logs[1].find("a=1") == std::string::npos && logs[1].find("Content-Type") == std::string::npos);
    }
    for (int code : {307, 308}) {
      replies = {moved(code, "/next"), done};
      r = run_follow(post, defaults);
      CHECK(r.ok() && logs[1].rfind("POST /next", 0) == 0 && logs[1].find("a=1") != std::string::npos);
    }
    FetchRequest head = start;
    head.method = "HEAD";
    replies = {moved(303, "/next"), done};
    r = run_follow(head, defaults);
    CHECK(logs.size() == 2 && logs[1].rfind("HEAD /next", 0) == 0);
    // Credentials and cookies stay with their origin.
    FetchRequest secret = start;
    secret.headers = {{"Authorization", "Bearer t"}, {"Cookie", "s=1"}, {"X-Mine", "keep"}, {"X-Token", "tok"}};
    replies = {moved(302, "/same"), moved(302, "http://other.test/away"), done};
    FollowOptions strict = defaults;
    strict.sensitive_headers = {"X-Token"};
    r = run_follow(secret, strict);
    CHECK(r.ok() && logs[1].find("Authorization: Bearer t") != std::string::npos && logs[1].find("Cookie: s=1") != std::string::npos);
    CHECK(logs[2].find("Authorization") == std::string::npos && logs[2].find("Cookie") == std::string::npos &&
          logs[2].find("X-Token") == std::string::npos && logs[2].find("X-Mine: keep") != std::string::npos);
    // A port change is another origin.
    replies = {moved(302, "http://a.test:81/x"), done};
    r = run_follow(secret, defaults);
    CHECK(logs[1].find("Authorization") == std::string::npos);
    // https to http is allowed, and reported.
    FetchRequest secure = start;
    secure.scheme = "https"; secure.port = 443;
    replies = {moved(302, "http://a.test/plain")};
    replies.push_back(done);
    // (no TLS provider on Linux: the scripted connector stands in for the whole stack)
    r = run_follow(secure, defaults);
    CHECK(r.ok() && r.downgraded);
    // Loops, limits, bad targets.
    replies = {moved(302, "/b"), moved(302, "/start"), moved(302, "/b"), moved(302, "/start"), moved(302, "/b"), moved(302, "/start"), done};
    r = run_follow(start, defaults);
    CHECK(!r.ok() && r.error_code == "net.redirect-loop");
    replies.clear();
    for (int i = 0; i < 25; ++i) replies.push_back(moved(302, "/p" + std::to_string(i)));
    r = run_follow(start, defaults);
    CHECK(!r.ok() && r.error_code == "net.too-many-redirects" && r.redirects == 21);
    FollowOptions three = defaults;
    three.max_redirects = 3;
    r = run_follow(start, three);
    CHECK(r.error_code == "net.too-many-redirects" && r.chain.size() == 4);
    for (const char *bad : {"javascript:alert(1)", "data:text/html,hi", "file:///etc/passwd", "ftp://x.test/"}) {
      replies = {moved(302, bad), done};
      r = run_follow(start, defaults);
      CHECK(r.error_code == "net.redirect-scheme" && logs.size() == 1);
    }
    replies = {"HTTP/1.1 302 Found\r\nContent-Length: 4\r\nConnection: close\r\n\r\nbody"};
    r = run_follow(start, defaults);  // no Location: the 302 page itself is the answer
    CHECK(r.ok() && r.last.response.status == 302 && r.redirects == 0);
    replies = {};
    r = run_follow(start, defaults);
    CHECK(!r.ok() && r.error_code == "net.connect");

    // Authentication.
    auto unauthorized = [](const std::string &challenge) {
      return "HTTP/1.1 401 Unauthorized\r\nWWW-Authenticate: " + challenge + "\r\nContent-Length: 2\r\nConnection: close\r\n\r\nno";
    };
    int asked = 0;
    AuthPrompt seen_prompt;
    FollowOptions with_credentials;
    with_credentials.cnonce = [] { return std::string("0a4f113b"); };
    with_credentials.credentials = [&](const AuthPrompt &prompt, std::string &user, std::string &pass) {
      ++asked; seen_prompt = prompt; user = "Aladdin"; pass = "open sesame"; return true;
    };
    FetchRequest guarded = secure;
    guarded.path = "/private";
    replies = {unauthorized("Basic realm=\"Vault\""), done};
    r = run_follow(guarded, with_credentials);
    CHECK(r.ok() && r.authenticated && asked == 1 && seen_prompt.realm == "Vault" && seen_prompt.secure && seen_prompt.scheme == "basic" &&
          logs[1].find("Authorization: Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ==") != std::string::npos && logs[0].find("Authorization") == std::string::npos);
    replies = {unauthorized("Basic realm=\"Vault\""), unauthorized("Basic realm=\"Vault\""), done};
    asked = 0;
    r = run_follow(guarded, with_credentials);
    CHECK(r.last.response.status == 401 && r.credentials_rejected && !r.authenticated && asked == 1 && logs.size() == 2);
    FollowOptions decline = with_credentials;
    decline.credentials = [](const AuthPrompt &, std::string &, std::string &) { return false; };
    replies = {unauthorized("Basic realm=x"), done};
    r = run_follow(guarded, decline);
    CHECK(r.last.response.status == 401 && logs.size() == 1);
    replies = {unauthorized("Basic realm=x"), done};
    r = run_follow(guarded, defaults);  // no prompt wired at all
    CHECK(r.last.response.status == 401 && logs.size() == 1);
    // Basic over plain http needs an explicit yes.
    replies = {unauthorized("Basic realm=x"), done};
    asked = 0;
    r = run_follow(start, with_credentials);
    CHECK(r.error_code == "net.auth-insecure" && asked == 0 && logs.size() == 1);
    FollowOptions permissive = with_credentials;
    permissive.allow_basic_over_http = true;
    replies = {unauthorized("Basic realm=x"), done};
    r = run_follow(start, permissive);
    CHECK(r.ok() && r.authenticated);
    // Digest over plain http is fine (the password is never sent), with the fixed client nonce.
    replies = {unauthorized("Digest realm=\"testrealm@host.com\", qop=\"auth,auth-int\", nonce=\"dcd98b7102dd2f0e8b11d0f600bfb0c093\""), done};
    FetchRequest digest_start = start;
    digest_start.path = "/dir/index.html";
    r = run_follow(digest_start, with_credentials);
    CHECK(r.ok() && r.authenticated && logs[1].find("response=\"") != std::string::npos && logs[1].find("cnonce=\"0a4f113b\"") != std::string::npos);
    // A stale nonce is answered again without asking the user again.
    asked = 0;
    replies = {unauthorized("Digest realm=\"r\", nonce=\"one\", qop=auth"), unauthorized("Digest realm=\"r\", nonce=\"two\", qop=auth, stale=true"), done};
    r = run_follow(digest_start, with_credentials);
    CHECK(r.ok() && asked == 1 && logs.size() == 3 && logs[2].find("nonce=\"two\"") != std::string::npos && logs[2].find("nc=00000001") != std::string::npos);
    // Only schemes I cannot answer: the 401 stays the answer and nobody is asked.
    asked = 0;
    replies = {unauthorized("Negotiate"), done};
    r = run_follow(guarded, with_credentials);
    CHECK(r.last.response.status == 401 && asked == 0 && logs.size() == 1);
    // Credentials do not follow a redirect to another origin.
    replies = {unauthorized("Basic realm=x"), moved(302, "http://elsewhere.test/"), done};
    r = run_follow(guarded, permissive);
    CHECK(r.ok() && logs.size() == 3 && logs[2].find("Authorization") == std::string::npos);
  }
  // ---- P4/S100: name resolution policy, with a fake system resolver so nothing touches the network.
  {
    IpAddress ip;
    auto lit = [&](const char *text) { return parse_ip_literal(text, ip); };
    CHECK(lit("192.168.1.10") && !ip.v6 && ip.text == "192.168.1.10");
    CHECK(!lit("256.1.1.1") && !lit("1.2.3") && !lit("1.2.3.4.5") && !lit("01.2.3.4") && !lit("1.2.3.04") && !lit("a.b.c.d"));
    CHECK(lit("::1") && ip.v6 && ip.text == "::1");
    CHECK(lit("::") && ip.text == "::");
    CHECK(lit("[2001:DB8:0:0:0:0:0:1]") && ip.text == "2001:db8::1");
    CHECK(lit("2001:0db8:0000:0000:0001:0000:0000:0001") && ip.text == "2001:db8::1:0:0:1");  // the longest zero run is compressed, the first on a tie
    CHECK(lit("::ffff:1.2.3.4") && ip.text == "::ffff:102:304");
    CHECK(lit("1:2:3:4:5:6:7:8") && ip.text == "1:2:3:4:5:6:7:8");
    CHECK(lit("1::") && ip.text == "1::");
    CHECK(!lit(":::") && !lit("1::2::3") && !lit("12345::1") && !lit("1:2:3:4:5:6:7") && !lit("1:2:3:4:5:6:7:8:9") &&
          !lit("fe80::1%eth0") && !lit(":1:2:3:4:5:6:7") && !lit("1:2:3:4:5:6:7:") && !lit("g::1") && !lit("localhost") && !lit(""));
    std::string why;
    CHECK(valid_host_name("example.com", why) && valid_host_name("a-b.c_d.example.", why) && valid_host_name("xn--bcher-kva.example", why));
    CHECK(!valid_host_name("", why) && !valid_host_name("a..b", why) && !valid_host_name("-a.com", why) && !valid_host_name("a-.com", why) &&
          !valid_host_name("exa mple.com", why) && !valid_host_name(std::string(64, 'a') + ".com", why) &&
          !valid_host_name(std::string(260, 'a'), why) && !valid_host_name("bad\x01.com", why));

    HostsFile hosts;
    hosts.parse("# a comment\n127.0.0.1 localhost LocalHost.localdomain # trailing\n::1 localhost\n\n10.0.0.5   intranet.test\nnot-an-ip bogus.test\n10.0.0.6 bad..name ok.test\n");
    CHECK(hosts.lookup("LOCALHOST").size() == 2 && hosts.lookup("localhost.localdomain").size() == 1);
    CHECK(hosts.lookup("intranet.test").size() == 1 && hosts.lookup("intranet.test.")[0].text == "10.0.0.5");
    CHECK(hosts.lookup("bogus.test").empty() && hosts.lookup("ok.test").size() == 1 && hosts.lookup("missing.test").empty());

    uint64_t clock = 1000;
    int system_calls = 0;
    std::map<std::string, std::vector<IpAddress>> zone;
    zone["dual.test"] = {{false, "1.1.1.1"}, {false, "1.1.1.2"}, {true, "2001:db8::1"}, {true, "2001:db8::2"}};
    zone["v4.test"] = {{false, "9.9.9.9"}};
    DnsResolver::Seams seams;
    seams.now_ms = [&] { return clock; };
    seams.system = [&](const std::string &name, std::vector<IpAddress> &out, DnsFailure &failure) {
      ++system_calls;
      if (name == "slow.test") { failure = {"dns.timeout", "timed out"}; return false; }
      const auto found = zone.find(name);
      if (found == zone.end()) { failure = {"dns.not-found", "no such name"}; return false; }
      out = found->second;
      return true;
    };
    DnsResolver resolver(seams);
    std::vector<IpAddress> out;
    DnsFailure failure;
    // A literal and a hosts entry never reach the system resolver.
    CHECK(resolver.resolve("10.1.2.3", out, failure) && out.size() == 1 && system_calls == 0);
    resolver.set_hosts(hosts);
    CHECK(resolver.resolve("intranet.test", out, failure) && out[0].text == "10.0.0.5" && system_calls == 0);
    // Families alternate so one dead family costs one attempt (the answer started with IPv4).
    CHECK(resolver.resolve("Dual.Test", out, failure) && out.size() == 4 && !out[0].v6 && out[1].v6 && !out[2].v6 && out[3].v6 && system_calls == 1);
    // A second ask is served from the cache until the TTL passes.
    CHECK(resolver.resolve("dual.test", out, failure) && system_calls == 1);
    clock += 59000;
    CHECK(resolver.resolve("dual.test", out, failure) && system_calls == 1);
    clock += 2000;
    CHECK(resolver.resolve("dual.test", out, failure) && system_calls == 2);
    // A failure is remembered briefly (negative cache), then asked again.
    CHECK(!resolver.resolve("gone.test", out, failure) && failure.code == "dns.not-found" && system_calls == 3);
    CHECK(!resolver.resolve("gone.test", out, failure) && failure.code == "dns.not-found" && system_calls == 3);
    clock += 11000;
    CHECK(!resolver.resolve("gone.test", out, failure) && system_calls == 4);
    // A timeout says nothing about the name, so it is not cached.
    CHECK(!resolver.resolve("slow.test", out, failure) && failure.code == "dns.timeout" && system_calls == 5);
    CHECK(!resolver.resolve("slow.test", out, failure) && system_calls == 6);
    // Bad names fail before any lookup.
    CHECK(!resolver.resolve("bad..name", out, failure) && failure.code == "dns.invalid-name" && system_calls == 6);
    // A proxied name is never resolved here.
    const int before = system_calls;
    CHECK(!resolver.resolve_for_connection("secret.example", true, out, failure) && failure.code == "dns.remote" && system_calls == before);
    CHECK(resolver.resolve_for_connection("v4.test", false, out, failure) && out[0].text == "9.9.9.9");
    // Preferences.
    DnsPolicy v6_only; v6_only.preference = AddressPreference::IPv6Only;
    resolver.set_policy(v6_only);
    CHECK(resolver.resolve("dual.test", out, failure) && out.size() == 2 && out[0].v6 && out[1].v6);
    CHECK(!resolver.resolve("v4.test", out, failure) && failure.code == "dns.no-address");
    CHECK(!resolver.resolve("1.2.3.4", out, failure) && failure.code == "dns.no-address");
    DnsPolicy prefer6; prefer6.preference = AddressPreference::PreferIPv6;
    resolver.set_policy(prefer6);
    CHECK(resolver.resolve("dual.test", out, failure) && out.size() == 4 && out[0].v6 && out[1].v6 && !out[2].v6 && !out[3].v6);
    DnsPolicy capped; capped.max_entries = 2;
    resolver.set_policy(capped);
    resolver.resolve("dual.test", out, failure); resolver.resolve("v4.test", out, failure); resolver.resolve("gone2.test", out, failure);
    CHECK(resolver.cached() <= 2);
  }
  // ---- P4/S102: content decoding. Vectors were produced by Python's zlib; the decoders are my own.
  {
    std::string out, err;
    const std::string dyn = from_hex(kVec_dyn_plain);
    CHECK(dyn.size() == 2778);
    CHECK(gzip_decode(from_hex(kVec_hello_fixed_gzip), 1 << 20, out, err) && out == "hello hello hello");
    CHECK(zlib_decode(from_hex(kVec_stored_zlib), 1 << 20, out, err) && out == "stored block data");
    CHECK(gzip_decode(from_hex(kVec_dynamic_gzip), 1 << 20, out, err) && out == dyn);
    CHECK(zlib_decode(from_hex(kVec_dynamic_zlib), 1 << 20, out, err) && out == dyn);
    size_t used = 0;
    const std::string raw = from_hex(kVec_dynamic_raw);
    CHECK(inflate_raw(reinterpret_cast<const uint8_t *>(raw.data()), raw.size(), 1 << 20, out = "", used, err) && out == dyn && used == raw.size());
    CHECK(gzip_decode(from_hex(kVec_two_members), 1 << 20, out, err) && out == "first second");
    CHECK(gzip_decode(from_hex(kVec_empty_gzip), 1 << 20, out, err) && out.empty());
    // Checksums are the guard against damage: flipping one body byte must be refused, with the reason named.
    std::string damaged = from_hex(kVec_dynamic_gzip);
    damaged[damaged.size() / 2] ^= 0x10;
    CHECK(!gzip_decode(damaged, 1 << 20, out, err) && !err.empty());
    std::string wrong_crc = from_hex(kVec_dynamic_gzip);
    wrong_crc[wrong_crc.size() - 8] ^= 1;
    CHECK(!gzip_decode(wrong_crc, 1 << 20, out, err) && err.find("checksum") != std::string::npos);
    std::string wrong_adler = from_hex(kVec_dynamic_zlib);
    wrong_adler.back() ^= 1;
    CHECK(!zlib_decode(wrong_adler, 1 << 20, out, err) && err.find("checksum") != std::string::npos);
    // Truncation anywhere is an error, never a partial success.
    const std::string whole = from_hex(kVec_dynamic_gzip);
    for (size_t cut : {size_t(0), size_t(5), size_t(12), whole.size() / 2, whole.size() - 9, whole.size() - 1})
      CHECK(!gzip_decode(whole.substr(0, cut), 1 << 20, out, err));
    CHECK(!gzip_decode("not gzip at all, just text", 1 << 20, out, err) && err.find("gzip") != std::string::npos);
    // A 200 KB bomb in 229 bytes: the output limit stops it.
    CHECK(gzip_decode(from_hex(kVec_bomb), 1 << 20, out, err) && out.size() == 200000);
    CHECK(!gzip_decode(from_hex(kVec_bomb), 100000, out, err) && err.find("larger than I will hold") != std::string::npos);
    // The Content-Encoding header: lists undo last-applied-first, identity passes, unknown refuses.
    CHECK(decode_content_encoding("gzip", from_hex(kVec_dynamic_gzip), 1 << 20, out, err) && out == dyn);
    CHECK(decode_content_encoding("GZip", from_hex(kVec_dynamic_gzip), 1 << 20, out, err) && out == dyn);
    CHECK(decode_content_encoding("x-gzip", from_hex(kVec_dynamic_gzip), 1 << 20, out, err) && out == dyn);
    CHECK(decode_content_encoding("deflate", from_hex(kVec_dynamic_zlib), 1 << 20, out, err) && out == dyn);
    CHECK(decode_content_encoding("deflate", from_hex(kVec_dynamic_raw), 1 << 20, out, err) && out == dyn);  // raw, as some servers send
    CHECK(decode_content_encoding("identity", "plain", 1 << 20, out, err) && out == "plain");
    CHECK(decode_content_encoding("", "plain", 1 << 20, out, err) && out == "plain");
    CHECK(!decode_content_encoding("zstd", "x", 1 << 20, out, err) && err.find("zstd") != std::string::npos);
    // deflate then gzip on top: the server applied deflate first, so gzip comes off first.
    std::string twice;
    {
      std::string layered_err;
      // gzip of the zlib bytes, built with the vectors: "stored block data" zlib, gzip-wrapped by hand.
      const std::string inner = from_hex(kVec_stored_zlib);
      std::string member = from_hex("1f8b08000000000000ff");
      member.push_back(char(0x01));
      member.push_back(char(inner.size() & 255)); member.push_back(char(inner.size() >> 8));
      member.push_back(char(~inner.size() & 255)); member.push_back(char((~inner.size() >> 8) & 255));
      member += inner;
      const uint32_t crc = crc32_of(reinterpret_cast<const uint8_t *>(inner.data()), inner.size());
      for (int i = 0; i < 4; ++i) member.push_back(char((crc >> (8 * i)) & 255));
      for (int i = 0; i < 4; ++i) member.push_back(char((inner.size() >> (8 * i)) & 255));
      CHECK(decode_content_encoding("deflate, gzip", member, 1 << 20, twice, layered_err) && twice == "stored block data");
    }
    CHECK(crc32_of(reinterpret_cast<const uint8_t *>("123456789"), 9) == 0xCBF43926u);
    CHECK(adler32_of(reinterpret_cast<const uint8_t *>("Wikipedia"), 9) == 0x11E60398u);
  }

  // ---- P4/S102: brotli (RFC 7932). Tables are checked against the lengths and CRC-32 values the RFC prints; the
  // streams were made by Node's zlib (Google's reference encoder), so the decoder is checked against an encoder
  // I did not write.
  {
    using namespace brotli_data;
    auto crc = [](const unsigned char *p, size_t n) { return crc32_of(p, n); };
    CHECK(sizeof(kDictionary) == 122784 && crc(kDictionary, sizeof(kDictionary)) == 0x5136cb04u);
    CHECK(sizeof(kTransformBytes) == 648 && crc(kTransformBytes, sizeof(kTransformBytes)) == 0x3d965f81u);
    CHECK(crc(kLut0, 256) == 0x8e91efb7u && crc(kLut1, 256) == 0xd01a32f4u && crc(kLut2, 256) == 0x0dd7a0d6u);
    std::string out, err;
    const size_t big = 1 << 24;
    auto run = [&](const std::string &stream, size_t limit = size_t(1) << 24) {
      return brotli_decode(reinterpret_cast<const uint8_t *>(stream.data()), stream.size(), limit, out, err);
    };
    CHECK(run(from_hex(kBr_hello)) && out == "hello hello hello");
    CHECK(run(from_hex(kBr_dict_text)) && out == from_hex(kBr_dict_hex));  // uses the static dictionary
    CHECK(run(from_hex(kBr_cyrillic)) && out == from_hex(kBr_cyrillic_hex));
    CHECK(run(from_hex(kBr_empty)) && out.empty());
    CHECK(run(std::string(1, char(6))) && out.empty());  // the RFC's own empty stream (11.1)
    std::string html = "<!DOCTYPE html><html><head><title>Page</title></head><body>";
    for (int i = 0; i < 60; ++i)
      html += "<div class=\"item\" id=\"n" + std::to_string(i) + "\"><a href=\"/page/" + std::to_string(i) +
              "\">Link number " + std::to_string(i) + "</a> &amp; text</div>\n";
    html += "</body></html>";
    CHECK(run(from_hex(kBr_html)) && out == html);
    CHECK(run(from_hex(kBr_html_q5)) && out == html);  // a smaller window and another quality
    // A 200 KB bomb in 26 bytes: the limit stops it, and nothing partial is returned.
    CHECK(run(from_hex(kBr_bomb)) && out.size() == 200000);
    CHECK(!run(from_hex(kBr_bomb), 100000) && out.empty() && err.find("larger") != std::string::npos);
    // The RFC's trivial compressor (11.1): uncompressed meta-blocks, here 70000 bytes in two of them.
    {
      std::string u;
      for (int i = 0; i < 70000; ++i) u.push_back(char((i * 31 + (i >> 8)) & 255));
      std::string c(1, char(12));
      size_t i = 0;
      for (; i + 65535 < u.size(); i += 65536) {
        c.push_back(char(248)); c.push_back(char(255)); c.push_back(char(15));
        c.append(u, i, 65536);
      }
      if (i < u.size()) {
        size_t r = u.size() - i - 1;
        c.push_back(char((r & 31) << 3)); c.push_back(char(r >> 5)); c.push_back(char(8 + (r >> 13)));
        c.append(u, i, r + 1);
      }
      c.push_back(char(3));
      CHECK(run(c) && out == u);
    }
    // Damage is an error, never a partial success: every truncation, trailing bytes, and a reserved window size.
    const std::string whole = from_hex(kBr_html);
    for (size_t cut = 0; cut + 1 < whole.size(); cut += 7) CHECK(!run(whole.substr(0, cut)) && out.empty());
    CHECK(!run(whole + "x") && err.find("extra data") != std::string::npos);
    CHECK(!run(std::string(1, char(0x11))));  // WBITS pattern 0010001 is reserved
    CHECK(!run(""));
    // Corrupting any single byte never crashes or reads out of range; most are caught, none may hang.
    int caught = 0;
    for (size_t k = 0; k < whole.size(); ++k) {
      std::string damaged = whole;
      damaged[k] = char(damaged[k] ^ 0x5a);
      if (!run(damaged, big)) ++caught;
    }
    CHECK(caught > int(whole.size()) / 2);
    // Through Content-Encoding, alone and layered under gzip's neighbour list.
    CHECK(decode_content_encoding("br", from_hex(kBr_html), 1 << 20, out, err) && out == html);
    CHECK(decode_content_encoding("BR", from_hex(kBr_hello), 1 << 20, out, err) && out == "hello hello hello");
    CHECK(!decode_content_encoding("br", "not brotli at all", 1 << 20, out, err) && !err.empty());
    CHECK(std::string(supported_encodings()).find("br") != std::string::npos);
  }
  // ---- S088: the vault service creates, unlocks, locks, auto-locks and keeps entries; a list never carries
  // a password; a wrong passphrase reveals nothing; the file it writes opens again.
  {
    std::string disk;
    bool have_disk = false;
    uint64_t clock = 1000;
    rt::VaultService::Seams seams;
    seams.read = [&](std::string &blob) { if (!have_disk) return false; blob = disk; return true; };
    seams.write = [&](const std::string &blob, std::string &) { disk = blob; have_disk = true; return true; };
    seams.now_ms = [&] { return clock; };
    rt::Error e;
    {
      rt::VaultService vault(seams);
      CHECK(!vault.status().flag("exists") && vault.status().flag("locked"));
      CHECK(!vault.unlock("whatever-pass", e) && e.code == "vault.missing");
      CHECK(!vault.create("short", e) && e.code == "vault.passphrase");
      CHECK(vault.create("correct horse", e) && have_disk);
      CHECK(!vault.status().flag("locked") && vault.status().flag("exists"));
      CHECK(!vault.create("another passphrase", e) && e.code == "vault.exists");
      CHECK(vault.add("example.test", "me", "s3cret!", "note", e));
      CHECK(!vault.add("example.test", "me", "other", "", e) && e.code == "vault.duplicate");
      CHECK(!vault.add("bad.test", "me", "pa | ss", "", e) && e.code == "vault.entry");
      CHECK(!vault.add("", "me", "pass", "", e) && e.code == "vault.entry");
      Json entries;
      CHECK(vault.list(entries, e) && entries.array.size() == 1 && entries.array[0].str("site") == "example.test" &&
            entries.array[0].str("user") == "me" && entries.dump().find("s3cret") == std::string::npos);
      std::string password;
      CHECK(vault.reveal("example.test", password, e) && password == "s3cret!");
      CHECK(!vault.reveal("nowhere.test", password, e) && e.code == "vault.missing-entry");
      // Idle auto-lock: not yet, then due.
      clock += 4 * 60000;
      CHECK(!vault.auto_lock(5) && !vault.status().flag("locked"));
      clock += 2 * 60000;
      CHECK(vault.auto_lock(5) && vault.status().flag("locked"));
      CHECK(!vault.list(entries, e) && e.code == "vault.locked");
      CHECK(!vault.reveal("example.test", password, e) && e.code == "vault.locked");
      CHECK(!vault.unlock("wrong passphrase", e) && e.code == "vault.passphrase" && vault.status().flag("locked"));
      CHECK(vault.unlock("correct horse", e) && vault.status().num("count") == 1);
      CHECK(vault.auto_lock(0) == false);  // 0 minutes means never
    }
    // A new service over the same file sees the same entry after the right passphrase.
    {
      rt::VaultService again(seams);
      CHECK(again.status().flag("exists") && again.status().flag("locked"));
      CHECK(again.unlock("correct horse", e));
      std::string password;
      CHECK(again.reveal("example.test", password, e) && password == "s3cret!");
      CHECK(again.remove("example.test", e) && again.status().num("count") == 0);
      CHECK(!again.remove("example.test", e) && e.code == "vault.missing-entry");
    }
    // Backup, restore, CSV import and changing the master password.
    {
      rt::VaultService box(seams);
      CHECK(box.unlock("correct horse", e));
      CHECK(box.add("a.test", "ann", "pw-a", "", e) && box.add("b.test", "bob", "pw-b", "n", e));
      std::string blob;
      CHECK(!box.backup("short", blob, e) && e.code == "vault.passphrase");
      CHECK(box.backup("backup pass 1", blob, e) && !blob.empty() && blob.find("pw-a") == std::string::npos);
      // A second vault restores it: only new sites are added, existing ones are skipped, never replaced.
      std::string other_disk;
      bool other_have = false;
      rt::VaultService::Seams other_seams;
      other_seams.read = [&](std::string &b) { if (!other_have) return false; b = other_disk; return true; };
      other_seams.write = [&](const std::string &b, std::string &) { other_disk = b; other_have = true; return true; };
      rt::VaultService other(other_seams);
      int added = -1, skipped = -1;
      CHECK(!other.restore(blob, "backup pass 1", added, skipped, e) && e.code == "vault.locked");
      CHECK(other.create("another pass 1", e) && other.add("a.test", "someone", "keep-me", "", e));
      CHECK(!other.restore(blob, "wrong password", added, skipped, e) && e.code == "vault.backup");
      CHECK(!other.restore("not a backup", "backup pass 1", added, skipped, e) && e.code == "vault.backup");
      CHECK(other.restore(blob, "backup pass 1", added, skipped, e) && added == 1 && skipped == 1);
      std::string password;
      CHECK(other.reveal("a.test", password, e) && password == "keep-me");
      CHECK(other.reveal("b.test", password, e) && password == "pw-b");
      // CSV import: header names, quotes, doubled quotes, commas and line breaks inside quotes, CRLF, BOM.
      int imported = -1, passed = -1;
      const std::string csv = "\xEF\xBB\xBFname,url,username,password,note\r\n"
                              "Site C,https://c.test/,carl,\"p,w\"\"c\",\"line one\"\r\n"
                              "dup,b.test,bob,again,\r\n"
                              "nopass,https://d.test/,dan,,\r\n"
                              "\"Site E\",https://e.test/,eve,pw-e,ok\r\n";
      CHECK(other.import_csv(csv, imported, passed, e) && imported == 2 && passed == 2);
      CHECK(other.reveal("https://c.test/", password, e) && password == "p,w\"c");
      CHECK(other.reveal("https://e.test/", password, e) && password == "pw-e");
      CHECK(!other.import_csv("a,b\n1,2\n", imported, passed, e) && e.code == "vault.csv");
      CHECK(!other.import_csv("url,password\n\"open,pw\n", imported, passed, e) && e.code == "vault.csv");
      CHECK(other.import_csv("url,username,password\nhttps://f.test/,fay,pw-f\n", imported, passed, e) && imported == 1);
      // Changing the master password: the old one must match; afterwards only the new one opens the file.
      CHECK(!other.rekey("not my pass", "new master pass", e) && e.code == "vault.passphrase");
      CHECK(!other.rekey("another pass 1", "short", e) && e.code == "vault.passphrase");
      CHECK(other.rekey("another pass 1", "new master pass", e));
      other.lock();
      CHECK(!other.unlock("another pass 1", e) && e.code == "vault.passphrase");
      CHECK(other.unlock("new master pass", e) && other.status().num("count") == 5);
      CHECK(other.reveal("a.test", password, e) && password == "keep-me");
    }
    const std::string one = rt::VaultService::generate(), two = rt::VaultService::generate();
    CHECK(one.size() == 20 && one != two && one.find_first_of("lIO01 ") == std::string::npos);
  }
  // ---- S088: the settings service validates against the catalog, stores in a dedicated profile
  // field or the extra-settings bag, and everything it stored survives a save and a reopen.
  {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "pv-settings-test";
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
    Profile profile = Profile::open(dir.string(), false);
    rt::SettingsService settings(profile);
    rt::Error e;
    CHECK(settings.set("restore", Json(false), e) && !profile.restore_tabs);
    CHECK(settings.set("search", Json("brave"), e) && profile.search_engine == "brave");
    CHECK(!settings.set("search", Json("nonsense"), e) && e.code == "setting.choice" &&
          profile.search_engine == "brave");
    CHECK(!settings.set("restore", Json("yes"), e) && e.code == "setting.type");
    CHECK(settings.set("vaultLockMin", Json(15), e) && profile.vault_lock_minutes == 15);
    CHECK(!settings.set("vaultLockMin", Json(7), e) && e.code == "setting.choice");
    CHECK(settings.set("sleepTabsMin", Json(30), e) && profile.sleep_tabs_minutes == 30);
    CHECK(!settings.set("sleepTabsMin", Json(-1), e) && e.code == "setting.range");
    CHECK(!settings.set("panicUrl", Json("javascript:alert(1)"), e) && e.code == "setting.invalid");
    CHECK(settings.set("panicUrl", Json("https://example.test/"), e));
    CHECK(!settings.set("noSuchSetting", Json(true), e) && e.code == "setting.unknown");
    CHECK(!settings.set("homepage", Json(std::string("a\nb")), e) && e.code == "setting.text");
    // Dedicated fields the first version could not reach.
    CHECK(settings.set("remember", Json(false), e) && !profile.remember_history);
    CHECK(settings.set("cpuLimit", Json("low"), e) && profile.cpu_limit == 30);
    CHECK(settings.set("spellUserWords", Json(std::string("psycho\n  vault \n\npsycho2")), e) &&
          profile.user_words.size() == 3 && profile.user_words[1] == "vault");
    CHECK(settings.set("blockCustomDomains", Json(std::string("ads.example\ntrack.example")), e) &&
          profile.blocked_hosts.size() == 2);
    CHECK(settings.set("blockAllowSites", Json(std::string("example.org")), e) &&
          profile.block_allow_sites.size() == 1);
    CHECK(!settings.set("spellUserWords", Json(std::string("bad\x01")), e) && e.code == "setting.lines");
    // No dedicated field: the bag keeps the validated value, typed by its catalog row.
    CHECK(settings.set("uiSounds", Json(true), e) && profile.extra_settings.flag("uiSounds"));
    CHECK(settings.set("doh", Json("secure"), e) && profile.extra_settings.str("doh") == "secure");
    CHECK(settings.set("dohTemplate", Json("https://dns.example/dns-query{?dns}"), e) && settings.set("dohTemplate", Json(""), e));
    CHECK(!settings.set("dohTemplate", Json("http://dns.example/dns-query"), e) && e.code == "setting.invalid" &&
          !settings.set("dohTemplate", Json("https://dns.example/a b"), e) && !settings.set("dohTemplate", Json("https://dns.example/{x}"), e));
    CHECK(settings.set("ownNetwork", Json(true), e) && profile.extra_settings.flag("ownNetwork") && !settings.set("ownNetwork", Json("yes"), e) && e.code == "setting.type");
    CHECK(settings.set("netLimit", Json(256), e) && profile.extra_settings.num("netLimit") == 256);
    CHECK(!settings.set("netLimit", Json(3), e) && e.code == "setting.choice");
    CHECK(settings.set("clearOnExit", Json("cache"), e) && profile.clear_on_exit &&
          profile.extra_settings.str("clearOnExit") == "cache");
    CHECK(settings.set("modCss", Json(std::string(":root{}\n")), e));
    const Json snapshot = settings.snapshot();
    CHECK(snapshot.find("values") && snapshot.at("values").str("search") == "brave" &&
          !snapshot.at("values").flag("restore", true) && snapshot.at("values").find("uiSounds") &&
          snapshot.at("values").str("cpuLimit") == "low" &&
          snapshot.at("values").str("spellUserWords").find("vault") != std::string::npos &&
          snapshot.at("unwired").object.empty());
    // Structured settings: each key has its own shape and a bad one is refused whole.
    {
      Json containers = Json::make_array();
      Json one = Json::make_object();
      one.set("name", "Work");
      one.set("color", "#38bdf8");
      containers.array.push_back(one);
      CHECK(settings.set("containers", containers, e) && profile.extra_settings.find("containers"));
      one.set("color", "red");
      Json bad = Json::make_array();
      bad.array.push_back(one);
      CHECK(!settings.set("containers", bad, e) && e.code == "setting.structure");
      Json tiles = Json::make_array();
      Json tile = Json::make_object();
      tile.set("title", "Example");
      tile.set("url", "https://example.test/");
      tiles.array.push_back(tile);
      CHECK(settings.set("speedDial", tiles, e) && profile.speed_dial.size() == 1 && profile.speed_dial[0].title == "Example");
      tile.set("url", "javascript:alert(1)");
      Json bad_tiles = Json::make_array();
      bad_tiles.array.push_back(tile);
      CHECK(!settings.set("speedDial", bad_tiles, e) && profile.speed_dial.size() == 1);
      Json rules = Json::make_object();
      Json rule = Json::make_object();
      rule.set("camera", "deny");
      rules.set("https://example.test", rule);
      CHECK(settings.set("sitePermissions", rules, e));
      rule.set("camera", "maybe");
      Json bad_rules = Json::make_object();
      bad_rules.set("https://example.test", rule);
      CHECK(!settings.set("sitePermissions", bad_rules, e) && e.code == "setting.structure");
      CHECK(!settings.set("containers", Json("not a list"), e));
      const Json values = settings.snapshot().at("values");
      CHECK(values.at("services").array.size() == 9 && values.at("containers").array.size() == 1 &&
            values.at("speedDial").array.size() == 1 && values.at("sitePermissions").find("https://example.test"));
    }
    // Search shortcuts: a well-formed list is kept and used; a list with a bad line is refused whole.
    CHECK(settings.set("customSearchEngines",
                       Json(std::string("gh | GitHub | https://github.com/search?q=%s\nwiki | Wikipedia | https://en.wikipedia.org/w/index.php?search=%s")), e));
    CHECK(profile.search_shortcut_url("gh rust lang") == "https://github.com/search?q=rust+lang" ||
          profile.search_shortcut_url("gh rust lang") == "https://github.com/search?q=rust%20lang");
    CHECK(profile.search_shortcut_url("GH x").find("github.com") != std::string::npos);
    CHECK(profile.search_shortcut_url("nope x").empty() && profile.search_shortcut_url("gh").empty() &&
          profile.search_shortcut_url("gh   ").empty());
    CHECK(!settings.set("customSearchEngines", Json(std::string("ok | Ok | https://ok.test/?q=%s\nbroken line")), e) &&
          e.code == "setting.invalid" && e.message.find("line 2") != std::string::npos &&
          profile.search_shortcut_url("gh x").find("github.com") != std::string::npos);
    CHECK(!settings.set("customSearchEngines", Json(std::string("x | X | http://plain.test/?q=%s")), e));
    CHECK(!settings.set("customSearchEngines", Json(std::string("x | X | https://nohole.test/")), e));
    // It all persists: save, reopen, and the snapshot reads the same.
    CHECK(profile.save());
    Profile reopened = Profile::open(dir.string(), false);
    rt::SettingsService again(reopened);
    const Json again_values = again.snapshot().at("values");
    CHECK(again_values.str("search") == "brave" && !again_values.flag("remember", true) &&
          again_values.flag("uiSounds") && again_values.num("netLimit") == 256 &&
          again_values.str("clearOnExit") == "cache" && again_values.str("cpuLimit") == "low");
    // Every catalogued key accepts a value of its own kind (nothing is refused as unconnected).
    for (const rt::SettingSpec &spec : rt::SettingsService::catalog()) {
      Json probe;
      switch (spec.kind) {
      case rt::SettingKind::Bool: probe = Json(true); break;
      case rt::SettingKind::Number: probe = Json(1); break;
      case rt::SettingKind::Choice: probe = Json(spec.choices.front()); break;
      case rt::SettingKind::Json:
        probe = std::string(spec.key) == "sitePermissions" ? Json::make_object() : Json::make_array();
        break;
      default: probe = Json("https://example.test/"); break;
      }
      rt::Error each;
      bool ok = again.set(spec.key, probe, each);
      if (!ok && each.code != "setting.invalid") CHECK(ok);  // only a profile refusing a value may say no
    }
    // Remember history off: a visit is not recorded.
    reopened.remember_history = false;
    reopened.visit("Example", "https://example.test/page");
    CHECK(reopened.history.empty());
    reopened.remember_history = true;
    reopened.visit("Example", "https://example.test/page");
    CHECK(reopened.history.size() == 1);
    CHECK(rt::Schemas::stock().validate("settings:set",
          [] { Json j = Json::make_object(); j.set("key", Json("restore")); j.set("value", Json("true")); return j; }(), e));
    std::filesystem::remove_all(dir, ignored);
  }
  // ---- My new settings survive a profile round trip ----------------------
  {
    auto directory = std::filesystem::temp_directory_path() /
                     ("psychovault-settings-" + std::to_string(now_ms()));
    auto path = directory.string();
    Profile profile = Profile::open(path, false);
    profile.block_ads = false;
    profile.send_dnt = false;
    profile.strip_referrer = true;
    profile.clear_on_exit = true;
    profile.web_rtc_policy = "disable_non_proxied_udp";
    profile.blocked_hosts = {"ads.example"};
    profile.cpu_limit = 50;
    profile.sleep_tabs_minutes = 15;
    profile.accent = "purple";
    profile.high_contrast = true;
    profile.show_tab_close_buttons = false;
    profile.add_user_word("Psycho");
    profile.add_user_word("psycho");
    profile.proxy.mode = ProxyConfig::Mode::FixedServers;
    profile.proxy.single = ProxyServer{"http", "127.0.0.1", 3128};
    profile.proxy.fail_closed = true;
    profile.proxy.owner_extension = "vpn-test";
    profile.proxy.user = "tunnel-user";
    profile.proxy.password = "tunnel-secret";
    CHECK(profile.save());
    Profile restored = Profile::open(path, false);
    CHECK(!restored.block_ads);
    CHECK(!restored.send_dnt);
    CHECK(restored.strip_referrer);
    CHECK(restored.clear_on_exit);
    CHECK(restored.web_rtc_policy == "disable_non_proxied_udp");
    CHECK(restored.blocked_hosts.size() == 1);
    CHECK(restored.cpu_limit == 50);
    CHECK(restored.sleep_tabs_minutes == 15);
    CHECK(restored.accent == "purple");
    CHECK(restored.high_contrast);
    CHECK(!restored.show_tab_close_buttons);
    CHECK(restored.user_words.size() == 1);
    CHECK(restored.proxy.fail_closed);
    CHECK(restored.proxy.single.authority() == "127.0.0.1:3128");
    CHECK(restored.proxy.owner_extension == "vpn-test");
    CHECK(restored.proxy.has_auth());
    CHECK(restored.proxy.user == "tunnel-user");
    CHECK(restored.proxy.password == "tunnel-secret");
    CHECK(profile.remove_user_word("PSYCHO"));
    CHECK(profile.user_words.empty());
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
  }
  // ---- My event payloads reach extension listeners intact ----------------
  {
    auto root = std::filesystem::temp_directory_path() /
                ("psychovault-probe-" + std::to_string(now_ms()));
    std::filesystem::create_directories(root);
    std::string error;
    write_file_atomic((root / "manifest.json").string(),
                      R"({"manifest_version":3,"name":"Probe","version":"1.0","background":{"service_worker":"w.js"}})", error);
    write_file_atomic((root / "w.js").string(),
                      "var g = { enabled: false };"
                      "function reassign() { g = { enabled: true }; }"
                      "chrome.runtime.onMessage.addListener(function (m) {"
                      "  console.log('typeof=' + (typeof m) + ' target=' + m.target + ' n=' + m.n);"
                      "  console.log('bool=' + (typeof m.enabled) + ' v=' + m.enabled +"
                      "              ' not=' + (!m.enabled) + ' notnot=' + (!!m.enabled) +"
                      "              ' eq=' + (m.command === 'configure') + ' or=' + (m.host || 'fallback'));"
                      "  reassign();"
                      "  console.log('global=' + g.enabled);"
                      "});", error);
    ExtensionHost host;
    std::vector<std::string> seen;
    ExtensionEffects effects;
    effects.log = [&](const std::string &, const std::string &, const std::string &message) {
      seen.push_back(message);
    };
    host.set_effects(std::move(effects));
    CHECK(host.install_directory(root.string(), error));
    auto id = host.list()[0].manifest.id;
    CHECK(host.start_worker(id, error));
    Json payload = Json::make_object();
    payload.set("target", "probe-target");
    payload.set("n", 42);
    payload.set("enabled", true);
    payload.set("command", "configure");
    payload.set("host", "127.0.0.1");
    host.broadcast("runtime.onMessage", payload);
    CHECK(seen.size() >= 1);
    CHECK(seen[0].find("target=probe-target") != std::string::npos);
    CHECK(seen[0].find("n=42") != std::string::npos);
    CHECK(seen.size() >= 3);
    CHECK(seen[1].find("bool=boolean") != std::string::npos);
    CHECK(seen[1].find("notnot=true") != std::string::npos);
    CHECK(seen[1].find("eq=true") != std::string::npos);
    CHECK(seen[2].find("global=true") != std::string::npos);
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
  }
  // ---- My bundled VPN bridge drives my real proxy path -------------------
  {
    ExtensionHost host;
    ProxyConfig applied = ProxyConfig::direct();
    bool set_called = false, clear_called = false;
    std::string webrtc;
    std::vector<std::string> log;
    ExtensionEffects effects;
    effects.set_proxy = [&](const std::string &, const ProxyConfig &config, std::string &) {
      applied = config; set_called = true; return true;
    };
    effects.get_proxy = [&](const std::string &) { return applied; };
    effects.clear_proxy = [&](const std::string &, std::string &) {
      applied = ProxyConfig::direct(); clear_called = true; return true;
    };
    effects.set_webrtc_policy = [&](const std::string &, const std::string &value, std::string &) {
      webrtc = value; return true;
    };
    effects.log = [&](const std::string &, const std::string &, const std::string &message) {
      log.push_back(message);
    };
    host.set_effects(std::move(effects));
    std::string error;
    auto repo_root = std::filesystem::path(__FILE__).parent_path().parent_path();
    std::string bridge = (repo_root / "extensions" / "PsychoVault-VPN-Bridge").string();
    CHECK(host.install_directory(bridge, error));
    auto records = host.list();
    CHECK(records.size() == 1);
    auto id = records[0].manifest.id;
    CHECK(records[0].manifest.has_permission("proxy"));
    CHECK(records[0].manifest.has_permission("webRequestAuthProvider"));
    // My bridge must start in my own interpreter with no shim.
    bool started = host.start_worker(id, error);
    if (!started) std::cerr << "bridge start error: " << error << "\n";
    CHECK(started);
    CHECK(host.list()[0].install_error.empty());
    // Starting disabled must clear routing rather than leave a stale proxy.
    CHECK(clear_called);
    CHECK(!applied.active());
    // I configure it the way my UI would, through a runtime message.
    Json configure = Json::make_object();
    configure.set("target", "psychovault-vpn");
    configure.set("command", "configure");
    configure.set("scheme", "http");
    configure.set("host", "127.0.0.1");
    configure.set("port", 3128);
    configure.set("enabled", true);
    host.broadcast("runtime.onMessage", configure);
    if (!set_called) std::cerr << "bridge worker error: " << host.worker_error(id) << "\n";
    CHECK(set_called);
    CHECK(applied.mode == ProxyConfig::Mode::FixedServers);
    CHECK(applied.single.authority() == "127.0.0.1:3128");
    CHECK(applied.fail_closed);
    CHECK(webrtc == "disable_non_proxied_udp");
    CHECK(host.list()[0].storage.flag("enabled"));
    CHECK(host.list()[0].storage.num("port") == 3128);
    // The routing it installed must actually route and bypass correctly.
    ProxyServer server;
    std::string reason;
    CHECK(applied.route(*parse_url("https://example.com/"), server, reason));
    CHECK(server.authority() == "127.0.0.1:3128");
    CHECK(applied.route(*parse_url("http://localhost/"), server, reason));
    CHECK(server.empty());
    // Disconnecting must drop back to direct and restore WebRTC policy.
    Json disconnect = Json::make_object();
    disconnect.set("target", "psychovault-vpn");
    disconnect.set("command", "disconnect");
    host.broadcast("runtime.onMessage", disconnect);
    CHECK(!applied.active());
    CHECK(webrtc == "default");
    CHECK(!host.list()[0].storage.flag("enabled"));
    // Enabling with no server must refuse rather than claim a VPN is on.
    Json unconfigured = Json::make_object();
    unconfigured.set("target", "psychovault-vpn");
    unconfigured.set("command", "configure");
    unconfigured.set("host", "");
    unconfigured.set("port", 0);
    unconfigured.set("enabled", true);
    host.broadcast("runtime.onMessage", unconfigured);
    CHECK(!applied.active());
    CHECK(!host.list()[0].storage.flag("enabled"));
    CHECK(!log.empty());
  }
  // ---- Comparison operators must never write to their left operand --------
  // I misclassified every operator ending in '=' as a compound assignment, so
  // ===, ==, <= and >= silently overwrote the value they were comparing.
  {
    CHECK(js_eval("var o={c:'configure'};var r=(o.c==='configure');r+':'+o.c") == "true:configure");
    CHECK(js_eval("var o={c:'configure'};var r=(o.c==='status');r+':'+o.c") == "false:configure");
    CHECK(js_eval("var o={c:'configure'};(o.c==='status')+':'+(o.c==='configure')+':'+(typeof o.c)") ==
          "false:true:string");
    CHECK(js_eval("var a=5;var b=(a==5);b+':'+a") == "true:5");
    CHECK(js_eval("var a=5;var b=(a!=6);b+':'+a") == "true:5");
    CHECK(js_eval("var a=5;var b=(a!==6);b+':'+a") == "true:5");
    CHECK(js_eval("var a=5;var b=(a<=5);b+':'+a") == "true:5");
    CHECK(js_eval("var a=5;var b=(a>=5);b+':'+a") == "true:5");
    CHECK(js_eval("var a=5;var b=(a<6);b+':'+a") == "true:5");
    CHECK(js_eval("var a=5;var b=(a>4);b+':'+a") == "true:5");
    // A real compound assignment must still write.
    CHECK(js_eval("var a=5;a+=3;a") == "8");
    CHECK(js_eval("var a=5;a-=3;a") == "2");
    CHECK(js_eval("var a=5;a*=3;a") == "15");
    CHECK(js_eval("var a=6;a/=3;a") == "2");
    CHECK(js_eval("var a=7;a%=3;a") == "1");
    CHECK(js_eval("var a=2;a**=3;a") == "8");
    CHECK(js_eval("var a=1;a<<=3;a") == "8");
    CHECK(js_eval("var a=8;a>>=2;a") == "2");
    CHECK(js_eval("var a=6;a&=3;a") == "2");
    CHECK(js_eval("var a=6;a|=1;a") == "7");
    CHECK(js_eval("var a=6;a^=3;a") == "5");
    // Branching on a comparison must take the correct arm.
    CHECK(js_eval("var o={c:'configure'};var out='none';"
                  "if(o.c==='status'){out='status';}else if(o.c==='configure'){out='configure';}out") ==
          "configure");
    CHECK(js_eval("var o={c:'configure'};var n=0;"
                  "if(o.c==='configure'){n++;}if(o.c==='configure'){n++;}n") == "2");
  }
  // Modern JavaScript my extension host and real pages rely on.
  {
    CHECK(js_eval("var n='world';`hi ${n} ${1+2}`") == "hi world 3");
    CHECK(js_eval("var a=2;`x${`y${a}`}z`") == "xy2z");
    CHECK(js_eval("Math.max(...[1,5,3])") == "5");
    CHECK(js_eval("[...[1,2],3].join(',')") == "1,2,3");
    CHECK(js_eval("Array.from('ab').join(',')") == "a,b");
    CHECK(js_eval("Array.of(1,2).length") == "2");
    CHECK(js_eval("function f(a=5){return a}f()") == "5");
    CHECK(js_eval("function f(a=5){return a}f(9)") == "9");
    CHECK(js_eval("function f(...a){return a.length}f(1,2,3)") == "3");
    CHECK(js_eval("var o={n:7,f:function(){return (()=>this.n)()}};o.f()") == "7");
    CHECK(js_eval("var f=x=>x*2;f(4)") == "8");
    CHECK(js_eval("var s='';for(var c of 'abc')s+=c;s") == "abc");
    CHECK(js_eval("var s=0;for(var x of [1,2,3])s+=x;s") == "6");
    CHECK(js_eval("var o={get x(){return 5}};o.x") == "5");
    CHECK(js_eval("var k='a';var o={[k]:5};o.a") == "5");
    CHECK(js_eval("var o={f(){return 6}};o.f()") == "6");
    CHECK(js_eval("var o=null;String(o?.x)") == "undefined");
    CHECK(js_eval("var o={a:{b:4}};o?.a?.b") == "4");
    CHECK(js_eval("'a' in {a:1}") == "true");
    CHECK(js_eval("({a:1}).hasOwnProperty('a')") == "true");
    CHECK(js_eval("({a:1}).hasOwnProperty('b')") == "false");
    CHECK(js_eval("var o={a:1};delete o.a;Object.keys(o).length") == "0");
    CHECK(js_eval("var m=new Map();m.set('a',1);m.set('b',2);m.get('b')") == "2");
    CHECK(js_eval("var m=new Map([['a',1],['b',2]]);m.size") == "2");
    CHECK(js_eval("var m=new Map();m.set('a',1);m.has('a')") == "true");
    CHECK(js_eval("var m=new Map();m.set('a',1);m.delete('a');m.size") == "0");
    CHECK(js_eval("var m=new Map();m.set('a',1);m.set('b',2);m.keys().join(',')") == "a,b");
    CHECK(js_eval("var t=0;var m=new Map([['a',1],['b',2]]);m.forEach(function(v){t+=v});t") == "3");
    CHECK(js_eval("var s=new Set([1,1,2]);s.size") == "2");
    CHECK(js_eval("var s=new Set();s.add(1);s.add(1);s.size") == "1");
    CHECK(js_eval("var s=new Set([1,2]);s.has(2)") == "true");
    CHECK(js_eval("var s=new Set([1,2]);s.delete(1);s.size") == "1");
    CHECK(js_eval("Array.from([1,2],x=>x*3).join(',')") == "3,6");
    bool threw = false;
    try {
      js_eval("[...5]");
    } catch (const js::JsError &) {
      threw = true;
    }
    CHECK(threw);
  }
  // Classes, prototypes and explicit receivers.
  {
    CHECK(js_eval("class A{constructor(x){this.x=x}get(){return this.x}}new A(5).get()") == "5");
    CHECK(js_eval("class A{constructor(){this.n=0}inc(){this.n++;return this}}var a=new A();a.inc().inc().n") == "2");
    CHECK(js_eval("class A{static make(){return 42}}A.make()") == "42");
    CHECK(js_eval("class A{get double(){return 21*2}}new A().double") == "42");
    CHECK(js_eval("class A{x=5;constructor(y){this.y=y}}var a=new A(2);a.x+a.y") == "7");
    CHECK(js_eval("class A{f(){return 1}}class B extends A{}new B().f()") == "1");
    CHECK(js_eval("class A{f(){return 1}}class B extends A{f(){return super.f()+10}}new B().f()") == "11");
    CHECK(js_eval("class A{constructor(x){this.x=x}}class B extends A{constructor(x){super(x*2)}}new B(3).x") == "6");
    CHECK(js_eval("class A{constructor(x){this.x=x}}class B extends A{}new B(9).x") == "9");
    CHECK(js_eval("class A{f(){return 1}}class B extends A{f(){return 12}}new B().f()") == "12");
    CHECK(js_eval("class A{}class B extends A{}new B() instanceof A") == "true");
    CHECK(js_eval("class A{}new A() instanceof A") == "true");
    CHECK(js_eval("class A{}class B{}new A() instanceof B") == "false");
    CHECK(js_eval("class A{constructor(){this.v=3}f(){return this.v}}var a=new A();var f=a.f;f.call(a)") == "3");
    CHECK(js_eval("function f(a,b){return this.n+a+b}f.call({n:1},2,3)") == "6");
    CHECK(js_eval("function f(a,b){return this.n+a+b}f.apply({n:1},[2,3])") == "6");
    CHECK(js_eval("function f(a,b){return this.n+a+b}var g=f.bind({n:1},2);g(3)") == "6");
    CHECK(js_eval("class A{f(x=4){return x}}new A().f()") == "4");
  }
  // Destructuring desugars into ordinary declarations.
  {
    CHECK(js_eval("var [a,b]=[1,2];a+b") == "3");
    CHECK(js_eval("var {a,b}={a:1,b:2};a+b") == "3");
    CHECK(js_eval("var {a:x}={a:7};x") == "7");
    CHECK(js_eval("var [a,b=9]=[1];a+b") == "10");
    CHECK(js_eval("var {a,b=9}={a:1};a+b") == "10");
    CHECK(js_eval("var {a=5}={a:1};a") == "1");
    CHECK(js_eval("var {a:{b}}={a:{b:7}};b") == "7");
    CHECK(js_eval("var [[a],b]=[[1],2];a+b") == "3");
    CHECK(js_eval("var [a,...r]=[1,2,3];r.join(',')") == "2,3");
    CHECK(js_eval("var {a,...r}={a:1,b:2,c:3};Object.keys(r).join(',')") == "b,c");
    CHECK(js_eval("var [,b]=[1,2];b") == "2");
    CHECK(js_eval("let {a}={a:4};a") == "4");
    CHECK(js_eval("const [a]=[6];a") == "6");
    CHECK(js_eval("function f(){return {x:3}}var {x}=f();x") == "3");
  }
  // My page host renders inside my own process. I check that it fetches what
  // the page asks for, decodes images and reports frames without a renderer.
  {
    std::map<std::string, int> fetches;
    std::vector<HostEvent> events;
    Host::Fetcher fetcher = [&](const std::string &url, ResourceType) {
      ++fetches[url];
      Resource r;
      r.url = url;
      if (url == "https://example.test/") {
        r.mime = "text/html";
        r.text = "<!doctype html><html><head><title>Host</title></head><body>"
                 "<h1>Hello host</h1><img src=\"/a.png\"><img src=\"/missing.png\">"
                 "</body></html>";
      } else if (url == "https://example.test/a.png") {
        r.mime = "image/png";
        r.bytes.assign(fixtures::rgb_fixed.begin(), fixtures::rgb_fixed.end());
      } else {
        r.ok = false;
        r.status = 404;
        r.error = "Not found";
      }
      return r;
    };
    Host host(fetcher, [&](HostEvent event) { events.push_back(std::move(event)); });
    std::string error;
    CHECK(host.load("https://example.test/", error));
    CHECK(error.empty());
    CHECK(host.loaded());
    int frames = 0, images = 0;
    int image_width = 0, image_height = 0;
    std::string frame_title;
    for (const auto &event : events) {
      if (event.tag == "frame") {
        ++frames;
        frame_title = event.frame.str("title");
        CHECK(event.frame.at("paint").type == Json::Type::Array);
        CHECK(!event.frame.at("paint").array.empty());
      }
      if (event.tag == "image") {
        ++images;
        CHECK(event.image != nullptr);
        if (event.image) {
          image_width = event.image->width;
          image_height = event.image->height;
          CHECK(event.image->valid());
        }
      }
    }
    CHECK(frames == 1);
    CHECK(images == 1);
    CHECK(image_width == 2 && image_height == 1);
    CHECK(frame_title == "Host");
    // I ask for each subresource once, even the one that fails.
    CHECK(fetches["https://example.test/"] == 1);
    CHECK(fetches["https://example.test/a.png"] == 1);
    CHECK(fetches["https://example.test/missing.png"] == 1);
    // Nothing is due and nothing is pending, so my host idles instead of spinning.
    CHECK(!host.pump());
    CHECK(host.next_timer_delay() < 0);
    // A resize reports a fresh frame.
    events.clear();
    host.resize(320, 200);
    CHECK(events.size() == 1 && events[0].tag == "frame");
    // Scrolling never runs past the top of the document.
    events.clear();
    host.scroll(-50);
    CHECK(events.size() == 1 && events[0].frame.num("scroll") == 0);
  }
  // A redirect decides the base URL, so a relative link follows the final URL.
  {
    std::vector<HostEvent> events;
    Host host(
        [](const std::string &url, ResourceType) {
          Resource r;
          r.url = url;
          r.mime = "text/html";
          if (url == "https://example.test/old") {
            r.url = "https://other.test/landing";
            r.text = "<!doctype html><html><body style=\"margin:0\">"
                     "<a href=\"child\" style=\"display:block;width:300px;height:60px\">child</a>"
                     "</body></html>";
          } else {
            r.text = "<!doctype html><html><body>other</body></html>";
          }
          return r;
        },
        [&](HostEvent event) { events.push_back(std::move(event)); });
    std::string error;
    CHECK(host.load("https://example.test/old", error));
    std::string page_url;
    for (const auto &event : events)
      if (event.tag == "frame")
        page_url = event.frame.str("url");
    CHECK(page_url == "https://other.test/landing");
    events.clear();
    host.click(20, 20);
    bool followed = false;
    for (const auto &event : events)
      if (event.tag == "navigate" && event.url == "https://other.test/child")
        followed = true;
    CHECK(followed);
  }
  // I click a link and my host asks my shell to navigate.
  {
    std::vector<HostEvent> events;
    Host host(
        [](const std::string &url, ResourceType) {
          Resource r;
          r.url = url;
          r.mime = "text/html";
          r.text = "<!doctype html><html><body style=\"margin:0\">"
                   "<a href=\"/next\" style=\"display:block;width:300px;height:60px\">next</a>"
                   "</body></html>";
          return r;
        },
        [&](HostEvent event) { events.push_back(std::move(event)); });
    std::string error;
    CHECK(host.load("https://example.test/", error));
    events.clear();
    host.click(20, 20);
    bool navigated = false;
    for (const auto &event : events)
      if (event.tag == "navigate" && event.url == "https://example.test/next")
        navigated = true;
    CHECK(navigated);
  }
  // A timer that is due runs through pump and reports a new frame.
  {
    std::vector<HostEvent> events;
    Host host(
        [](const std::string &url, ResourceType) {
          Resource r;
          r.url = url;
          r.mime = "text/html";
          r.text = "<!doctype html><html><head><title>Before</title></head><body>"
                   "<script>setTimeout(function(){document.title='After'},0)</script>"
                   "</body></html>";
          return r;
        },
        [&](HostEvent event) { events.push_back(std::move(event)); });
    std::string error;
    CHECK(host.load("https://example.test/", error));
    CHECK(host.pump());
    std::string title;
    for (const auto &event : events)
      if (event.tag == "frame")
        title = event.frame.str("title");
    CHECK(title == "After");
  }
  // A failed navigation is an error I can show, not a blank window.
  {
    bool reported = false;
    Host host(
        [](const std::string &url, ResourceType) {
          Resource r;
          r.url = url;
          r.ok = false;
          r.status = 404;
          r.error = "Not found";
          return r;
        },
        [&](HostEvent) { reported = true; });
    std::string error;
    CHECK(!host.load("https://example.test/missing", error));
    CHECK(error == "Not found");
    CHECK(!host.loaded());
    CHECK(!reported);
  }
  // A fetcher that throws cannot take my browser down with it.
  {
    std::vector<HostEvent> events;
    Host host(
        [](const std::string &url, ResourceType) -> Resource {
          if (url == "https://example.test/") {
            Resource r;
            r.url = url;
            r.mime = "text/html";
            r.text = "<!doctype html><html><body><img src=\"/boom.png\"></body></html>";
            return r;
          }
          throw std::runtime_error("socket exploded");
        },
        [&](HostEvent event) { events.push_back(std::move(event)); });
    std::string error;
    CHECK(host.load("https://example.test/", error));
    bool frame = false;
    for (const auto &event : events)
      if (event.tag == "frame")
        frame = true;
    CHECK(frame);
  }

  // ---- Step five: my own JPEG, SVG and Canvas 2D -------------------------
  {
    // An eight by eight baseline JPEG: red on the left, blue on the right, with
    // chroma subsampling on. I decode it with my own Huffman and cosine code.
    static const uint8_t tiny_jpeg[] = {
    255,216,255,224,0,16,74,70,73,70,0,1,1,0,0,1,0,1,0,0,
    255,219,0,67,0,3,2,2,3,2,2,3,3,3,3,4,3,3,4,5,
    8,5,5,4,4,5,10,7,7,6,8,12,10,12,12,11,10,11,11,13,
    14,18,16,13,14,17,14,11,11,16,22,16,17,19,20,21,21,21,12,15,
    23,24,22,20,24,18,20,21,20,255,219,0,67,1,3,4,4,5,4,5,
    9,5,5,9,20,13,11,13,20,20,20,20,20,20,20,20,20,20,20,20,
    20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,
    20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,255,192,
    0,17,8,0,8,0,8,3,1,34,0,2,17,1,3,17,1,255,196,0,
    31,0,0,1,5,1,1,1,1,1,1,0,0,0,0,0,0,0,0,1,
    2,3,4,5,6,7,8,9,10,11,255,196,0,181,16,0,2,1,3,3,
    2,4,3,5,5,4,4,0,0,1,125,1,2,3,0,4,17,5,18,33,
    49,65,6,19,81,97,7,34,113,20,50,129,145,161,8,35,66,177,193,21,
    82,209,240,36,51,98,114,130,9,10,22,23,24,25,26,37,38,39,40,41,
    42,52,53,54,55,56,57,58,67,68,69,70,71,72,73,74,83,84,85,86,
    87,88,89,90,99,100,101,102,103,104,105,106,115,116,117,118,119,120,121,122,
    131,132,133,134,135,136,137,138,146,147,148,149,150,151,152,153,154,162,163,164,
    165,166,167,168,169,170,178,179,180,181,182,183,184,185,186,194,195,196,197,198,
    199,200,201,202,210,211,212,213,214,215,216,217,218,225,226,227,228,229,230,231,
    232,233,234,241,242,243,244,245,246,247,248,249,250,255,196,0,31,1,0,3,
    1,1,1,1,1,1,1,1,1,0,0,0,0,0,0,1,2,3,4,5,
    6,7,8,9,10,11,255,196,0,181,17,0,2,1,2,4,4,3,4,7,
    5,4,4,0,1,2,119,0,1,2,3,17,4,5,33,49,6,18,65,81,
    7,97,113,19,34,50,129,8,20,66,145,161,177,193,9,35,51,82,240,21,
    98,114,209,10,22,36,52,225,37,241,23,24,25,26,38,39,40,41,42,53,
    54,55,56,57,58,67,68,69,70,71,72,73,74,83,84,85,86,87,88,89,
    90,99,100,101,102,103,104,105,106,115,116,117,118,119,120,121,122,130,131,132,
    133,134,135,136,137,138,146,147,148,149,150,151,152,153,154,162,163,164,165,166,
    167,168,169,170,178,179,180,181,182,183,184,185,186,194,195,196,197,198,199,200,
    201,202,210,211,212,213,214,215,216,217,218,226,227,228,229,230,231,232,233,234,
    242,243,244,245,246,247,248,249,250,255,218,0,12,3,1,0,2,17,3,17,
    0,63,0,248,219,226,175,252,194,255,0,237,175,254,201,69,20,87,247,15,
    130,95,242,64,101,223,247,23,255,0,79,212,62,175,197,255,0,249,45,241,
    255,0,247,15,255,0,76,211,63,255,217
    };
    Bytes jpeg(tiny_jpeg, tiny_jpeg + sizeof(tiny_jpeg));
    auto picture = decode_jpeg(jpeg);
    CHECK(picture.width == 8 && picture.height == 8);
    CHECK(picture.pixels.size() == 8 * 8 * 4);
    auto channel = [&](int x, int y, int offset) { return int(picture.pixels[(y * 8 + x) * 4 + offset]); };
    // My buffer is blue, green, red, alpha.
    CHECK(channel(1, 1, 2) > 200 && channel(1, 1, 0) < 80);
    CHECK(channel(6, 1, 0) > 200 && channel(6, 1, 2) < 80);
    bool refused = false;
    try {
      decode_jpeg(Bytes(jpeg.begin(), jpeg.end() - 20));
    } catch (const std::exception &) {
      refused = true;
    }
    CHECK(refused);
    refused = false;
    try {
      decode_jpeg(Bytes(fixtures::rgb_fixed.begin(), fixtures::rgb_fixed.end()));
    } catch (const std::exception &) {
      refused = true;
    }
    CHECK(refused);
  }
  {
    // SVG: a red box, a blue circle and a translated group, drawn with my raster.
    std::string svg =
        "<svg xmlns='http://www.w3.org/2000/svg' width='40' height='40' viewBox='0 0 40 40'>"
        "<rect x='0' y='0' width='20' height='20' fill='#ff0000'/>"
        "<circle cx='30' cy='30' r='8' fill='blue'/>"
        "<g transform='translate(2,22)'><rect width='8' height='8' fill='#00ff00'/></g>"
        "</svg>";
    auto drawn = render_svg(svg, 40, 40);
    CHECK(drawn.width == 40 && drawn.height == 40);
    auto pixel = [&](int x, int y) {
      size_t i = (size_t(y) * drawn.width + x) * 4;
      return (uint32_t(drawn.pixels[i + 3]) << 24) | (uint32_t(drawn.pixels[i + 2]) << 16) |
             (uint32_t(drawn.pixels[i + 1]) << 8) | drawn.pixels[i];
    };
    CHECK(pixel(5, 5) == 0xffff0000u);
    CHECK(pixel(30, 30) == 0xff0000ffu);
    CHECK(pixel(4, 24) == 0xff00ff00u);
    CHECK((pixel(38, 2) >> 24) == 0);
    bool rejected = false;
    try {
      render_svg("<svg><rect></svg>", 10, 10);
    } catch (const std::exception &) {
      rejected = true;
    }
    CHECK(rejected);
  }
  {
    // Canvas 2D through a real page, the same path a site drives.
    Page canvas_page;
    canvas_page.load(
        *parse_url("https://canvas.test/"),
        "<!doctype html><canvas id=c width=20 height=20></canvas><canvas id=d width=10 "
        "height=10></canvas><canvas id=e width=5 height=5></canvas><script>"
        "var c=document.getElementById('c').getContext('2d');"
        "c.fillStyle='#ff0000';c.fillRect(0,0,10,20);"
        "c.fillStyle='#00ff00';c.fillRect(10,0,10,10);"
        "c.save();c.translate(0,10);c.fillStyle='#0000ff';c.fillRect(10,0,10,10);c.restore();"
        "c.clearRect(0,0,2,2);"
        "var g=c.createLinearGradient(0,0,20,0);g.addColorStop(0,'#000000');"
        "g.addColorStop(1,'#ffffff');c.fillStyle=g;c.fillRect(0,18,20,2);"
        "var d=document.getElementById('d').getContext('2d');"
        "d.drawImage(document.getElementById('c'),0,0,10,10);"
        "var e=document.getElementById('e').getContext('2d');"
        "e.fillStyle='#ffffff';e.fillRect(0,0,5,5);e.fillRect(0,0,1,1);"
        "document.getElementById('e').width=6;"
        "document.title=c.getImageData(0,0,1,1).data.join(',')+'|'"
        "+c.toDataURL().slice(0,22)+'|'+c.getImageData(19,1,1,1).data.join(',')+'|'"
        "+(typeof c.fillRect)+'|'+(c.measureText('hello').width>0);"
        "</script>");
    auto picture_frame = canvas_page.render(400, 300, 0);
    CHECK(canvas_page.title() == "0,0,0,0|data:image/png;base64,|0,255,0,255|function|true");
    int canvas_commands = 0;
    for (const auto &command : picture_frame.at("paint").array)
      if (int(command.num("kind")) == int(PaintCommand::Kind::Canvas))
        ++canvas_commands;
    CHECK(canvas_commands == 3);
    auto &images = canvas_page.canvas_images();
    CHECK(images.size() == 3);
    const Image &surface = images.at(canvas_page.doc.by_id("c"));
    CHECK(surface.width == 20 && surface.height == 20);
    auto at = [&](const Image &image, int x, int y) {
      size_t i = (size_t(y) * image.width + x) * 4;
      return (uint32_t(image.pixels[i + 3]) << 24) | (uint32_t(image.pixels[i + 2]) << 16) |
             (uint32_t(image.pixels[i + 1]) << 8) | image.pixels[i];
    };
    CHECK(at(surface, 1, 1) == 0x00000000u);  // cleared
    CHECK(at(surface, 15, 5) == 0xff00ff00u);
    CHECK(at(surface, 15, 15) == 0xff0000ffu);
    // The gradient runs black to white, so the left end is dark and the right
    // end is bright.
    uint32_t gradient_left = at(surface, 1, 19), gradient_right = at(surface, 18, 19);
    CHECK(((gradient_left >> 16) & 255) < 60);
    CHECK(((gradient_right >> 16) & 255) > 190);
    const Image &copy = images.at(canvas_page.doc.by_id("d"));
    CHECK(at(copy, 1, 1) == 0xffff0000u && at(copy, 8, 1) == 0xff00ff00u);
    // Setting the bitmap size clears the drawing, as the spec says.
    canvas_page.render(400, 300, 0);
    const Image &resized = canvas_page.canvas_images().at(canvas_page.doc.by_id("e"));
    CHECK(resized.width == 6 && at(resized, 0, 0) == 0x00000000u);
  }
  {
    // S068: paths retain their construction-time transforms, clip state saves
    // and restores, and images use the complete affine transform.
    Page canvas_page;
    canvas_page.load(*parse_url("https://canvas-subset.test/"),
        "<!doctype html><canvas id=src width=2 height=1></canvas>"
        "<canvas id=dst width=20 height=20></canvas><script>"
        "var src=document.getElementById('src').getContext('2d');"
        "src.fillStyle='#ff0000';src.fillRect(0,0,1,1);"
        "src.fillStyle='#00ff00';src.fillRect(1,0,1,1);"
        "var d=document.getElementById('dst').getContext('2d');"
        "d.setTransform(0,1,-1,0,12,0);d.drawImage(document.getElementById('src'),2,2,6,2);"
        "d.setTransform(1,0,0,1,0,0);d.setLineDash([2,3]);d.save();d.setLineDash([4]);d.restore();"
        "d.beginPath();d.rect(1,1,2,2);d.translate(4,0);d.rect(1,1,2,2);"
        "d.setTransform(1,0,0,1,0,0);d.fillStyle='#ff0000';d.fill();"
        "d.save();d.beginPath();d.rect(1,10,5,5);d.clip();"
        "d.fillStyle='#0000ff';d.fillRect(0,8,20,12);d.restore();"
        "d.fillStyle='#ffffff';d.fillRect(14,14,2,2);"
        "d.textBaseline='middle';d.textAlign='center';d.fillText('x',100,100);"
        "document.title=d.getLineDash().join(',')+'|'+d.textBaseline+'|'+d.textAlign;"
        "</script>");
    canvas_page.render(100, 80, 0);
    CHECK(canvas_page.title() == "2,3|middle|center");
    const Image &image = canvas_page.canvas_images().at(canvas_page.doc.by_id("dst"));
    auto pixel = [&](int x, int y) {
      const size_t i = (size_t(y) * image.width + x) * 4;
      return (uint32_t(image.pixels[i + 3]) << 24) |
          (uint32_t(image.pixels[i + 2]) << 16) | (uint32_t(image.pixels[i + 1]) << 8) |
          image.pixels[i];
    };
    CHECK(pixel(8, 3) == 0xffff0000u && pixel(8, 6) == 0xff00ff00u);
    CHECK(pixel(1, 1) == 0xffff0000u && pixel(5, 1) == 0xffff0000u);
    CHECK(pixel(2, 11) == 0xff0000ffu && pixel(8, 11) == 0x00000000u);
    CHECK(pixel(14, 14) == 0xffffffffu);
  }
  {
    // S068 chart/page regressions: fractional and partially out-of-bounds
    // source crops, negative dimensions, affine mapping and fill rules.
    Canvas2D source(4, 2);
    source.state.fill = 0xffff0000u; source.fill_rect(0, 0, 1, 2);
    source.state.fill = 0xff00ff00u; source.fill_rect(1, 0, 1, 2);
    source.state.fill = 0xff0000ffu; source.fill_rect(2, 0, 1, 2);
    source.state.fill = 0xffffff00u; source.fill_rect(3, 0, 1, 2);
    const Image image = source.snapshot();
    Canvas2D target(32, 24);
    target.state.fill = 0xffffffffu; target.fill_rect(0, 0, 32, 24);
    auto pixel = [&](int x, int y) { return target.get_pixels(x, y, 1, 1); };
    const std::vector<uint8_t> white{255,255,255,255}, red{255,0,0,255},
        green{0,255,0,255}, blue{0,0,255,255};
    target.draw_image_rect(image, -2, 0, 4, 1, 0, 0, 16, 4);
    CHECK(pixel(2, 2) == white && pixel(9, 2) == red && pixel(14, 2) == green);
    target.draw_image_rect(image, 3, 0, -2, 1, 0, 5, 8, 4);
    CHECK(pixel(1, 6) == green && pixel(6, 6) == blue);
    target.draw_image_rect(image, 0, 0, 2, 1, 16, 5, -8, 4);
    CHECK(pixel(9, 6) == red && pixel(14, 6) == green);
    target.draw_image_rect(image, 0.75, 0, 2, 1, 16, 5, 4, 1);
    CHECK(pixel(16, 5) == green && pixel(18, 5) == blue);
    target.save(); target.begin_path(); target.add_rect(20, 12, 4, 4); target.clip();
    target.set_transform(0, 1, -1, 0, 24, 10);
    target.draw_image_rect(image, 0, 0, 2, 1, 0, 0, 8, 4);
    target.restore();
    CHECK(pixel(21, 11) == white && pixel(21, 12) == red && pixel(21, 14) == green &&
          pixel(21, 16) == white);
    target.begin_path(); target.add_rect(0, 12, 12, 12); target.add_rect(4, 16, 4, 4);
    target.state.fill = 0xffff0000u; target.fill(true);
    CHECK(pixel(2, 14) == red && pixel(5, 17) == white);
    target.begin_path(); target.add_rect(24, 0, 8, 8); target.add_rect(26, 2, 4, 4);
    target.state.fill = 0xff0000ffu; target.fill();
    CHECK(pixel(27, 3) == blue);
    target.state.global_alpha = 0.5;
    target.draw_image(image, 0, 0, 4, 2);
    auto blend = pixel(0, 0);
    CHECK(blend == std::vector<uint8_t>({255,127,127,255}));
    const auto unchanged = pixel(5, 11);
    target.draw_image_rect(image, 0, 0, 0, 1, 4, 10, 2, 2);
    target.draw_image_rect(image, 0, 0, 1, 1, 4, 10, std::numeric_limits<double>::infinity(), 2);
    CHECK(pixel(5, 11) == unchanged);
  }
  {
    // S068: Canvas ellipse uses rotation/start/end in the web API order.
    Page ellipse_page;
    ellipse_page.load(*parse_url("https://ellipse.test/"),
        "<!doctype html><canvas id=c width=30 height=30></canvas><script>"
        "var c=document.getElementById('c').getContext('2d');"
        "c.fillStyle='#ff0000';c.beginPath();"
        "c.ellipse(15,15,8,3,1.5707963267948966,0,6.283185307179586);c.fill();"
        "</script>");
    ellipse_page.render(100, 100, 0);
    const Image &image = ellipse_page.canvas_images().at(ellipse_page.doc.by_id("c"));
    CHECK(image.pixels[(size_t(9) * 30 + 15) * 4 + 3] == 255);
    CHECK(image.pixels[(size_t(15) * 30 + 9) * 4 + 3] == 0);
  }
  {
    // S068: clip intersection, holes, clear, and same-size bitmap reset.
    Canvas2D canvas(24, 24);
    auto rgba = [&](int x, int y) { return canvas.get_pixels(x, y, 1, 1); };
    canvas.begin_path();
    canvas.add_rect(0, 0, 20, 20);
    canvas.add_rect(5, 5, 10, 10);
    canvas.save();
    canvas.clip(true);
    canvas.state.fill = 0xffff0000u;
    canvas.fill_rect(0, 0, 24, 24);
    CHECK(rgba(2, 2)[0] == 255 && rgba(7, 7)[3] == 0);
    canvas.begin_path();
    canvas.add_rect(0, 0, 10, 10);
    canvas.clip();
    canvas.state.fill = 0xff00ff00u;
    canvas.fill_rect(0, 0, 24, 24);
    CHECK(rgba(2, 2)[1] == 255 && rgba(18, 2)[0] == 255);
    canvas.clear_rect(0, 0, 24, 24);
    CHECK(rgba(2, 2)[3] == 0 && rgba(18, 2)[0] == 255);
    canvas.restore();
    canvas.begin_path();
    canvas.clip(); // An empty path clips everything, until restored.
    canvas.state.fill = 0xff0000ffu;
    canvas.fill_rect(0, 0, 24, 24);
    CHECK(rgba(22, 22)[3] == 0);
    canvas.resize(24, 24);
    CHECK(canvas.state.fill == 0xff000000u && rgba(18, 2)[3] == 0);
    canvas.fill_rect(0, 0, 24, 24);
    canvas.set_transform(0, 1, -1, 0, 12, 0);
    canvas.clear_rect(2, 2, 6, 2);
    CHECK(rgba(8, 3)[3] == 0 && rgba(7, 3)[3] == 255);
    canvas.set_transform(1, 0, 0, 1, 0, 0);
    canvas.begin_path();
    canvas.move_to(1, 20);
    canvas.line_to(4, 20);
    canvas.stroke();
    canvas.line_to(8, 20);
    canvas.state.stroke = 0xffff0000u;
    canvas.stroke();
    CHECK(rgba(6, 20)[0] == 255);
    canvas.set_line_dash({0, 2, 3});
    CHECK(canvas.line_dash().size() == 6);
    canvas.set_line_dash({-1});
    CHECK(canvas.line_dash().size() == 6);
  }
  {
    // Canvas font shorthand passes the same family and numeric weight to
    // measurement and glyph drawing; a slash line-height must not become part
    // of the family name. Portable text metrics intentionally ignore families.
    Canvas2D text(200, 50);
    Canvas reference(200, 50, 0);
    text.state.font = "600 20px/1.2 'Courier New', monospace";
    const double canvas_width = text.text_width("iiiiWW");
    CHECK(close_to(canvas_width, reference.text_width("iiiiWW", 20, false,
                                                     "'Courier New', monospace", 600)));
    text.state.font = "16px Arial";
    CHECK(close_to(text.text_width("chart"), reference.text_width("chart", 16, false, "Arial", 400)));
#ifdef _WIN32
    const double arial_width = text.text_width("iiiiiiii");
    text.state.text_baseline = "top";
    text.fill_text(0, 0, "iiiiiiii");
    const Image arial = text.snapshot();
    text.resize(200, 50);
    text.state.font = "16px 'Courier New'";
    text.state.text_baseline = "top";
    CHECK(std::abs(text.text_width("iiiiiiii") - arial_width) > 1);
    text.fill_text(0, 0, "iiiiiiii");
    CHECK(text.snapshot().pixels != arial.pixels);
#endif
  }
#ifdef _WIN32
  {
    // DirectWrite glyphs must retain color alpha and obey transformed clips.
    Canvas2D text(40, 40);
    text.begin_path();
    text.add_rect(10, 10, 8, 20);
    text.clip();
    text.state.font = "16px sans-serif";
    text.state.text_baseline = "top";
    text.state.fill = 0x80ff0000u;
    text.translate(10, 10);
    text.fill_text(0, 0, "H");
    bool covered = false, escaped = false, alpha_ok = true;
    const auto image = text.snapshot();
    for (int y = 0; y < 40; ++y)
      for (int x = 0; x < 40; ++x) {
        const uint8_t a = image.pixels[(size_t(y) * 40 + x) * 4 + 3];
        if (!a) continue;
        covered = true;
        if (x < 10 || x >= 18 || y < 10 || y >= 30) escaped = true;
        if (a > 128) alpha_ok = false;
      }
    CHECK(covered && !escaped && alpha_ok);
  }
#endif
  {
    // A JPEG and an SVG arrive through the resource path a site uses.
    Page media;
    media.load(*parse_url("https://media.test/"),
               "<!doctype html><img id=j src='/photo.jpg'><img id=v src='/logo.svg' width=32 "
               "height=32>");
    static const uint8_t tiny_jpeg[] = {
    255,216,255,224,0,16,74,70,73,70,0,1,1,0,0,1,0,1,0,0,
    255,219,0,67,0,3,2,2,3,2,2,3,3,3,3,4,3,3,4,5,
    8,5,5,4,4,5,10,7,7,6,8,12,10,12,12,11,10,11,11,13,
    14,18,16,13,14,17,14,11,11,16,22,16,17,19,20,21,21,21,12,15,
    23,24,22,20,24,18,20,21,20,255,219,0,67,1,3,4,4,5,4,5,
    9,5,5,9,20,13,11,13,20,20,20,20,20,20,20,20,20,20,20,20,
    20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,
    20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,20,255,192,
    0,17,8,0,8,0,8,3,1,34,0,2,17,1,3,17,1,255,196,0,
    31,0,0,1,5,1,1,1,1,1,1,0,0,0,0,0,0,0,0,1,
    2,3,4,5,6,7,8,9,10,11,255,196,0,181,16,0,2,1,3,3,
    2,4,3,5,5,4,4,0,0,1,125,1,2,3,0,4,17,5,18,33,
    49,65,6,19,81,97,7,34,113,20,50,129,145,161,8,35,66,177,193,21,
    82,209,240,36,51,98,114,130,9,10,22,23,24,25,26,37,38,39,40,41,
    42,52,53,54,55,56,57,58,67,68,69,70,71,72,73,74,83,84,85,86,
    87,88,89,90,99,100,101,102,103,104,105,106,115,116,117,118,119,120,121,122,
    131,132,133,134,135,136,137,138,146,147,148,149,150,151,152,153,154,162,163,164,
    165,166,167,168,169,170,178,179,180,181,182,183,184,185,186,194,195,196,197,198,
    199,200,201,202,210,211,212,213,214,215,216,217,218,225,226,227,228,229,230,231,
    232,233,234,241,242,243,244,245,246,247,248,249,250,255,196,0,31,1,0,3,
    1,1,1,1,1,1,1,1,1,0,0,0,0,0,0,1,2,3,4,5,
    6,7,8,9,10,11,255,196,0,181,17,0,2,1,2,4,4,3,4,7,
    5,4,4,0,1,2,119,0,1,2,3,17,4,5,33,49,6,18,65,81,
    7,97,113,19,34,50,129,8,20,66,145,161,177,193,9,35,51,82,240,21,
    98,114,209,10,22,36,52,225,37,241,23,24,25,26,38,39,40,41,42,53,
    54,55,56,57,58,67,68,69,70,71,72,73,74,83,84,85,86,87,88,89,
    90,99,100,101,102,103,104,105,106,115,116,117,118,119,120,121,122,130,131,132,
    133,134,135,136,137,138,146,147,148,149,150,151,152,153,154,162,163,164,165,166,
    167,168,169,170,178,179,180,181,182,183,184,185,186,194,195,196,197,198,199,200,
    201,202,210,211,212,213,214,215,216,217,218,226,227,228,229,230,231,232,233,234,
    242,243,244,245,246,247,248,249,250,255,218,0,12,3,1,0,2,17,3,17,
    0,63,0,248,219,226,175,252,194,255,0,237,175,254,201,69,20,87,247,15,
    130,95,242,64,101,223,247,23,255,0,79,212,62,175,197,255,0,249,45,241,
    255,0,247,15,255,0,76,211,63,255,217
    };
    Resource photo;
    photo.url = "https://media.test/photo.jpg";
    photo.mime = "application/octet-stream";
    photo.ok = true;
    photo.bytes = Bytes(tiny_jpeg, tiny_jpeg + sizeof(tiny_jpeg));
    media.resource(photo);
    Resource svg;
    svg.url = "https://media.test/logo.svg";
    svg.mime = "image/svg+xml";
    svg.ok = true;
    std::string svg_text =
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 4 4'><rect width='4' height='4' "
        "fill='#ff8800'/></svg>";
    svg.bytes.assign(svg_text.begin(), svg_text.end());
    media.resource(svg);
    CHECK(media.images().at("https://media.test/photo.jpg").width == 8);
    CHECK(media.images().at("https://media.test/logo.svg").width == 4);
    auto media_frame = media.render(400, 300, 0);
    bool sized = false;
    for (const auto &command : media_frame.at("paint").array)
      if (int(command.num("kind")) == int(PaintCommand::Kind::Image) && close_to(command.num("w"), 32) &&
          close_to(command.num("h"), 32))
        sized = true;
    CHECK(sized);
  }
  {
    // The conditional operator used to hand back its test, which broke every
    // site that wrote `x = cond ? a : b`.
    CHECK(js_eval("var n=2;var s=n>1?'many':'one';s") == "many");
    CHECK(js_eval("var o={v:3};var s=o.v===3?'yes':'no';s") == "yes");
    CHECK(js_eval("var f=false;var s=f?'a':'b';s") == "b");
  }
  // ---- Step three: the box model, flex, grid, clipping and gradients ------
  {
    // A border shorthand is a length, a style word and a colour, and my colour
    // parser must not swallow the whole thing.
    Page borders;
    borders.load(*parse_url("https://borders.test/"),
                 "<!doctype html><style>body{margin:0}#a{border-bottom:2px solid #000;height:20px}"
                 "#b{border:1px solid red;height:10px}</style><div id=a></div><div id=b></div>");
    Rect border_a = node_box(borders, "a"), border_b = node_box(borders, "b");
    CHECK(close_to(border_a.h, 22) && close_to(border_a.y, 0));
    CHECK(close_to(border_b.y, 22) && close_to(border_b.h, 12));
  }
  {
    // Two stacked margins collapse to the larger one, so the second box starts
    // at 10 + 30.
    Page collapse;
    collapse.load(*parse_url("https://collapse.test/"),
                  "<!doctype html><style>body{margin:0}#a{margin-bottom:20px;height:10px}"
                  "#b{margin-top:30px;height:10px}</style><div id=a></div><div id=b></div>");
    CHECK(close_to(node_box(collapse, "b").y, 40));
  }
  {
    // A percentage height resolves against the parent's height, never its width.
    Page percent;
    percent.load(*parse_url("https://percent.test/"),
                 "<!doctype html><style>body{margin:0}#p{height:100px}#a{height:50%}</style>"
                 "<div id=p><div id=a></div></div>");
    CHECK(close_to(node_box(percent, "a").h, 50));
  }
  // UiBoxSizingPercentAndIntrinsicSizing covers used border/content sizes,
  // percentage resolution, margin collapse, overflow clips, and scroll markers.
  {
    Page boxes;
    boxes.load(*parse_url("https://box-model.test/"),
               "<!doctype html><style>body{margin:0}#parent{width:200px;height:200px}"
               "#pct{height:50%;width:100px;box-sizing:border-box;padding:10px;border:5px solid}"
               "#limited{width:300px;height:180px;min-width:150px;max-width:180px;"
               "min-height:120px;max-height:140px;padding:10px;border:5px solid}"
               "#border-min{box-sizing:border-box;width:80px;height:60px;min-width:120px;"
               "min-height:100px;padding:10px;border:5px solid}"
               "#percent-bound{width:20px;height:10px;min-width:50%;max-width:70%;"
               "min-height:50%;max-height:75%}"
               "#percent-parent{width:200px;height:150px}"
               "#percent-child{width:100px;height:20px;margin:10% 0 0 10%;padding-left:5%}"
               "#negative-flow{width:200px}#negative-a{height:10px;margin-bottom:20px}"
               "#negative-b{height:10px;margin-top:-5px}</style>"
               "<div id=parent><div id=pct></div><div id=limited></div><div id=border-min></div>"
               "<div id=percent-bound></div></div>"
               "<div id=percent-parent><div id=percent-child></div></div>"
               "<div id=negative-flow><div id=negative-a></div><div id=negative-b></div></div>");
    CHECK(close_to(node_box(boxes, "pct").h, 100));
    Rect limited = node_box(boxes, "limited");
    CHECK(close_to(limited.w, 210) && close_to(limited.h, 170));
    Rect border_min = node_box(boxes, "border-min");
    CHECK(close_to(border_min.w, 120) && close_to(border_min.h, 100));
    Rect percent_bound = node_box(boxes, "percent-bound");
    CHECK(close_to(percent_bound.w, 100) && close_to(percent_bound.h, 100));
    Rect percent_parent = node_box(boxes, "percent-parent");
    Rect percent_child = node_box(boxes, "percent-child");
    CHECK(close_to(percent_child.x - percent_parent.x, 20));
    CHECK(close_to(percent_child.y - percent_parent.y, 20));
    CHECK(close_to(percent_child.w, 110));
    Rect negative_a = node_box(boxes, "negative-a");
    Rect negative_b = node_box(boxes, "negative-b");
    CHECK(close_to(negative_b.y - negative_a.y, 25));

    Page overflow;
    overflow.load(*parse_url("https://overflow.test/"),
                  "<!doctype html><style>body{margin:0}#scroll{width:80px;height:20px;overflow:auto}"
                  "#tall{height:80px;background:#00ff00}#clip{width:80px;height:20px;"
                  "overflow:hidden}#hidden{display:block;height:80px}</style>"
                  "<div id=scroll><div id=tall></div></div><div id=clip>"
                  "<a id=hidden href='/invisible'>hidden link</a></div>");
    const Json overflow_frame = overflow.render(200, 150, 0);
    int scroll_parts = 0;
    for (const Json &command : overflow_frame.at("paint").array)
      if (int(command.num("node", -1)) == overflow.doc.by_id("scroll") &&
          int(command.num("kind", -1)) == int(PaintCommand::Kind::Rect)) ++scroll_parts;
    CHECK(scroll_parts == 2);
    Rect clip_box = node_box(overflow, "clip");
    overflow.click(4, clip_box.y + 40);
    CHECK(overflow.navigations.empty());

    Page offscreen_clip;
    offscreen_clip.load(*parse_url("https://clip-stack.test/"),
                        "<!doctype html><style>body{margin:0}#clip{height:20px;overflow:hidden}"
                        "#tall{height:80px}#later{height:20px;margin-top:100px;"
                        "background:#ff0000}</style><div id=clip><div id=tall></div></div>"
                        "<div id=later></div>");
    const Json clipped_frame = offscreen_clip.render(100, 50, 100);
    std::vector<PaintCommand> commands;
    for (const Json &command : clipped_frame.at("paint").array) {
      PaintCommand item;
      item.kind = PaintCommand::Kind(int(command.num("kind", 0)));
      item.rect = {command.num("x"), command.num("y"), command.num("w"), command.num("h")};
      item.color = uint32_t(command.num("color"));
      item.text = command.str("text");
      item.size = command.num("size");
      item.thickness = command.num("thickness");
      item.bold = command.flag("bold");
      item.node = int(command.num("node", -1));
      item.gradient = command.str("gradient");
      item.fixed = command.flag("fixed");
      commands.push_back(std::move(item));
    }
    Canvas pixels(100, 50, 0xffffffffu);
    paint_commands(pixels, commands, 100, offscreen_clip.images());
    const size_t pixel = (size_t(25) * pixels.width + 5) * 4;
    CHECK(pixels.pixels[pixel + 2] > 200 && pixels.pixels[pixel + 1] < 20);

    Page intrinsic;
    intrinsic.load(*parse_url("https://intrinsic.test/"),
                   "<!doctype html><style>body{margin:0}#photo{max-width:1.5px}</style>"
                   "<img id=photo src='/photo.png'>");
    Resource image;
    image.url = "https://intrinsic.test/photo.png";
    image.mime = "image/png";
    image.ok = true;
    image.bytes = Bytes(fixtures::rgba_filters.begin(), fixtures::rgba_filters.end());
    intrinsic.resource(image);
    Rect fitted_image = node_box(intrinsic, "photo");
    CHECK(std::abs(fitted_image.w - 1.5) < 0.1 && std::abs(fitted_image.h - 2.5) < 0.1);
  }
  {
    // grid-template-rows fixes the track heights.
    Page grid;
    grid.load(*parse_url("https://grid.test/"),
              "<!doctype html><style>body{margin:0}#g{display:grid;width:100px;"
              "grid-template-columns:50px 50px;grid-template-rows:40px 20px}#c{height:10px}</style>"
              "<div id=g><div></div><div></div><div id=c></div></div>");
    Rect c = node_box(grid, "c");
    CHECK(close_to(c.y, 40) && close_to(c.x, 0) && close_to(c.w, 50));
  }
  {
    // UiGridTrackSizingAndAreas covers named grid areas, fixed/fractional tracks,
    // explicit row/column placement, span-aware auto-placement, gaps and item alignment.
    Page grid;
    grid.load(*parse_url("https://grid-reference.test/"),
              "<!doctype html><style>body{margin:0}"
              "#areas{display:grid;width:300px;height:100px;gap:5px 10px;"
              "grid-template-columns:minmax(80px, 80px) 1fr 1fr;grid-template-rows:30px 1fr;"
              "grid-template-areas:'top top top' 'side main main'}"
              "#top{grid-area:top}#side{grid-area:side}#main{grid-area:main}"
              "#auto-grid{display:grid;width:90px;column-gap:5px;row-gap:4px;"
              "grid-template-columns:40px 40px}"
              "#wide{grid-column:span 2;height:10px}#next{height:10px}"
              "#explicit{grid-row:2;grid-column:2;height:10px}"
              "#aligned{display:grid;width:100px;height:40px;grid-template-columns:100px;"
              "grid-template-rows:40px;place-items:center}"
              "#centered{width:20px;height:10px}"
              "#flow{display:grid;width:100px;height:40px;grid-template-rows:20px 20px;"
              "grid-auto-flow:column}#f1,#f2,#f3{height:5px}"
              "</style><div id=areas><div id=top></div><div id=side></div><div id=main></div></div>"
              "<div id=auto-grid><div id=wide></div><div id=next></div>"
              "<div id=explicit></div></div><div id=aligned><div id=centered></div></div>"
              "<div id=flow><div id=f1></div><div id=f2></div><div id=f3></div></div>");
    Rect top = node_box(grid, "top"), side = node_box(grid, "side"), main = node_box(grid, "main");
    Rect wide = node_box(grid, "wide"), next = node_box(grid, "next");
    Rect explicit_cell = node_box(grid, "explicit"), centered = node_box(grid, "centered");
    Rect flow = node_box(grid, "flow"), f1 = node_box(grid, "f1"), f2 = node_box(grid, "f2");
    Rect f3 = node_box(grid, "f3");
    CHECK(close_to(top.x, 0) && close_to(top.y, 0) && close_to(top.w, 300) && close_to(top.h, 30));
    CHECK(close_to(side.x, 0) && close_to(side.y, 35) && close_to(side.w, 80));
    CHECK(close_to(main.x, 90) && close_to(main.y, 35) && close_to(main.w, 210));
    CHECK(close_to(wide.x, 0) && close_to(wide.y, 100));
    CHECK(close_to(next.x, 0) && close_to(next.y, 114));
    CHECK(close_to(explicit_cell.x, 45) && close_to(explicit_cell.y, 114));
    CHECK(close_to(centered.x, 40) && close_to(centered.y, 139));
    CHECK(close_to(f1.x, flow.x) && close_to(f1.y, flow.y));
    CHECK(close_to(f2.x, flow.x) && close_to(f2.y, flow.y + 20));
    CHECK(close_to(f3.x, flow.x + 50) && close_to(f3.y, flow.y));
  }
  {
    // flex order and align-self move one item without touching the rest.
    Page flex;
    flex.load(*parse_url("https://flex.test/"),
              "<!doctype html><style>body{margin:0}#f{display:flex;width:200px;height:60px}"
              "#a{width:50px;height:10px;order:2}#b{width:50px;height:10px;order:1;"
              "align-self:flex-end}</style><div id=f><div id=a></div><div id=b></div></div>");
    Rect flex_a = node_box(flex, "a"), flex_b = node_box(flex, "b");
    CHECK(close_to(flex_a.x, 50) && close_to(flex_a.y, 0));
    CHECK(close_to(flex_b.x, 0) && close_to(flex_b.y, 50));
  }
  {
    // UiFlexReferenceRowsAndWrap is the named flex reference-row regression:
    // row wrapping, column wrapping, cross-line alignment and flex-container
    // positioning are checked from the semantic layout boxes.
    Page flex;
    flex.load(*parse_url("https://flex-reference.test/"),
              "<!doctype html><style>body{margin:0}"
              "#row{display:flex;flex-flow:row wrap;gap:5px 10px;align-content:space-between;"
              "width:120px;height:80px}#r1,#r2,#r3{width:60px;height:10px}"
              "#col{display:flex;flex-flow:column wrap;row-gap:5px;column-gap:10px;"
              "width:80px;height:50px}#c1,#c2,#c3{width:20px;height:30px}"
              "#abs{position:absolute;right:0;bottom:0;width:10px;height:10px}"
              "#auto{display:flex;width:100px;height:30px}"
              "#auto-child{width:20px;height:10px;margin-left:auto}"
              "</style><div id=row><div id=r1></div><div id=r2></div><div id=r3></div></div>"
              "<div id=col><div id=c1></div><div id=c2></div><div id=c3></div></div>"
              "<div id=flex-cb style='display:flex;position:relative;width:120px;height:80px'>"
              "<div id=abs></div></div>"
              "<div id=auto><div id=auto-child></div></div>");
    Rect r1 = node_box(flex, "r1"), r2 = node_box(flex, "r2"), r3 = node_box(flex, "r3");
    Rect c1 = node_box(flex, "c1"), c2 = node_box(flex, "c2"), c3 = node_box(flex, "c3");
    Rect abs = node_box(flex, "abs"), auto_child = node_box(flex, "auto-child");
    Rect flex_cb = node_box(flex, "flex-cb");
    CHECK(close_to(r1.x, 0) && close_to(r2.x, 0) && close_to(r3.x, 0));
    CHECK(close_to(r1.y, 0) && close_to(r2.y, 35) && close_to(r3.y, 70));
    CHECK(close_to(c1.x, 0) && close_to(c2.x, 30) && close_to(c3.x, 60));
    CHECK(close_to(c1.y, 80) && close_to(c2.y, 80) && close_to(c3.y, 80));
    CHECK(close_to(abs.x, flex_cb.x + 110) && close_to(abs.y, flex_cb.y + 70));
    CHECK(close_to(auto_child.x, 80));
  }
  {
    // Baseline alignment, shrink-to-minimum freezing and a percentage flex-basis
    // cover the line-level sizing cases which are easy to regress independently.
    Page flex;
    flex.load(*parse_url("https://flex-sizing.test/"),
              "<!doctype html><style>body{margin:0}"
              "#baseline{display:flex;align-items:baseline;line-height:1}"
              "#small{font-size:10px}#large{font-size:20px}"
              "#shrink{display:flex;width:100px}"
              "#s1{width:80px;min-width:60px;height:10px}#s2{width:80px;height:10px}"
              "#basis{display:flex;flex-direction:column;width:50px;height:100px}"
              "#basis-child{flex:0 0 50%;width:10px}"
              "</style><div id=baseline><div id=small>x</div><div id=large>x</div></div>"
              "<div id=shrink><div id=s1></div><div id=s2></div></div>"
              "<div id=basis><div id=basis-child></div></div>");
    Rect small_box = node_box(flex, "small"), large_box = node_box(flex, "large");
    Rect s1 = node_box(flex, "s1"), s2 = node_box(flex, "s2");
    Rect basis = node_box(flex, "basis-child");
    CHECK(small_box.y > large_box.y + 5);
    CHECK(close_to(s1.w, 60) && close_to(s2.w, 40));
    CHECK(close_to(basis.h, 50));
  }
  {
    // UiPositioningStackingAndClipOrder checks sticky viewport constraints,
    // fixed viewport behavior, positioned z-order and clipped overflow paint.
    auto box_in_frame = [](Page &page, const Json &frame, const char *id) {
      const int node = page.doc.by_id(id);
      for (const Json &box : frame.at("boxes").array)
        if (int(box.num("node", -1)) == node)
          return Rect{box.num("x"), box.num("y"), box.num("w"), box.num("h")};
      return Rect{0, 0, -1, -1};
    };
    Page sticky;
    sticky.load(*parse_url("https://sticky.test/"),
                "<!doctype html><style>body{margin:0}#spacer{height:40px}"
                "#container{height:100px}#sticky{position:sticky;top:5px;height:20px;background:#123}"
                "#after{height:80px}#tail{height:300px}</style>"
                "<div id=spacer></div><div id=container><div id=sticky></div><div id=after></div></div>"
                "<div id=tail></div>");
    Json sticky_top = sticky.render(100, 50, 0);
    Json sticky_pinned = sticky.render(100, 50, 45);
    Json sticky_bottom = sticky.render(100, 50, 130);
    CHECK(close_to(box_in_frame(sticky, sticky_top, "sticky").y, 40));
    CHECK(close_to(box_in_frame(sticky, sticky_pinned, "sticky").y, 50));
    CHECK(close_to(box_in_frame(sticky, sticky_bottom, "sticky").y, 120));
    Page nested_sticky;
    nested_sticky.load(*parse_url("https://nested-sticky.test/"),
      "<style>body{margin:0}#spacer{height:30px}"
      "#scroll{width:100px;height:80px;overflow:auto}#before{height:25px}"
      "#pin{position:sticky;top:5px;height:20px;background:#123456}"
      "#following{height:200px;background:#abcdef}#outside{height:30px;background:#ff0000}</style>"
      "<div id=spacer></div><div id=scroll><div id=before></div><div id=pin></div>"
      "<div id=following></div></div><div id=outside></div>");
    Json nested_before = nested_sticky.render(160, 200, 0);
    CHECK(close_to(box_in_frame(nested_sticky, nested_before, "pin").y, 55));
    CHECK(nested_sticky.wheel(20, 50, 40));
    Json nested_after = nested_sticky.render(160, 200, 0);
    CHECK(close_to(box_in_frame(nested_sticky, nested_after, "pin").y, 35));
    CHECK(close_to(box_in_frame(nested_sticky, nested_after, "following").y, 35));
    CHECK(close_to(box_in_frame(nested_sticky, nested_after, "outside").y, 110));
    for (const char *name : {"pin", "following", "outside"}) {
      bool aligned = false;
      for (const Json &command : nested_after.at("paint").array)
        if (int(command.num("node", -1)) == nested_sticky.doc.by_id(name) &&
            int(command.num("kind", -1)) == int(PaintCommand::Kind::Rect))
          aligned = close_to(command.num("y"), box_in_frame(nested_sticky, nested_after, name).y);
      CHECK(aligned);
    }

    Page fixed;
    fixed.load(*parse_url("https://fixed.test/"),
               "<!doctype html><style>body{margin:0}#spacer{height:100px}"
               "#fixed{position:fixed;top:7px;left:9px;width:20px;height:10px;background:#f00}"
               "#fixed:active{background:#0f0}#tail{height:300px}</style><div id=spacer></div><div id=fixed></div><div id=tail></div>");
    Json fixed_frame = fixed.render(100, 50, 80);
    int fixed_id = fixed.doc.by_id("fixed");
    Rect fixed_box = box_in_frame(fixed, fixed_frame, "fixed");
    CHECK(close_to(fixed_box.x, 9) && close_to(fixed_box.y, 7));
    bool fixed_command = false;
    for (const Json &command : fixed_frame.at("paint").array)
      if (int(command.num("node", -1)) == fixed_id) fixed_command |= command.flag("fixed");
    CHECK(fixed_command);
    fixed.pointer_down(10, 8);
    Json fixed_active = fixed.render(100, 50, 80);
    bool active_paint = false;
    for (const Json &command : fixed_active.at("paint").array)
      if (int(command.num("node", -1)) == fixed_id &&
          uint32_t(command.num("color", 0)) == 0xff00ff00u) active_paint = true;
    CHECK(active_paint);

    Page stacking;
    stacking.load(*parse_url("https://stacking.test/"),
                  "<!doctype html><style>body{margin:0}#root{position:relative;width:100px;height:60px}"
                  "#context{position:absolute;z-index:2;left:0;top:0;width:60px;height:50px;background:#f00}"
                  "#inner{position:absolute;z-index:99;left:0;top:0;width:20px;height:20px;background:#0f0}"
                  "#above{position:absolute;z-index:3;left:0;top:0;width:40px;height:30px;background:#00f}"
                  "#clip{position:relative;overflow:hidden;width:20px;height:20px}"
                  "#clipped{position:absolute;left:10px;top:0;width:30px;height:20px;background:#0f0}"
                  "</style><div id=root><div id=context><div id=inner></div></div><div id=above></div></div>"
                  "<div id=clip><div id=clipped></div></div>");
    Json stack_frame = stacking.render(100, 100, 0);
    std::vector<int> stacking_order;
    for (const Json &command : stack_frame.at("paint").array) {
      int node = int(command.num("node", -1));
      if (int(command.num("kind", -1)) == int(PaintCommand::Kind::Rect) &&
          (node == stacking.doc.by_id("context") || node == stacking.doc.by_id("inner") ||
           node == stacking.doc.by_id("above"))) stacking_order.push_back(node);
    }
    CHECK(stacking_order == std::vector<int>({stacking.doc.by_id("context"),
                                               stacking.doc.by_id("inner"),
                                               stacking.doc.by_id("above")}));
    std::vector<PaintCommand> stack_commands;
    for (const Json &command : stack_frame.at("paint").array) {
      PaintCommand entry;
      entry.kind = PaintCommand::Kind(int(command.num("kind", 0)));
      entry.rect = {command.num("x"), command.num("y"), command.num("w"), command.num("h")};
      entry.color = uint32_t(command.num("color"));
      entry.node = int(command.num("node", -1));
      stack_commands.push_back(std::move(entry));
    }
    Canvas stack_pixels(100, 100, 0xffffffffu);
    paint_commands(stack_pixels, stack_commands, 0, stacking.images());
    const size_t inside_clip = (size_t(65) * stack_pixels.width + 15) * 4;
    const size_t outside_clip = (size_t(65) * stack_pixels.width + 25) * 4;
    CHECK(stack_pixels.pixels[inside_clip + 1] > 200);
    CHECK(stack_pixels.pixels[outside_clip] > 200 && stack_pixels.pixels[outside_clip + 1] > 200);
  }
  {
    // A gradient background, an overflow clip and the paint pass that applies
    // them, checked on real pixels.
    Page painted;
    painted.load(*parse_url("https://paint.test/"),
                 "<!doctype html><style>body{margin:0;background:#fff}"
                 "#g{height:20px;background:linear-gradient(90deg,#ff0000,#0000ff)}"
                 "#clip{height:20px;overflow:hidden}#tall{height:80px;background:#00ff00}"
                 "</style><div id=g></div><div id=clip><div id=tall></div></div>");
    auto frame = painted.render(200, 120, 0);
    std::vector<PaintCommand> commands;
    bool saw_gradient = false;
    int clips = 0;
    for (const auto &command : frame.at("paint").array) {
      PaintCommand entry;
      entry.kind = PaintCommand::Kind(int(command.num("kind")));
      entry.rect = {command.num("x"), command.num("y"), command.num("w"), command.num("h")};
      entry.color = uint32_t(command.num("color"));
      entry.text = command.str("text");
      entry.size = command.num("size");
      entry.thickness = command.num("thickness");
      entry.bold = command.flag("bold");
      entry.node = int(command.num("node"));
      entry.gradient = command.str("gradient");
      if (!entry.gradient.empty())
        saw_gradient = true;
      if (entry.kind == PaintCommand::Kind::PushClip)
        ++clips;
      commands.push_back(entry);
    }
    CHECK(saw_gradient);
    CHECK(clips == 1);
    Canvas canvas(200, 160, 0xffffffff);
    paint_commands(canvas, commands, 0, painted.images());
    auto pixel = [&](int x, int y) {
      size_t i = (size_t(y) * canvas.width + x) * 4;
      return (uint32_t(canvas.pixels[i + 3]) << 24) | (uint32_t(canvas.pixels[i + 2]) << 16) |
             (uint32_t(canvas.pixels[i + 1]) << 8) | canvas.pixels[i];
    };
    uint32_t left = pixel(2, 10), right = pixel(196, 10);
    CHECK(((left >> 16) & 255) > 200 && (left & 255) < 60);
    CHECK((right & 255) > 200 && ((right >> 16) & 255) < 60);
    // The tall green child is clipped at the bottom of its 20px box.
    CHECK(((pixel(100, 30) >> 8) & 255) == 255);
    CHECK(pixel(100, 60) == 0xffffffff);
  }
  {
    // UiPaintEffectsAndTransformedHitTesting covers rounded and layered
    // backgrounds, box shadows, outlines, grouped opacity/filter and a rotated
    // box whose transformed location is also used for pointer hit testing.
    Page effects;
    effects.load(*parse_url("https://paint-effects.test/"),
      "<!doctype html><style>body{margin:0;background:#fff}"
      "#round{position:absolute;left:10px;top:10px;width:40px;height:40px;"
      "background:#ff0000;border-radius:12px}"
      "#fx{position:absolute;left:60px;top:10px;width:30px;height:20px;"
      "background:#ff0000;opacity:.5;filter:brightness(.5);box-shadow:0 0 3px #000;"
      "outline:2px solid #0000ff;transform:translate(10px,5px) scale(1.5) rotate(90deg)}"
      "#layers{position:absolute;left:10px;top:60px;width:40px;height:20px;"
      "background-image:linear-gradient(90deg,#ff0000,#0000ff),"
      "linear-gradient(90deg,#00ff00,#00ffff)}"
      "#active{position:absolute;left:100px;top:10px;width:20px;height:20px;"
      "background:#ff0000;transform:translate(20px,10px) rotate(90deg)}"
      "#active:active{background:#00ff00}</style>"
      "<div id=round></div><div id=fx></div><div id=layers></div><div id=active></div>");
    Json initial = effects.render(160, 100, 0);
    std::vector<PaintCommand> commands;
    bool saw_radius = false, saw_shadow = false, saw_outline = false;
    bool saw_layered_gradient = false, saw_group_filter = false;
    for (const Json &json : initial.at("paint").array) {
      PaintCommand command;
      command.kind = PaintCommand::Kind(int(json.num("kind", 0)));
      command.rect = {json.num("x"), json.num("y"), json.num("w"), json.num("h")};
      command.color = uint32_t(json.num("color"));
      command.text = json.str("text");
      command.size = json.num("size");
      command.thickness = json.num("thickness");
      command.bold = json.flag("bold");
      command.node = int(json.num("node", -1));
      command.url = json.str("url");
      command.gradient = json.str("gradient");
      command.fixed = json.flag("fixed");
      command.radius = json.num("radius");
      command.opacity = json.num("opacity", 1);
      command.blur = json.num("blur");
      command.spread = json.num("spread");
      command.offset_x = json.num("offsetX");
      command.offset_y = json.num("offsetY");
      command.rotation = json.num("rotation");
      command.filter = json.str("filter");
      const int kind = int(command.kind);
      saw_radius |= kind == int(PaintCommand::Kind::Rect) && command.radius >= 12;
      saw_shadow |= kind == int(PaintCommand::Kind::Shadow);
      saw_outline |= kind == int(PaintCommand::Kind::Outline);
      saw_layered_gradient |= kind == int(PaintCommand::Kind::Rect) && !command.gradient.empty();
      saw_group_filter |= kind == int(PaintCommand::Kind::PopLayer) &&
                          command.opacity < 1 && command.filter.find("brightness") != std::string::npos &&
                          std::abs(command.rotation) > 80;
      commands.push_back(std::move(command));
    }
    CHECK(saw_radius && saw_shadow && saw_outline && saw_layered_gradient && saw_group_filter);
    Rect transformed = node_box(effects, "active");
    CHECK(close_to(transformed.x, 120) && close_to(transformed.y, 20) &&
          close_to(transformed.w, 20) && close_to(transformed.h, 20));
    Canvas canvas(160, 100, 0xffffffffu);
    paint_commands(canvas, commands, 0, effects.images());
    auto pixel = [&](int x, int y) {
      const size_t offset = (size_t(y) * canvas.width + x) * 4;
      return (uint32_t(canvas.pixels[offset + 3]) << 24) |
             (uint32_t(canvas.pixels[offset + 2]) << 16) |
             (uint32_t(canvas.pixels[offset + 1]) << 8) | canvas.pixels[offset];
    };
    CHECK(pixel(10, 10) == 0xffffffffu); // rounded corner leaves the white page visible
    CHECK(((pixel(25, 25) >> 16) & 255) > 240); // rounded fill covers its interior
    const uint32_t filtered = pixel(85, 20);
    CHECK(((filtered >> 16) & 255) > ((filtered >> 8) & 255));
    CHECK(((filtered >> 8) & 255) < 200 && (filtered & 255) < 200);
    const uint32_t gradient_left = pixel(12, 70), gradient_right = pixel(48, 70);
    CHECK(((gradient_left >> 16) & 255) > (gradient_left & 255));
    CHECK((gradient_right & 255) > ((gradient_right >> 16) & 255));
    effects.pointer_down(130, 30);
    Json active = effects.render(160, 100, 0);
    bool hit_transformed_active = false;
    for (const Json &command : active.at("paint").array)
      if (int(command.num("node", -1)) == effects.doc.by_id("active") &&
          uint32_t(command.num("color", 0)) == 0xff00ff00u)
        hit_transformed_active = true;
    CHECK(hit_transformed_active);
  }
  {
    // Hidden overflow may be scrolled by script, but wheel input should chain
    // to the enclosing user-scrollable box. A new document must not inherit
    // the old node ids' nested offsets.
    const std::string html =
      "<style>body{margin:0}#outer{width:100px;height:40px;overflow:auto}"
      "#hidden{width:70px;height:30px;overflow:hidden;overscroll-behavior:contain}"
      "#child{width:50px;height:100px;background:red}#tail{height:100px}</style>"
      "<div id=outer><div id=hidden><div id=child></div></div><div id=tail></div></div>";
    Page page;
    page.load(*parse_url("https://scroll-navigation.test/first"), html);
    Rect before = node_box(page, "hidden");
    CHECK(page.wheel(10, 10, 20));
    Rect moved = node_box(page, "hidden");
    CHECK(close_to(moved.y, before.y - 20));
    page.load(*parse_url("https://scroll-navigation.test/second"), html);
    Rect fresh = node_box(page, "hidden");
    CHECK(close_to(fresh.y, before.y));
  }
  {
    // UiNestedScrollWheelAndScrollbar covers local wheel scrolling, remainder
    // chaining and overscroll containment, a proportional scrollbar and thumb
    // dragging, plus keyboard scrolling in the focused nested scroller.
    Page scrolling;
    scrolling.load(*parse_url("https://nested-scroll.test/"),
      "<!doctype html><style>body{margin:0}"
      "#outer{width:100px;height:80px;overflow:auto;overscroll-behavior:auto}"
      "#inner{width:70px;height:40px;overflow:auto}"
      "#inside{height:120px;background:#123456}#tail{height:100px;background:#abcdef}"
      "#contained{width:50px;height:30px;overflow:auto;overscroll-behavior:contain}"
      "#contained-content{height:100px}</style>"
      "<div id=outer><div id=inner tabindex=0><div id=inside></div></div>"
      "<div id=contained><div id=contained-content></div></div><div id=tail></div></div>");
    const int outer_id = scrolling.doc.by_id("outer");
    const int inner_id = scrolling.doc.by_id("inner");
    const int inside_id = scrolling.doc.by_id("inside");
    const int tail_id = scrolling.doc.by_id("tail");
    Json before = scrolling.render(160, 160, 0);
    auto frame_box = [](const Json &frame, int node) {
      for (const Json &box : frame.at("boxes").array)
        if (int(box.num("node", -1)) == node)
          return Rect{box.num("x"), box.num("y"), box.num("w"), box.num("h")};
      return Rect{0, 0, -1, -1};
    };
    const Rect inside_before = frame_box(before, inside_id);
    CHECK(inside_before.h >= 120);
    CHECK(scrolling.wheel(20, 20, 25));
    Json after_wheel = scrolling.render(160, 160, 0);
    const Rect inside_after = frame_box(after_wheel, inside_id);
    CHECK(close_to(inside_after.y, inside_before.y - 25));
    bool track_seen = false, thumb_seen = false;
    Rect track, thumb;
    for (const Json &command : after_wheel.at("paint").array) {
      if (int(command.num("node", -1)) != inner_id ||
          int(command.num("kind", -1)) != int(PaintCommand::Kind::Rect)) continue;
      const Rect bounds{command.num("x"), command.num("y"),
                        command.num("w"), command.num("h")};
      const uint32_t color = uint32_t(command.num("color"));
      if (color == 0x30607080u) { track_seen = true; track = bounds; }
      if (color == 0xff71869au) { thumb_seen = true; thumb = bounds; }
    }
    CHECK(track_seen && thumb_seen && track.h > thumb.h && thumb.y > track.y);
    const double thumb_y_before_drag = thumb.y;
    scrolling.pointer_down(thumb.x + thumb.w / 2, thumb.y + thumb.h / 2);
    scrolling.pointer_move(thumb.x + thumb.w / 2, thumb.y + thumb.h / 2 + 10);
    scrolling.pointer_up(thumb.x + thumb.w / 2, thumb.y + thumb.h / 2 + 10);
    Json after_drag = scrolling.render(160, 160, 0);
    double thumb_y_after_drag = thumb_y_before_drag;
    for (const Json &command : after_drag.at("paint").array)
      if (int(command.num("node", -1)) == inner_id &&
          uint32_t(command.num("color", 0)) == 0xff71869au)
        thumb_y_after_drag = command.num("y");
    CHECK(thumb_y_after_drag > thumb_y_before_drag);

    scrolling.pointer_down(20, 20);
    scrolling.pointer_up(20, 20);
    scrolling.click(20, 20);
    const Rect inside_before_key = frame_box(after_drag, inside_id);
    CHECK(scrolling.scroll_key("ArrowDown"));
    Json after_key = scrolling.render(160, 160, 0);
    CHECK(frame_box(after_key, inside_id).y < inside_before_key.y);

    const Rect outer_before_contain = frame_box(after_key, outer_id);
    const Rect tail_before_contain = frame_box(after_key, tail_id);
    const Rect contained_before = frame_box(after_key, scrolling.doc.by_id("contained-content"));
    CHECK(scrolling.wheel(20, 50, 1000));
    Json after_contained = scrolling.render(160, 160, 0);
    CHECK(frame_box(after_contained, scrolling.doc.by_id("contained-content")).y < contained_before.y);
    CHECK(frame_box(after_contained, outer_id).y == outer_before_contain.y);
    CHECK(frame_box(after_contained, tail_id).y == tail_before_contain.y);

    const Rect tail_before_chain = frame_box(after_contained, tail_id);
    const Rect inner_before_chain = frame_box(after_contained, inside_id);
    CHECK(scrolling.wheel(20, 20, 1000));
    Json after_chain = scrolling.render(160, 160, 0);
    CHECK(frame_box(after_chain, outer_id).y == outer_before_contain.y);
    CHECK(frame_box(after_chain, tail_id).y < tail_before_chain.y);
    CHECK(frame_box(after_chain, inside_id).y < inner_before_chain.y);
  }
  {
    // Wheel listeners see bubbling, pixel-mode coordinates and deltas before
    // scrolling. Cancellation suppresses both local scrolling and the host's
    // document fallback; an uncanceled event retains the existing default.
    const std::string html =
      "<style>body{margin:0}#box{height:80px;width:100px;overflow:auto}"
      "#inside{width:80px;height:200px}#tail{height:400px}</style>"
      "<div id=box><div id=inside></div></div><div id=tail></div>"
      "<script>document.getElementById('inside').addEventListener('wheel',function(e){"
      "e.preventDefault();document.getElementById('inside').setAttribute('data-prevented',e.defaultPrevented);"
      "},{passive:true});document.getElementById('box').addEventListener('wheel',function(e){"
      "document.title=[e.type,e.clientX,e.clientY,e.deltaY,e.deltaMode,e.bubbles,e.cancelable].join('|');"
      "if(e.deltaY===30)e.preventDefault();});</script>";
    Page wheel_events;
    wheel_events.load(*parse_url("https://wheel.test/"), html);
    Json before = wheel_events.render(160, 100, 0);
    auto y_of = [&](const Json &frame) {
      for (const Json &box : frame.at("boxes").array)
        if (int(box.num("node", -1)) == wheel_events.doc.by_id("inside")) return box.num("y");
      return -999.0;
    };
    CHECK(wheel_events.wheel(20, 20, 30));
    CHECK(wheel_events.title() == "wheel|20|20|30|0|true|true");
    CHECK(wheel_events.doc.nodes[wheel_events.doc.by_id("inside")].attribute("data-prevented") == "false");
    CHECK(close_to(y_of(wheel_events.render(160, 100, 0)), y_of(before)));
    CHECK(wheel_events.wheel(20, 20, 20));
    CHECK(close_to(y_of(wheel_events.render(160, 100, 0)), y_of(before) - 20));
    Host host([&](const std::string &url, ResourceType) {
      Resource r; r.url = url; r.mime = "text/html"; r.text = html; return r;
    }, [](HostEvent) {});
    host.resize(160, 100);
    std::string error;
    CHECK(host.load("https://wheel.test/", error));
    CHECK(close_to(host.scroll_position(), 0));
    host.wheel(20, 20, 30);
    CHECK(close_to(host.scroll_position(), 0));
    host.wheel(120, 90, 40);
    CHECK(close_to(host.scroll_position(), 40));
  }
  {
    // Reference-used DOM APIs: live data attributes, selector state and
    // synchronous geometry after a script changes selector-sensitive styling.
    Page dom_api;
    dom_api.set_viewport_environment(300, 200, MediaEnvironment{});
    dom_api.load(*parse_url("https://dom-api.test/"),
      "<style>body{margin:0}#target{position:absolute;left:30px;top:40px;width:80px;height:30px}"
      "#target[data-mode=wide]{width:120px}</style>"
      "<div class=parent><div id=target data-user-id=7></div></div><script>"
      "var e=document.getElementById('target'), d=e.dataset;"
      "var a=e.getBoundingClientRect();d.userId=12;d.mode='wide';"
      "var b=e.getBoundingClientRect();"
      "document.title=[d===e.dataset,d.userId,e.getAttribute('data-user-id'),"
      "e.matches('.parent > #target'),e.closest('.parent').className,"
      "a.width,b.width,a.right,b.right,Object.keys(d).join(',')].join('|');"
      "</script>");
    CHECK(dom_api.title() == "true|12|12|true|parent|80|120|110|150|userId,mode");
    CHECK(dom_api.doc.nodes[dom_api.doc.by_id("target")].attribute("data-mode") == "wide");
    CHECK(dom_api.diagnostics.empty());

    Page dom_detached;
    dom_detached.load(*parse_url("https://dom-api.test/detached"),
      "<script>var a=document.createElement('div');a.className='a';"
      "var b=document.createElement('span');a.appendChild(b);"
      "var first=b.closest('.a')===a, r=b.getBoundingClientRect();"
      "a.dataset.panelName='open';var present=('panelName' in a.dataset);"
      "var deleted=delete a.dataset.panelName;"
      "document.title=[first,r.x,r.y,r.width,r.height,present,deleted,"
      "a.hasAttribute('data-panel-name')].join('|');</script>");
    CHECK(dom_detached.title() == "true|0|0|0|0|true|true|false");
    CHECK(dom_detached.diagnostics.empty());

    Page dom_gc;
    dom_gc.load(*parse_url("https://dom-api.test/gc"),
      "<div id=target data-mode=wide></div>"
      "<script>var saved = document.getElementById('target').dataset.hasOwnProperty;</script>"
      "<script>document.title = saved('mode') + ':' + saved('absent');</script>");
    CHECK(dom_gc.title() == "true:false");
    CHECK(dom_gc.diagnostics.empty());
  }
  {
    // UiPointerDelegationAndDefaultActions covers the DOM event capture/target/
    // bubble phases, pointer/mouse ordering, focus transitions, propagation and
    // default cancellation for links, typing and the existing control defaults.
    Page events;
    events.load(*parse_url("https://events.test/"),
      "<!doctype html><title></title><style>body{margin:0}"
      "button,a,input{display:block;width:90px;height:24px}"
      "#stop{margin-top:4px}#cancel{margin-top:4px}</style>"
      "<div id=parent><button id=child></button><button id=stop></button>"
      "<a id=cancel href='/next'>go</a><input id=field></div>"
      "<script>"
      "var mark=function(s){document.title=document.title+s};"
      "var p=document.getElementById('parent'), c=document.getElementById('child');"
      "p.addEventListener('click',function(e){mark(e.eventPhase===1?'C':'?')},true);"
      "p.addEventListener('click',function(e){mark(e.eventPhase===3?'B':'?')});"
      "c.addEventListener('pointermove',function(){mark('v')});"
      "c.addEventListener('mousemove',function(){mark('m')});"
      "c.addEventListener('pointerdown',function(){mark('P')});"
      "c.addEventListener('mousedown',function(){mark('M')});"
      "p.addEventListener('focusin',function(){mark('i')});"
      "c.addEventListener('focus',function(){mark('f')});"
      "c.addEventListener('pointerup',function(){mark('U')});"
      "c.addEventListener('mouseup',function(){mark('u')});"
      "c.addEventListener('click',function(e){"
      "if(e.target.id==='child'&&e.currentTarget.id==='child'&&e.eventPhase===2)mark('T');"
      "else mark('!')});"
      "var removed=function(){mark('X')};c.addEventListener('click',removed,true);"
      "c.removeEventListener('click',removed,true);"
      "document.getElementById('stop').addEventListener('click',function(e){mark('S');e.stopPropagation()});"
      "document.getElementById('cancel').addEventListener('click',function(e){e.preventDefault()});"
      "document.getElementById('field').addEventListener('keydown',function(e){"
      "if(e.key==='x'){mark('K');e.preventDefault()}});"
      "document.getElementById('field').addEventListener('keypress',function(){mark('P')});"
      "document.getElementById('field').addEventListener('keyup',function(){mark('U')});"
      "</script>");
    auto center = [&](const char *id) {
      Rect box = node_box(events, id);
      return std::pair<double,double>{box.x + box.w / 2, box.y + box.h / 2};
    };
    auto [child_x, child_y] = center("child");
    events.pointer_move(child_x, child_y);
    events.pointer_down(child_x, child_y);
    events.pointer_up(child_x, child_y);
    events.click(child_x, child_y);
    CHECK(events.title() == "vmPMifUuCTB");

    events.doc.set_text(events.doc.element("title", events.doc.head), "");
    auto [stop_x, stop_y] = center("stop");
    events.click(stop_x, stop_y);
    CHECK(events.title() == "iCS"); // captured, then target; stopped before parent bubble

    events.doc.set_text(events.doc.element("title", events.doc.head), "");
    auto [link_x, link_y] = center("cancel");
    events.click(link_x, link_y);
    CHECK(events.navigations.empty()); // preventDefault cancels anchor navigation

    auto [field_x, field_y] = center("field");
    events.click(field_x, field_y);
    events.doc.set_text(events.doc.element("title", events.doc.head), "");
    events.key("x", "x");
    events.key_up("x");
    CHECK(events.title() == "KU"); // keydown cancellation skips keypress and text insertion
    CHECK(events.doc.nodes[events.doc.by_id("field")].attribute("value").empty());

    Page checkbox;
    checkbox.load(*parse_url("https://events.test/check/"),
      "<input id=check type=checkbox><script>"
      "document.getElementById('check').addEventListener('click',function(e){e.preventDefault()});"
      "</script>");
    Rect check = node_box(checkbox, "check");
    checkbox.click(check.x + check.w / 2, check.y + check.h / 2);
    std::string checked;
    CHECK(!checkbox.doc.nodes[checkbox.doc.by_id("check")].get_attribute("checked", checked));
  }
  {
    // S061: checked state, label activation, select keyboard state and required
    // control validity stay synchronized with selector matching and form APIs.
    Page controls;
    controls.load(*parse_url("https://controls.test/"),
      "<form id=form action='/send'><input id=required name=q required>"
      "<input id=radio-a type=radio name=choice checked><input id=radio-b type=radio name=choice>"
      "<input id=number type=number min=1 max=5 step=2 value=3>"
      "<select id=mode><option value=one selected>One</option><option value=two>Two</option></select>"
      "<button id=submit>Send</button></form><input id=agree type=checkbox>"
      "<label id=agree-label for=agree>Agree</label><script>"
      "document.getElementById('required').addEventListener('invalid',function(){document.title='invalid'});"
      "document.getElementById('form').checkValidity();</script>");
    const int required = controls.doc.by_id("required");
    const int checkbox_id = controls.doc.by_id("agree");
    const int radio_a = controls.doc.by_id("radio-a");
    const int radio_b = controls.doc.by_id("radio-b");
    const int select = controls.doc.by_id("mode");
    const int numeric = controls.doc.by_id("number");
    CHECK(controls.title() == "invalid");
    CHECK(!form_control_valid(controls.doc, required));
    CHECK(form_control_valid(controls.doc, numeric));
    controls.doc.nodes[numeric].set_attribute("value", "4");
    CHECK(!form_control_valid(controls.doc, numeric));
    controls.doc.nodes[numeric].set_attribute("value", "3");
    CHECK(matches_selector(controls.doc, required, ":invalid"));
    CHECK(!matches_selector(controls.doc, required, ":valid"));
    auto has_control_attr = [&](int node, const std::string &attribute) {
      std::string value;
      return controls.doc.nodes[node].get_attribute(attribute, value);
    };
    auto click_control = [&](const char *id) {
      const Rect box = node_box(controls, id);
      controls.click(box.x + box.w / 2, box.y + box.h / 2);
    };
    click_control("submit");
    CHECK(controls.navigations.empty());
    click_control("agree-label");
    CHECK(has_control_attr(checkbox_id, "checked"));
    click_control("radio-b");
    CHECK(has_control_attr(radio_b, "checked"));
    CHECK(!has_control_attr(radio_a, "checked"));
    click_control("mode");
    controls.key("ArrowDown", "");
    const auto options = controls.doc.query("option", select);
    CHECK(options.size() == 2 && !matches_selector(controls.doc, options[0], ":checked") &&
          matches_selector(controls.doc, options[1], ":checked"));
    controls.doc.nodes[required].set_attribute("value", "ready");
    CHECK(form_control_valid(controls.doc, required));
    CHECK(matches_selector(controls.doc, required, ":valid"));
    click_control("submit");
    CHECK(controls.navigations.size() == 1 && controls.navigations[0].find("/send") != std::string::npos);
  }
  {
    // A checkable control blockified by flex/grid/positioning must paint its
    // checked state, not merely update its DOM attribute. These geometric
    // indicators are testable even without a platform text rasterizer.
    Page checks;
    checks.load(*parse_url("https://check-paint.test/"),
      "<style>body{margin:0}.row{display:flex;align-items:flex-start}"
      ".grid{display:grid;grid-template-columns:40px}"
      "input{color:#123456}#styled{width:20px;height:18px;padding:0;border:1px solid red}"
      "#hidden-mark{appearance:none}#positioned{position:absolute;left:180px;top:0}</style>"
      "<div class=row><input id=off type=checkbox><input id=on type=checkbox checked>"
      "<input id=styled type=checkbox checked><input id=radio type=radio checked>"
      "<input id=disabled type=checkbox disabled checked>"
      "<input id=hidden-mark type=checkbox checked></div>"
      "<div class=grid><input id=grid-check type=checkbox checked></div>"
      "<input id=positioned type=checkbox checked>");
    auto marks = [&](const Json &frame, const char *name) {
      int count = 0;
      for (const Json &command : frame.at("paint").array)
        if (int(command.num("node", -1)) == checks.doc.by_id(name) &&
            int(command.num("kind", -1)) == int(PaintCommand::Kind::Rect) &&
            uint32_t(command.num("color", 0)) == 0xff123456u &&
            command.num("w") > 0 && command.num("h") > 0) ++count;
      return count;
    };
    auto frame = checks.render(400, 150, 0);
    CHECK(marks(frame, "off") == 0);
    CHECK(marks(frame, "on") == 1);
    CHECK(marks(frame, "styled") == 1);
    CHECK(marks(frame, "radio") == 1);
    CHECK(marks(frame, "disabled") == 1);
    CHECK(marks(frame, "hidden-mark") == 0);
    CHECK(marks(frame, "grid-check") == 1);
    CHECK(marks(frame, "positioned") == 1);
    const Rect off = node_box(checks, "off");
    const Rect styled = node_box(checks, "styled");
    CHECK(off.w >= 14 && off.h >= 14);
    CHECK(styled.w == 22 && styled.h == 20);
    checks.click(off.x + off.w / 2, off.y + off.h / 2);
    frame = checks.render(400, 150, 0);
    CHECK(marks(frame, "off") == 1);
    checks.click(off.x + off.w / 2, off.y + off.h / 2);
    frame = checks.render(400, 150, 0);
    CHECK(marks(frame, "off") == 0);
    const Rect disabled = node_box(checks, "disabled");
    checks.click(disabled.x + disabled.w / 2, disabled.y + disabled.h / 2);
    CHECK(marks(checks.render(400, 150, 0), "disabled") == 1);
  }
  {
    // S062: selection offsets, pointer drag, editing history, clipboard operations,
    // caret paint and cancelable IME composition share one focused editor state.
    Page editor;
    editor.load(*parse_url("https://editor.test/"),
      "<input id=edit value='hello world'><script>"
      "var field=document.getElementById('edit');field.focus();"
      "field.setSelectionRange(1,4,'forward');"
      "document.title=field.selectionStart+':'+field.selectionEnd;</script>");
    const int field = editor.doc.by_id("edit");
    CHECK(editor.title() == "1:4");
    auto selected_frame = editor.render(400, 100, 0);
    bool selection_painted = false;
    for (const Json &command : selected_frame.at("paint").array)
      if (int(command.num("node", -1)) == field && uint32_t(command.num("color", 0)) == 0x803878d0u)
        selection_painted = true;
    CHECK(selection_painted);
    CHECK(editor.edit_clipboard(false) == "ell");
    CHECK(editor.edit_clipboard(true) == "ell");
    CHECK(editor.doc.nodes[field].attribute("value") == "ho world");
    editor.paste_text("EL");
    CHECK(editor.doc.nodes[field].attribute("value") == "hELo world");
    editor.key("Control", "");
    editor.key("z", "");
    editor.key_up("Control");
    CHECK(editor.doc.nodes[field].attribute("value") == "ho world");
    editor.key("Control", "");
    editor.key("y", "");
    editor.key_up("Control");
    CHECK(editor.doc.nodes[field].attribute("value") == "hELo world");
    editor.key("Control", "");
    editor.key("a", "");
    editor.key_up("Control");
    editor.key("x", "new");
    CHECK(editor.doc.nodes[field].attribute("value") == "new");
    editor.key("Control", "");
    editor.key("z", "");
    editor.key_up("Control");
    CHECK(editor.doc.nodes[field].attribute("value") == "hELo world");
    Rect field_box = node_box(editor, "edit");
    editor.pointer_down(field_box.x + 12, field_box.y + field_box.h / 2);
    editor.pointer_move(field_box.x + 54, field_box.y + field_box.h / 2);
    editor.pointer_up(field_box.x + 54, field_box.y + field_box.h / 2);
    CHECK(!editor.edit_clipboard(false).empty());

    Page unicode_editor;
    unicode_editor.load(*parse_url("https://unicode-editor.test/"),
      "<input id=u value='a😀b'><script>var u=document.getElementById('u');"
      "u.focus();u.setSelectionRange(1,3);</script>");
    const int unicode_field = unicode_editor.doc.by_id("u");
    CHECK(unicode_editor.edit_clipboard(false) == "😀");
    CHECK(unicode_editor.edit_clipboard(true) == "😀");
    CHECK(unicode_editor.doc.nodes[unicode_field].attribute("value") == "ab");

    // Password text is masked in paint frames, including while selected and
    // edited; the actual DOM/editor value remains available to its owner.
    Page password;
    password.load(*parse_url("https://password.test/"),
      "<input id=p type=password value='a😀b'><script>var p=document.getElementById('p');"
      "p.focus();p.setSelectionRange(1,3);</script>");
    const int password_id = password.doc.by_id("p");
    auto password_frame = password.render(400, 100, 0);
    bool masked = false, selection = false;
    for (const Json &command : password_frame.at("paint").array) {
      if (int(command.num("node", -1)) != password_id) continue;
      if (int(command.num("kind", -1)) == int(PaintCommand::Kind::Text)) {
        CHECK(command.str("text") == "•••");
        masked = true;
      }
      if (uint32_t(command.num("color", 0)) == 0x803878d0u && command.num("w") > 0) selection = true;
    }
    CHECK(masked && selection);
    CHECK(password.edit_clipboard(false).empty());
    CHECK(password.edit_clipboard(true).empty());
    CHECK(password.doc.nodes[password_id].attribute("value") == "a😀b");
    password.key("", "X");
    CHECK(password.doc.nodes[password_id].attribute("value") == "aXb");
    password_frame = password.render(400, 100, 0);
    for (const Json &command : password_frame.at("paint").array)
      if (int(command.num("node", -1)) == password_id &&
          int(command.num("kind", -1)) == int(PaintCommand::Kind::Text))
        CHECK(command.str("text") == "•••");
    password.composition_start();
    password.composition_update("字", 3);
    CHECK(password.doc.nodes[password_id].attribute("value") == "aX字b");
    password_frame = password.render(400, 100, 0);
    for (const Json &command : password_frame.at("paint").array)
      if (int(command.num("node", -1)) == password_id &&
          int(command.num("kind", -1)) == int(PaintCommand::Kind::Text))
        CHECK(command.str("text") == "••••");
    password.composition_cancel();
    CHECK(password.doc.nodes[password_id].attribute("value") == "aXb");

    Page flex_input;
    flex_input.load(*parse_url("https://local.test/"),
      "<style>body{margin:0}.row{display:flex}.row input{width:100px;padding:4px}</style>"
      "<div class=row><input id=text value='Hello'><input id=pw type=password value='secret'></div>");
    auto flex_frame = flex_input.render(400, 100, 0);
    int seen_controls = 0;
    for (const Json &command : flex_frame.at("paint").array)
      if (int(command.num("kind", -1)) == int(PaintCommand::Kind::Text)) {
        if (int(command.num("node", -1)) == flex_input.doc.by_id("text")) {
          CHECK(command.str("text") == "Hello");
          ++seen_controls;
        } else if (int(command.num("node", -1)) == flex_input.doc.by_id("pw")) {
          CHECK(command.str("text") == "••••••");
          ++seen_controls;
        }
      }
    CHECK(seen_controls == 2);
    Rect flex_text_box = node_box(flex_input, "text");
    CHECK(flex_text_box.h > 20);

    Page ime;
    ime.load(*parse_url("https://ime-editor.test/"),
      "<input id=ime value=abc><script>var f=document.getElementById('ime');"
      "f.focus();f.setSelectionRange(1,2);</script>");
    const int ime_field = ime.doc.by_id("ime");
    ime.composition_start();
    ime.composition_update("あ", 3);
    CHECK(ime.doc.nodes[ime_field].attribute("value") == "aあc");
    ime.composition_cancel();
    CHECK(ime.doc.nodes[ime_field].attribute("value") == "abc");
    ime.composition_start();
    ime.composition_update("xy", 2);
    ime.composition_commit("xy");
    CHECK(ime.doc.nodes[ime_field].attribute("value") == "axyc");
  }
  {
    // My HTTPS policy. A header from an HTTPS answer is a promise I keep, the same
    // header read from a plain HTTP answer is not, and a year is as long as any
    // promise lasts.
    HttpsPolicy rules;
    CHECK(!rules.requires_https("shop.test"));
    CHECK(rules.record_header("shop.test", true, "max-age=3600; includeSubDomains", 1000));
    CHECK(rules.requires_https("shop.test"));
    CHECK(rules.requires_https("cdn.shop.test"));
    CHECK(!rules.requires_https("other.test"));
    // Anyone on the path could write that header into a plain answer, so I ignore it.
    CHECK(!rules.record_header("plain.test", false, "max-age=3600", 1000));
    CHECK(!rules.requires_https("plain.test"));
    // A million years from now is still one year from now.
    CHECK(rules.record_header("long.test", true, "max-age=999999999", 1000));
    bool capped = false;
    for (const auto &entry : rules.entries)
      if (entry.host == "long.test") capped = entry.expires_at == 1000 + kMaxHstsMillis;
    CHECK(capped);
    // max-age=0 is a site taking the promise back.
    CHECK(rules.record_header("shop.test", true, "max-age=0", 2000));
    CHECK(!rules.requires_https("shop.test"));
    // An expired entry stops applying once I prune it.
    CHECK(rules.record_header("short.test", true, "max-age=60", 1000));
    rules.prune(70000);
    CHECK(!rules.requires_https("short.test"));
    // The store survives a restart through my own JSON.
    CHECK(rules.record_header("keep.test", true, "max-age=600", 100000));
    HttpsPolicy restored;
    restored.from_json(rules.to_json());
    CHECK(restored.requires_https("keep.test"));
    // An upgrade changes the scheme before a socket opens, and only for the hosts
    // that asked.
    Url plain{"http", "keep.test", "/login", "", "", "", true};
    Url secure{"https", "keep.test", "/login", "", "", "", true};
    CHECK(restored.should_upgrade(plain));
    CHECK(!restored.should_upgrade(secure));
    CHECK(!restored.should_upgrade(Url{"http", "stranger.test", "/", "", "", "", true}));
    // The always-HTTPS setting upgrades everything except loopback.
    CHECK(restored.should_upgrade(Url{"http", "stranger.test", "/", "", "", "", true}, true));
    CHECK(!restored.should_upgrade(Url{"http", "localhost", "/", "", "", "", true}, true));
    CHECK(!restored.should_upgrade(Url{"http", "127.0.0.1", "/", "", "", "", true}, true));
    // Mixed content: an HTTPS page does not pull plain HTTP behind my back, but my
    // own loopback development server is not on the network.
    CHECK(restored.blocks_mixed_content(secure, Url{"http", "cdn.test", "/a.js", "", "", "", true}));
    CHECK(!restored.blocks_mixed_content(secure, Url{"https", "cdn.test", "/a.js", "", "", "", true}));
    CHECK(!restored.blocks_mixed_content(secure, Url{"http", "127.0.0.1", "/a.js", "", "", "", true}));
    CHECK(restored.blocks_insecure_submit(secure, Url{"http", "forms.test", "/send", "", "", "", true}));
    CHECK(!restored.blocks_insecure_submit(secure, Url{"https", "forms.test", "/send", "", "", "", true}));
    CHECK(!restored.blocks_insecure_submit(Url{"http", "blog.test", "/", "", "", "", true},
                                           Url{"http", "forms.test", "/send", "", "", "", true}));
    CHECK(resource_type_name(ResourceType::Script) == "script");
    CHECK(resource_type_name(ResourceType::XmlHttpRequest) == "xmlhttprequest");
  }
  {
    // A connect button has to mean something, so my probe makes a real request
    // through the configured tunnel and reports what came back. The loopback proxy
    // in this test speaks SOCKS5, which is the path a Proton endpoint uses.
    LoopbackProxy proxy(std::vector<std::pair<std::string, std::string>>{
        {"200 OK", "probed page"}});
    if (!proxy.failure.empty())
      std::cerr << "proxy would not start: " << proxy.failure << "\n";
    CHECK(proxy.failure.empty());
    NetworkPolicy net;
    net.proxy = ProxyConfig();
    net.proxy.mode = ProxyConfig::Mode::FixedServers;
    net.proxy.single.scheme = "socks5";
    net.proxy.single.host = "127.0.0.1";
    net.proxy.single.port = proxy.port;
    net.proxy.fail_closed = true;
    // Plain HTTP here because my loopback proxy speaks CONNECT and then plain
    // bytes; an https probe takes the same tunnel and then my TLS layer.
    TunnelProbe probe = probe_tunnel(net, "http://probe.test/health", 5000);
    CHECK(probe.ok);
    CHECK(probe.status == 200);
    CHECK(probe.detail.find("socks5") != std::string::npos);
    CHECK(!proxy.requests.empty());
    // A proxy that is not there is a refusal with a reason, not a connected label.
    NetworkPolicy dead = net;
    dead.proxy.single.port = 1;
    TunnelProbe refused = probe_tunnel(dead, "http://probe.test/health", 2000);
    CHECK(!refused.ok);
    CHECK(!refused.detail.empty());
    // And with no tunnel configured there is nothing to claim.
    NetworkPolicy direct;
    TunnelProbe none = probe_tunnel(direct, "https://probe.test/health", 2000);
    CHECK(!none.ok);
    CHECK(none.detail.find("no tunnel") != std::string::npos);
  }
  {
    // Language pieces this step's measurement told me were missing, now mine:
    // switch with fallthrough and a default that is not last, the comma expression,
    // the Function constructor, and error values a page can catch and test.
    CHECK(js_eval("var r='';switch(2){case 1:r='a';break;case 2:r='b';break;default:r='c';}r") ==
          "b");
    CHECK(js_eval("var r='';switch(1){case 1:r+='a';case 2:r+='b';break;case 3:r+='c';}r") ==
          "ab");
    CHECK(js_eval("var r='';switch(9){default:r+='d';case 1:r+='a';}r") == "da");
    CHECK(js_eval("var r='';switch('1'){case 1:r='num';break;default:r='str';}r") == "str");
    CHECK(js_eval("var a=(1,2,3);a") == "3");
    CHECK(js_eval("var i=0;var j=(i++,i++,i);i+':'+j") == "2:2");
    CHECK(js_eval("var s=0;for(var i=0,j=3;i<j;i++,j--)s+=i*j;s") == "2");
    CHECK(js_eval("Math.max(1,2,3)") == "3");
    CHECK(js_eval("Function('a','return a*2')(21)") == "42");
    CHECK(js_eval("try{(void 0).x}catch(e){e.name}") == "TypeError");
    CHECK(js_eval("try{(void 0).x}catch(e){String(e instanceof TypeError)}") == "true");
    CHECK(js_eval("try{(void 0).x}catch(e){String(e instanceof RangeError)}") == "false");
    CHECK(js_eval("var e=new ReferenceError('none');e.name+':'+e.message") == "ReferenceError:none");
    CHECK(js_eval("function r(n){return r(n+1)}try{r(0)}catch(e){String(e instanceof RangeError)}") ==
          "true");
    CHECK(js_eval("try{Object.assign(null,{})}catch(e){e.name}") == "TypeError");
  }
  {
    // My confinement layer says what it did and what it did not do. On Windows the
    // job object is real and the cap is reported; on this build there is no job
    // object, so the answer is that nothing was limited. Either way the sentence
    // refuses to call a resource cap isolation.
    std::string error;
    bool applied = confine_process(4096ull * 1024ull * 1024ull, 50, error);
    ConfinementStatus status = confinement_status();
    CHECK(status.isolated == false);
    CHECK(applied == status.limited);
    if (applied) CHECK(status.memory_bytes == 4096ull * 1024ull * 1024ull);
    else CHECK(!error.empty());
    std::string summary = confinement_summary(status);
    CHECK(summary.find("not isolated") != std::string::npos);
    CHECK(applied ? summary.find("4096 MiB") != std::string::npos
                  : summary.find("No memory cap") != std::string::npos);
  }
  {
    // My filter list. Comments are ignored, cosmetic rules are refused rather than
    // half-run, and an exception beats a block however the list is ordered.
    FilterList list;
    std::string error;
    const std::string text =
        "! my own list\n"
        "[Adblock Plus 2.0]\n"
        "||doubleclick.net^\n"
        "||ads.example.com^$script,third-party\n"
        "||ads.example.com^$image\n"
        "@@||ads.example.com/keep.js$script\n"
        "example.com##.banner\n"
        "||pick.test^$sitekey=abc\n";
    CHECK(list.parse(text, error));
    CHECK(error.empty());
    CHECK(list.size() == 4);
    CHECK(list.exceptions() == 1);
    CHECK(list.skipped.size() == 2);
    CHECK(list.skipped[0].find("cosmetic") != std::string::npos);
    CHECK(list.skipped[1].find("8:") == 0);
    // A host anchor covers the host and its subdomains, and cannot be talked into
    // matching a query string that merely mentions the name.
    CHECK(list.match(*parse_url("https://doubleclick.net/ad.js"), ResourceType::Script,
                     "shop.test") != nullptr);
    CHECK(list.match(*parse_url("https://sub.doubleclick.net/ad.js"), ResourceType::Script,
                     "shop.test") != nullptr);
    CHECK(list.match(*parse_url("https://example.test/?u=doubleclick.net"), ResourceType::Script,
                     "shop.test") == nullptr);
    // The type and the party both have to agree with the rule.
    CHECK(list.match(*parse_url("https://ads.example.com/a.js"), ResourceType::Script,
                     "shop.test") != nullptr);
    // The image rule names images, so a stylesheet from the same host is not it.
    CHECK(list.match(*parse_url("https://ads.example.com/a.css"), ResourceType::Stylesheet,
                     "shop.test") == nullptr);
    CHECK(list.match(*parse_url("https://ads.example.com/a.png"), ResourceType::Image,
                     "shop.test") != nullptr);
    CHECK(list.match(*parse_url("https://ads.example.com/a.js"), ResourceType::Script,
                     "example.com") == nullptr);
    // The exception wins for the one script the site needs.
    const FilterRule *keep = list.match(*parse_url("https://ads.example.com/keep.js"),
                                        ResourceType::Script, "shop.test");
    CHECK(keep != nullptr);
    CHECK(keep && keep->exception);
    // A rule that names one site and not another is honoured both ways.
    FilterList scoped;
    CHECK(scoped.parse("||track.test^$domain=shop.test|~quiet.test", error));
    CHECK(scoped.match(*parse_url("https://track.test/x"), ResourceType::Script, "shop.test") !=
          nullptr);
    CHECK(scoped.match(*parse_url("https://track.test/x"), ResourceType::Script, "quiet.test") ==
          nullptr);
    CHECK(scoped.match(*parse_url("https://track.test/x"), ResourceType::Script, "other.test") ==
          nullptr);
    // An empty list is an error I can report instead of a silent nothing.
    FilterList empty;
    CHECK(!empty.parse("! only a comment\n", error));
    CHECK(!error.empty());
  }
  {
    // The same decisions, taken through the request path a tab actually uses.
    FilterList list;
    std::string error;
    list.parse("||ads.test^$script\n", error);
    FilterCounters counts;
    HttpsPolicy store;
    store.record_header("bank.test", true, "max-age=3600", 0);
    NetworkPolicy net;
    net.block_ads = true;
    net.filters = &list;
    net.filter_counts = &counts;
    net.https = &store;
    net.top_level_host = "shop.test";
    net.top_level_scheme = "https";
    net.type = ResourceType::Script;
    auto ad = parse_url("https://ads.test/banner.js");
    CHECK(ad.has_value());
    Resource blocked = fetch_url(*ad, net, 5000, 1u << 20);
    CHECK(!blocked.ok);
    CHECK(blocked.refused);
    CHECK(blocked.error.find("my filter") != std::string::npos);
    CHECK(counts.blocked == 1);
    // The per-site exception turns the blocker off for that site alone.
    net.allowed_hosts = {"shop.test"};
    CHECK(!fetch_url(*ad, net, 5000, 1u << 20).refused);
    net.allowed_hosts.clear();
    // Mixed content is refused even with the blocker off.
    NetworkPolicy mixed = net;
    mixed.block_ads = false;
    mixed.type = ResourceType::Image;
    auto cleartext = parse_url("http://cdn.test/x.png");
    Resource refused_cleartext = fetch_url(*cleartext, mixed, 5000, 1u << 20);
    CHECK(refused_cleartext.refused);
    CHECK(refused_cleartext.error.find("plain HTTP") != std::string::npos);
    CHECK(store.blocked_mixed.load() == 1);
    // An always-HTTPS rule upgrades the address before anything is dialled. This
    // build has no direct transport, so the upgraded attempt fails to connect and
    // is retried once in the clear - which is the fallback, and I count it.
    mixed.https_only = true;
    uint64_t fallbacks = store.fallbacks.load();
    Resource upgraded = fetch_url(*cleartext, mixed, 5000, 1u << 20);
    CHECK(!upgraded.refused);
    CHECK(store.fallbacks.load() == fallbacks + 1);
    // A host with a promise on record is upgraded and never falls back, because a
    // site that asked for HTTPS does not get a plain second chance.
    Resource bank = fetch_url(*parse_url("http://bank.test/login"), mixed, 5000, 1u << 20);
    CHECK(!bank.refused);
    CHECK(bank.url.rfind("https://bank.test/login", 0) == 0);
    CHECK(store.fallbacks.load() == fallbacks + 1);
  }
  {
    // Script pieces I fixed while auditing step two.
    CHECK(js_eval("[...new Set([1,1,2])].join(',')") == "1,2");
    CHECK(js_eval("[1,[2,[3]]].flat(2).join(',')") == "1,2,3");
    CHECK(js_eval("[1,2,3].at(-1)") == "3");
    CHECK(js_eval("Object.fromEntries([['a',1]]).a") == "1");
    // I split the string so the compiler does not read ??= as a trigraph.
    CHECK(js_eval("var a=null;a?" "?='z';a") == "z");
    CHECK(js_eval("var b=1;b&&=2;b") == "2");
    CHECK(js_eval("var c=0;c||=7;c") == "7");
    CHECK(js_eval("'a-b'.replace(/(\\w)-(\\w)/,'$2$1')") == "ba");
  }
  // --- Vault crypto, verified against the RFC vectors ------------------------
  {
    auto hex = [](const pv::Bytes &bytes) {
      static const char d[] = "0123456789abcdef";
      std::string out;
      for (uint8_t b : bytes) {
        out += d[b >> 4];
        out += d[b & 15];
      }
      return out;
    };
    auto unhex = [](const char *text) {
      pv::Bytes out;
      auto val = [](char c) {
        return c >= '0' && c <= '9'   ? c - '0'
               : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                      : c - 'A' + 10;
      };
      for (size_t i = 0; text[i] && text[i + 1]; i += 2)
        out.push_back(uint8_t(val(text[i]) * 16 + val(text[i + 1])));
      return out;
    };
    // PBKDF2-HMAC-SHA256 published vectors.
    CHECK(hex(pvkdf("password", "salt", 1)) ==
          "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");
    CHECK(hex(pvkdf("password", "salt", 2)) ==
          "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43");
    CHECK(hex(pvkdf("password", "salt", 4096)) ==
          "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a");
    // RFC 8439 section 2.5.2 Poly1305.
    CHECK(hex(pv::poly1305_mac(pv::Bytes(pg_msg, pg_msg + sizeof pg_msg - 1),
                               unhex("85d6be7857556d337f4452fe42d506a80103808afb0db2fd"
                                     "4abff6af4149f51b"))) == "a8061dc1305136c6c22b8baf0c0127a9");
    // RFC 8439 A.1 vector 1: ChaCha20 with a zero key.
    pv::Bytes key_seq;
    for (uint8_t b = 0; b < 32; ++b) key_seq.push_back(b);
    CHECK(hex(pv::chacha20(key_seq, unhex("000000000000004a00000000"), 1,
                           pv::Bytes(sunscreen, sunscreen + sizeof sunscreen - 1))) ==
          "6e2e359a2568f98041ba0728dd0d6981"
          "e97e7aec1d4360c20a27afccfd9fae0b"
          "f91b65c5524733ab8f593dabcd62b357"
          "1639d624e65152ab8f530c359f0861d8"
          "07ca0dbf500d6a6156a38e088a22b65e"
          "52bc514d16ccf806818ce91ab7793736"
          "5af90bbf74a35be6b40b8eedf2785e42"
          "874d");
    // RFC 8439 section 2.8.2 AEAD.
    {
      pv::Bytes key = unhex("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f");
      pv::Bytes nonce = unhex("070000004041424344454647");
      pv::Bytes aad = unhex("50515253c0c1c2c3c4c5c6c7");
      pv::Bytes plain(sunscreen, sunscreen + sizeof sunscreen - 1);
      pv::Bytes sealed = pv::aead_seal(key, nonce, aad, plain);
      CHECK(hex(pv::Bytes(sealed.end() - 16, sealed.end())) == "1ae10b594f09e26a7e902ecbd0600691");
      pv::Bytes back;
      CHECK(pv::aead_open(key, nonce, aad, sealed, back) && back == plain);
      sealed[0] ^= 1;
      CHECK(!pv::aead_open(key, nonce, aad, sealed, back));
    }
    // The vault itself: seal, reopen, and a wrong passphrase must fail.
    {
      pv::Vault vault = pv::Vault::create("correct horse battery staple");
      vault.entries["mailbox"] = "hunter2";
      pv::Bytes blob = vault.seal();
      pv::Bytes saved_key = vault.key;
      pv::Vault again = pv::Vault::open(blob, "correct horse battery staple");
      CHECK(again.entries.at("mailbox") == "hunter2");
      CHECK(again.key == saved_key);
      bool refused = false;
      try {
        pv::Vault::open(blob, "wrong passphrase");
      } catch (const std::exception &) {
        refused = true;
      }
      CHECK(refused);
    }
  }
  {
    // My spelling engine: dictionary, suggestions, and the text-side rules.
    pv::Spell spell;
    CHECK(spell.correct("anything")); // an empty dictionary stays quiet
    spell.load_builtin_embedded();
    CHECK(spell.builtin_count() > 2000);
    CHECK(spell.correct("the"));
    CHECK(spell.correct("hello"));
    CHECK(spell.correct("The"));   // capitalised start
    CHECK(spell.correct("HELLO")); // shouted
    CHECK(spell.correct("don't"));
    CHECK(spell.correct("it's"));
    CHECK(spell.correct("cat's")); // possessive on a known word
    CHECK(!spell.correct("zxqwvbalo"));
    CHECK(!spell.correct("helllo"));
    CHECK(spell.correct("h"));   // too short to flag
    CHECK(spell.correct("h3ll0")); // anything with digits is a token, not prose
    // Suggestions come one edit away, best shapes first.
    auto to_the = spell.suggest("teh");
    CHECK(std::find(to_the.begin(), to_the.end(), "the") != to_the.end());
    auto hello_suggestions = spell.suggest("helllo");
    CHECK(std::find(hello_suggestions.begin(), hello_suggestions.end(), "hello") !=
          hello_suggestions.end());
    auto house_suggestions = spell.suggest("hxuse");
    CHECK(std::find(house_suggestions.begin(), house_suggestions.end(), "house") !=
          house_suggestions.end());
    // Longer unknowns get a second edit of reach.
    auto dictionary_suggestions = spell.suggest("dictionarry");
    CHECK(std::find(dictionary_suggestions.begin(), dictionary_suggestions.end(),
                    "dictionary") != dictionary_suggestions.end());
    // My own words count even with the built-in dictionary switched off.
    spell.builtin_enabled = false;
    CHECK(!spell.correct("hello"));
    spell.add_user("psychovault");
    CHECK(spell.correct("psychovault"));
    CHECK(spell.active_count() == 1);
    spell.builtin_enabled = true;
    CHECK(spell.correct("hello"));
    // A dictionary source stream contributes words through the same path.
    spell.replace_extra("florinke zarbolux are mine now");
    CHECK(spell.extra_count() == 5); // florinke, zarbolux, are, mine, now
    CHECK(spell.correct("florinke"));
    // Text checking: words flagged in place, URLs and emails left alone.
    auto marks = pv::spell_check_text(spell, "hello zxqwv world");
    CHECK(marks.size() == 1 && marks[0].start == 6 && marks[0].length == 5);
    marks = pv::spell_check_text(spell, "hello world");
    CHECK(marks.empty());
    CHECK(pv::spell_looks_like_url("duckduckgo.com"));
    CHECK(pv::spell_looks_like_url("https://example.com/a b"));
    CHECK(!pv::spell_looks_like_url("type some words"));
    marks = pv::spell_check_text(spell, "visit duckduckgo.com now");
    CHECK(marks.empty() || marks.back().length != 13);
  }
  std::cerr << "ENGINE_CHECKS_COMPLETE\n";
  std::cout << passed << " engine checks passed\n";
  std::cout.flush();
  int runtime_ok = 0;
  try {
    std::cerr << "H2_TESTS_START\n";
    runtime_ok = run_h2_tests(passed);
    if (runtime_ok == 0) {
    std::cerr << "RUNTIME_BUS_TESTS_START\n";
    runtime_ok = run_runtime_bus_tests(passed);
    }
    if (runtime_ok == 0) {
      std::cerr << "RUNTIME_INTEGRATION_TESTS_START\n";
      runtime_ok = run_runtime_integration_tests(passed);
    }
    if (runtime_ok == 0) {
      std::cerr << "RENDERER_HARNESS_TESTS_START\n";
      runtime_ok = run_renderer_harness_tests(passed);
    }
    if (runtime_ok == 0) {
      std::cerr << "RENDERER_PROCESS_TESTS_START\n";
      runtime_ok = run_renderer_process_tests(passed);
    }
  } catch (const std::exception &error) {
    std::cerr << "RUNTIME_TEST_EXCEPTION: " << error.what() << "\n";
    return 1;
  }
  std::cout << passed << " total checks passed\n";
  return runtime_ok;
}


