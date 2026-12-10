// PsychoVault original tests for P4/S105: HPACK against the RFC 7541 Appendix C examples (parsed from the RFC
// text), and the HTTP/2 client engine against scripted server frames. The server side of every script is written
// by hand from RFC 9113, independently of the client code under test.
#include "../platform/Psycho_h2.hpp"
#include "../platform/Psycho_message_queue.hpp"
#include "Psycho_hpack_fixtures.hpp"
#include <iostream>
#include <random>

using namespace pv;

#define CHECK(x)                                                                          \
  do {                                                                                    \
    if (!(x)) {                                                                           \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << " " << #x << "\n";           \
      return 1;                                                                           \
    }                                                                                     \
    ++shared;                                                                             \
  } while (0)

namespace {

std::string hex_to_bytes(const char *hex) {
  std::string out;
  for (size_t i = 0; hex[i] && hex[i + 1]; i += 2) out.push_back(char(std::stoi(std::string(hex + i, 2), nullptr, 16)));
  return out;
}

std::string join_headers(const std::vector<H2Header> &h) {
  std::string s;
  for (const auto &f : h) s += f.first + ": " + f.second + "\n";
  return s;
}

std::string frame(uint8_t type, uint8_t flags, uint32_t stream, const std::string &payload) {
  std::string f;
  f.push_back(char(payload.size() >> 16));
  f.push_back(char(payload.size() >> 8));
  f.push_back(char(payload.size()));
  f.push_back(char(type));
  f.push_back(char(flags));
  for (int i = 3; i >= 0; --i) f.push_back(char((stream >> (8 * i)) & 255));
  return f + payload;
}
std::string u32(uint32_t v) {
  std::string s;
  for (int i = 3; i >= 0; --i) s.push_back(char((v >> (8 * i)) & 255));
  return s;
}
std::string setting(uint16_t id, uint32_t value) {
  std::string s;
  s.push_back(char(id >> 8));
  s.push_back(char(id & 255));
  return s + u32(value);
}

struct Frame {
  uint8_t type, flags;
  uint32_t stream;
  std::string payload;
};
// Splits what the client wrote into frames; the 24-byte preface comes first on a fresh connection.
std::vector<Frame> parse(std::string bytes, bool with_preface) {
  std::vector<Frame> out;
  size_t at = 0;
  if (with_preface) at = 24;
  while (at + 9 <= bytes.size()) {
    size_t len = (size_t(uint8_t(bytes[at])) << 16) | (size_t(uint8_t(bytes[at + 1])) << 8) | uint8_t(bytes[at + 2]);
    Frame f;
    f.type = uint8_t(bytes[at + 3]);
    f.flags = uint8_t(bytes[at + 4]);
    f.stream = (uint32_t(uint8_t(bytes[at + 5])) << 24 | uint32_t(uint8_t(bytes[at + 6])) << 16 |
                uint32_t(uint8_t(bytes[at + 7])) << 8 | uint8_t(bytes[at + 8])) & 0x7fffffffu;
    f.payload = bytes.substr(at + 9, len);
    out.push_back(f);
    at += 9 + len;
  }
  return out;
}

bool feed(H2Client &c, const std::string &bytes) {
  return c.receive(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
}

const std::vector<H2Header> kGet = {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/"}};

// A connection that has exchanged SETTINGS.
void open(H2Client &c) {
  c.take_output();
  feed(c, frame(kSettings, 0, 0, ""));
  c.take_output();
}

} // namespace

int run_h2_tests(int &shared) {
  // ---- HPACK integers (RFC 7541 C.1)
  {
    std::string s;
    hpack_encode_integer(10, 5, 0x00, s);
    CHECK(s == std::string(1, char(0x0a)));
    s.clear();
    hpack_encode_integer(1337, 5, 0x00, s);
    CHECK(s == hex_to_bytes("1f9a0a"));
    s.clear();
    hpack_encode_integer(42, 8, 0x00, s);
    CHECK(s == std::string(1, char(42)));
    const std::string enc = hex_to_bytes("1f9a0a");
    const uint8_t *p = reinterpret_cast<const uint8_t *>(enc.data());
    uint32_t v = 0;
    CHECK(hpack_decode_integer(p, p + enc.size(), 5, v) && v == 1337 && p == reinterpret_cast<const uint8_t *>(enc.data()) + 3);
    // Truncated, and an integer that never ends, are errors.
    const std::string cut = hex_to_bytes("1f9a");
    p = reinterpret_cast<const uint8_t *>(cut.data());
    CHECK(!hpack_decode_integer(p, p + cut.size(), 5, v));
    const std::string endless = hex_to_bytes("1fffffffffffffffff7f");
    p = reinterpret_cast<const uint8_t *>(endless.data());
    CHECK(!hpack_decode_integer(p, p + endless.size(), 5, v));
    for (uint32_t value : {0u, 1u, 30u, 31u, 32u, 127u, 128u, 16383u, 16384u, 0xffffffu}) {
      for (int bits = 1; bits <= 8; ++bits) {
        std::string e;
        hpack_encode_integer(value, bits, 0, e);
        const uint8_t *q = reinterpret_cast<const uint8_t *>(e.data());
        uint32_t back = 0;
        CHECK(hpack_decode_integer(q, q + e.size(), bits, back) && back == value);
      }
    }
  }
  // ---- Huffman (Appendix B): the RFC's own example strings, round trips, and the padding rules
  {
    std::string out, err;
    const std::string coded = hex_to_bytes("f1e3c2e5f23a6ba0ab90f4ff");
    CHECK(hpack_huffman_decode(reinterpret_cast<const uint8_t *>(coded.data()), coded.size(), out, err) && out == "www.example.com");
    std::string back;
    hpack_huffman_encode("www.example.com", back);
    CHECK(back == coded);
    out.clear();
    const std::string c2 = hex_to_bytes("a8eb10649cbf");
    CHECK(hpack_huffman_decode(reinterpret_cast<const uint8_t *>(c2.data()), c2.size(), out, err) && out == "no-cache");
    std::string all;
    for (int i = 0; i < 256; ++i) all.push_back(char(i));
    std::string e;
    hpack_huffman_encode(all, e);
    out.clear();
    CHECK(hpack_huffman_decode(reinterpret_cast<const uint8_t *>(e.data()), e.size(), out, err) && out == all);
    std::mt19937 rng(11);
    for (int i = 0; i < 200; ++i) {
      std::string text;
      const int n = int(rng() % 60);
      for (int k = 0; k < n; ++k) text.push_back(char(rng() % 256));
      std::string coded2;
      hpack_huffman_encode(text, coded2);
      out.clear();
      CHECK(hpack_huffman_decode(reinterpret_cast<const uint8_t *>(coded2.data()), coded2.size(), out, err) && out == text);
    }
    // Padding that is not ones, padding of a whole byte, and the EOS symbol are all errors.
    out.clear();
    const std::string bad_pad = hex_to_bytes("f1e3c2e5f23a6ba0ab90f4fe");
    CHECK(!hpack_huffman_decode(reinterpret_cast<const uint8_t *>(bad_pad.data()), bad_pad.size(), out, err));
    const std::string long_pad = coded + "\xff";
    out.clear();
    CHECK(!hpack_huffman_decode(reinterpret_cast<const uint8_t *>(long_pad.data()), long_pad.size(), out, err));
    const std::string eos = hex_to_bytes("ffffffff");
    out.clear();
    CHECK(!hpack_huffman_decode(reinterpret_cast<const uint8_t *>(eos.data()), eos.size(), out, err));
  }
  // ---- HPACK decoding: every example in RFC 7541 Appendix C.2-C.6. Groups 3-6 are sequences that share one
  // decoder, so the dynamic table (indexed, evicted, resized) is exercised across requests and responses.
  {
    HpackDecoder d34(4096), d56(256);
    HpackDecoder *current = nullptr;
    int group = -1;
    int checked = 0;
    for (const auto &v : kHpackVectors) {
      if (v.group != group) {
        group = v.group;
        if (group == 3 || group == 4) { d34 = HpackDecoder(4096); current = &d34; }
        else if (group == 5 || group == 6) { d56 = HpackDecoder(256); current = &d56; }
        else current = nullptr;
      }
      HpackDecoder fresh(4096);
      HpackDecoder &d = current ? *current : fresh;
      const std::string block = hex_to_bytes(v.hex);
      std::vector<H2Header> fields;
      std::string err;
      CHECK(d.decode(reinterpret_cast<const uint8_t *>(block.data()), block.size(), fields, 1 << 20, err));
      CHECK(join_headers(fields) == v.headers);
      if (current) CHECK(int(d.table_size()) == v.table_size);
      ++checked;
    }
    CHECK(checked == 16);
  }
  // ---- HPACK decoding errors
  {
    std::vector<H2Header> f;
    std::string err;
    auto dec = [&](HpackDecoder &d, const std::string &block, size_t limit = 1 << 20) {
      f.clear();
      return d.decode(reinterpret_cast<const uint8_t *>(block.data()), block.size(), f, limit, err);
    };
    HpackDecoder d;
    CHECK(!dec(d, std::string(1, char(0x80))));          // index 0
    CHECK(!dec(d, std::string(1, char(0xff)) + "\x7f"));  // index 62 + 127 with an empty table
    CHECK(!dec(d, hex_to_bytes("400a637573746f6d2d6b6579")));  // ends inside a string
    CHECK(!dec(d, hex_to_bytes("00")));                   // literal, name length missing
    HpackDecoder small(100);
    CHECK(!dec(small, std::string(1, char(0x3f)) + "\xe1\x1f"));  // update to 4096 > the 100 I allowed
    HpackDecoder late;
    CHECK(!dec(late, hex_to_bytes("8220")));              // a size update after a field
    HpackDecoder ok;
    CHECK(dec(ok, hex_to_bytes("2082")) && f.size() == 1);  // update to 0 first, then a field: fine
    // A header list over the limit is refused.
    HpackDecoder lim;
    CHECK(!dec(lim, hex_to_bytes("828684410f7777772e6578616d706c652e636f6d"), 100));
    // A table update to 0 empties the dynamic table; a later reference to it fails.
    HpackDecoder t;
    CHECK(dec(t, hex_to_bytes("400a637573746f6d2d6b65790d637573746f6d2d686561646572")) && t.table_entries() == 1);
    CHECK(dec(t, hex_to_bytes("20")) && t.table_entries() == 0 && t.table_size() == 0);
    CHECK(!dec(t, std::string(1, char(0xbe))));
    // An entry bigger than the whole table empties it and is not added (4.4).
    HpackDecoder tiny(40);
    CHECK(dec(tiny, hex_to_bytes("400a637573746f6d2d6b65790d637573746f6d2d686561646572")) && tiny.table_entries() == 0);
  }
  // ---- HPACK encoder: output decodes back to the same list, sensitive fields are never indexed
  {
    std::vector<H2Header> fields = {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/a?b=c"},
                                    {"user-agent", "PsychoVault/0.1"}, {"accept-encoding", "gzip, deflate, br"},
                                    {"cookie", "a=b; c=d"}, {"authorization", "Basic xyz"}, {"x-empty", ""}, {"x-binary", std::string("\x01\xff\x80", 3)}};
    const std::string block = hpack_encode_block(fields);
    HpackDecoder d;
    std::vector<H2Header> back;
    std::string err;
    CHECK(d.decode(reinterpret_cast<const uint8_t *>(block.data()), block.size(), back, 1 << 20, err));
    CHECK(back == fields);
    CHECK(d.table_entries() == 0);  // nothing was added to the peer's table
    // An exact static match is one byte; :method GET is 0x82.
    CHECK(hpack_encode_block({{":method", "GET"}}) == std::string(1, char(0x82)));
    // "cookie" has a static name (index 32) but is sent never-indexed: 0x1f then 0x11 (32 = 15 + 17).
    const std::string c = hpack_encode_block({{"cookie", "a=b"}});
    CHECK(!c.empty() && (uint8_t(c[0]) & 0xf0) == 0x10);
  }

  // ---- H2Client: connection start
  {
    H2Client c;
    const std::string first = c.take_output();
    CHECK(first.rfind("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n", 0) == 0);
    auto frames = parse(first, true);
    CHECK(frames.size() == 2 && frames[0].type == kSettings && frames[1].type == kWindowUpdate && frames[1].stream == 0);
    CHECK(frames[0].payload.find(setting(2, 0)) != std::string::npos);  // push off
    // The server's first frame must be SETTINGS.
    H2Client bad;
    bad.take_output();
    CHECK(!feed(bad, frame(kPing, 0, 0, std::string(8, 'x'))) && bad.failed() && bad.error().find("SETTINGS") != std::string::npos);
    auto out = parse(bad.take_output(), false);
    CHECK(!out.empty() && out.back().type == kGoAway && out.back().payload.substr(4, 4) == u32(kProtocolError));
    // A SETTINGS acknowledgement is not a SETTINGS frame to answer; a SETTINGS is answered with an ack.
    H2Client c2;
    c2.take_output();
    CHECK(feed(c2, frame(kSettings, 0, 0, setting(3, 10) + setting(5, 32768))));
    auto ack = parse(c2.take_output(), false);
    CHECK(ack.size() == 1 && ack[0].type == kSettings && (ack[0].flags & 1) && ack[0].payload.empty());
    CHECK(c2.peer_max_frame() == 32768 && c2.peer_max_concurrent() == 10 && c2.settings_received());
    CHECK(feed(c2, frame(kSettings, 1, 0, "")) && c2.take_output().empty());
    // Bad settings values.
    H2Client c3;
    c3.take_output();
    CHECK(!feed(c3, frame(kSettings, 0, 0, setting(4, 0x80000000u))) && c3.error_code() == kFlowControlError);
    H2Client c4;
    c4.take_output();
    CHECK(!feed(c4, frame(kSettings, 0, 0, setting(5, 100))) && c4.error_code() == kProtocolError);
    H2Client c5;
    c5.take_output();
    CHECK(!feed(c5, frame(kSettings, 0, 0, setting(2, 2))) && c5.error_code() == kProtocolError);
    H2Client c6;
    c6.take_output();
    CHECK(!feed(c6, frame(kSettings, 0, 0, std::string(5, 'x'))) && c6.error_code() == kFrameSizeError);
    H2Client c7;
    open(c7);
    CHECK(!feed(c7, frame(kSettings, 1, 0, "x")) && c7.error_code() == kFrameSizeError);
  }

  // ---- A request and its response, with a dynamic-table reference on the second response.
  {
    H2Client c;
    open(c);
    std::string err;
    const uint32_t id = c.submit(kGet, "", err);
    CHECK(id == 1);
    auto sent = parse(c.take_output(), false);
    CHECK(sent.size() == 1 && sent[0].type == kHeaders && sent[0].stream == 1 && sent[0].flags == 0x5);  // END_HEADERS|END_STREAM
    HpackDecoder server_view;
    std::vector<H2Header> got;
    CHECK(server_view.decode(reinterpret_cast<const uint8_t *>(sent[0].payload.data()), sent[0].payload.size(), got, 1 << 20, err));
    CHECK(got == kGet);
    // :status 200 (0x88), content-type: text/html added to the table (0x5f, name index 31), cache-control by name.
    CHECK(feed(c, frame(kHeaders, 0x4, 1, std::string("\x88\x5f\x09text/html\x58\x07private"))));
    const H2Response *r = c.response(1);
    CHECK(r && r->status == 200 && r->headers_done && !r->ended && r->headers.size() == 2);
    CHECK(r->headers[0] == H2Header("content-type", "text/html") && r->headers[1] == H2Header("cache-control", "private"));
    CHECK(feed(c, frame(kData, 0, 1, "hello ")) && feed(c, frame(kData, 0x1, 1, "world")));
    r = c.response(1);
    CHECK(r->ended && r->body == "hello world" && r->error.empty());
    c.forget(1);
    // Second request: the server refers to the table entries added earlier (62 = cache-control, 63 = content-type).
    CHECK(c.submit(kGet, "", err) == 3);
    c.take_output();
    CHECK(feed(c, frame(kHeaders, 0x5, 3, std::string("\x88\xbf\xbe", 3))));
    r = c.response(3);
    CHECK(r->ended && r->status == 200 && r->headers.size() == 2);
    CHECK(r->headers[0] == H2Header("content-type", "text/html") && r->headers[1] == H2Header("cache-control", "private"));
  }

  // ---- Header block split across CONTINUATION, padding, priority fields, trailers, interim responses
  {
    H2Client c;
    open(c);
    std::string err;
    c.submit(kGet, "", err);
    c.take_output();
    CHECK(feed(c, frame(kHeaders, 0x0, 1, "\x88")));  // no END_HEADERS: a block is open
    CHECK(c.response(1)->status == 0);
    CHECK(feed(c, frame(kContinuation, 0x4, 1, std::string("\x5f\x09text/html"))));
    CHECK(c.response(1)->status == 200 && c.response(1)->headers.size() == 1);
    // DATA with padding: pad length 3, body "abc", three pad bytes.
    CHECK(feed(c, frame(kData, 0x8, 1, std::string("\x03" "abc" "\0\0\0", 7))));
    CHECK(c.response(1)->body == "abc");
    // Trailers end the stream.
    CHECK(feed(c, frame(kHeaders, 0x5, 1, std::string("\x40\x03xyz\x01v", 7))));
    CHECK(c.response(1)->ended && c.response(1)->trailers.size() == 1 && c.response(1)->trailers[0] == H2Header("xyz", "v"));
    // Priority fields in HEADERS are skipped.
    H2Client p;
    open(p);
    p.submit(kGet, "", err);
    p.take_output();
    CHECK(feed(p, frame(kHeaders, 0x4 | 0x20 | 0x1, 1, std::string("\0\0\0\0\x10", 5) + "\x88")));
    CHECK(p.response(1)->ended && p.response(1)->status == 200);
    // 100 Continue is skipped; the final response is what the caller sees.
    H2Client i;
    open(i);
    i.submit(kGet, "", err);
    i.take_output();
    CHECK(feed(i, frame(kHeaders, 0x4, 1, std::string("\x08\x03" "100", 5))));  // :status 100 (literal, name idx 8)
    CHECK(i.response(1)->status == 0 && !i.response(1)->headers_done && !i.response(1)->ended);
    CHECK(feed(i, frame(kHeaders, 0x4, 1, "\x88")));
    CHECK(i.response(1)->status == 200 && i.response(1)->headers_done);
    // CONTINUATION without a HEADERS before it, and a frame that interrupts a header block.
    H2Client x;
    open(x);
    x.submit(kGet, "", err);
    CHECK(!feed(x, frame(kContinuation, 0x4, 1, "\x88")) && x.error_code() == kProtocolError);
    H2Client y;
    open(y);
    y.submit(kGet, "", err);
    CHECK(feed(y, frame(kHeaders, 0x0, 1, "\x88")));
    CHECK(!feed(y, frame(kPing, 0, 0, std::string(8, 'p'))) && y.error_code() == kProtocolError);
    // A header block over the cap is refused.
    H2Client::Limits tight;
    tight.max_header_block = 100;
    H2Client z(tight);
    z.take_output();
    feed(z, frame(kSettings, 0, 0, ""));
    z.submit(kGet, "", err);
    CHECK(feed(z, frame(kHeaders, 0x0, 1, std::string(60, '\x88'))));
    CHECK(!feed(z, frame(kContinuation, 0x4, 1, std::string(60, '\x88'))) && z.error_code() == kEnhanceYourCalm);
  }

  // ---- Stream-level problems reset the stream; the connection survives
  {
    std::string err;
    auto fresh = [&](H2Client &c) {
      open(c);
      c.submit(kGet, "", err);
      c.take_output();
    };
    {
      H2Client c;
      fresh(c);
      // Uppercase name: literal without indexing, new name "Bad".
      CHECK(feed(c, frame(kHeaders, 0x5, 1, std::string("\x88\x00\x03" "Bad\x01v", 8))));
      CHECK(c.response(1)->ended && c.response(1)->reset && c.response(1)->error.find("uppercase") != std::string::npos);
      auto out = parse(c.take_output(), false);
      CHECK(out.size() == 1 && out[0].type == kRstStream && out[0].payload == u32(kProtocolError));
      CHECK(c.usable() && !c.failed());
    }
    {
      H2Client c;
      fresh(c);
      CHECK(feed(c, frame(kHeaders, 0x5, 1, std::string("\x88\x00\x0a" "connection" "\x05" "close", 2 + 1 + 10 + 1 + 5 - 0))));
      CHECK(c.response(1)->error.find("connection-specific") != std::string::npos && c.usable());
    }
    {
      H2Client c;
      fresh(c);
      CHECK(feed(c, frame(kHeaders, 0x5, 1, "\x82")));  // :method GET where :status belongs
      CHECK(c.response(1)->reset && c.usable());
    }
    {
      H2Client c;
      fresh(c);
      CHECK(feed(c, frame(kHeaders, 0x5, 1, std::string("\x40\x01x\x01y", 5))));  // no :status at all
      CHECK(c.response(1)->error.find(":status") != std::string::npos);
    }
    {
      H2Client c;
      fresh(c);
      CHECK(feed(c, frame(kData, 0, 1, "early")));  // DATA before HEADERS
      CHECK(c.response(1)->reset && c.usable());
    }
    {
      H2Client c;
      fresh(c);
      // content-length 5 but 3 bytes arrive.
      CHECK(feed(c, frame(kHeaders, 0x4, 1, std::string("\x88\x5c\x01" "5", 4))));
      CHECK(feed(c, frame(kData, 0x1, 1, "abc")));
      CHECK(c.response(1)->ended && c.response(1)->error.find("content-length") != std::string::npos);
    }
    {
      H2Client c;
      fresh(c);
      CHECK(feed(c, frame(kHeaders, 0x4, 1, std::string("\x88\x5c\x01" "3", 4))));
      CHECK(feed(c, frame(kData, 0x1, 1, "abc")));
      CHECK(c.response(1)->ended && c.response(1)->error.empty() && c.response(1)->body == "abc");
    }
    {
      H2Client c;
      fresh(c);
      CHECK(feed(c, frame(kRstStream, 0, 1, u32(kRefusedStream))));
      CHECK(c.response(1)->ended && c.response(1)->reset && c.response(1)->reset_code == kRefusedStream &&
            c.response(1)->error.find("REFUSED_STREAM") != std::string::npos && c.usable());
    }
    {
      // A body over the limit is cancelled, not buffered.
      H2Client::Limits small_body;
      small_body.max_body = 10;
      H2Client c(small_body);
      open(c);
      c.submit(kGet, "", err);
      c.take_output();
      CHECK(feed(c, frame(kHeaders, 0x4, 1, "\x88")));
      CHECK(feed(c, frame(kData, 0, 1, std::string(11, 'x'))));
      CHECK(c.response(1)->reset && c.response(1)->error.find("larger") != std::string::npos);
      auto out = parse(c.take_output(), false);
      CHECK(!out.empty() && out.back().type == kRstStream && out.back().payload == u32(kCancel));
    }
  }

  // ---- Connection-level problems fail the connection
  {
    std::string err;
    auto expect_fail = [&](const std::string &bytes, uint32_t code) {
      H2Client c;
      open(c);
      c.submit(kGet, "", err);
      c.take_output();
      const bool ok = feed(c, bytes);
      return !ok && c.failed() && c.error_code() == code && !c.usable();
    };
    CHECK(expect_fail(frame(kPushPromise, 0x4, 1, u32(2) + "\x88"), kProtocolError));
    CHECK(expect_fail(frame(kData, 0, 0, "x"), kProtocolError));
    CHECK(expect_fail(frame(kHeaders, 0x5, 0, "\x88"), kProtocolError));
    CHECK(expect_fail(frame(kHeaders, 0x5, 2, "\x88"), kProtocolError));      // the server opened a stream
    CHECK(expect_fail(frame(kHeaders, 0x5, 5, "\x88"), kProtocolError));      // a stream I never opened
    CHECK(expect_fail(frame(kRstStream, 0, 1, "xyz"), kFrameSizeError));
    CHECK(expect_fail(frame(kRstStream, 0, 0, u32(1)), kProtocolError));
    CHECK(expect_fail(frame(kPing, 0, 1, std::string(8, 'x')), kProtocolError));
    CHECK(expect_fail(frame(kPing, 0, 0, "short"), kFrameSizeError));
    CHECK(expect_fail(frame(kWindowUpdate, 0, 0, u32(0)), kProtocolError));
    CHECK(expect_fail(frame(kWindowUpdate, 0, 0, "ab"), kFrameSizeError));
    CHECK(expect_fail(frame(kWindowUpdate, 0, 0, u32(0x7fffffff)), kFlowControlError));  // 65535 + 2^31-1 overflows
    CHECK(expect_fail(frame(kGoAway, 0, 1, u32(0) + u32(0)), kProtocolError));
    CHECK(expect_fail(frame(kGoAway, 0, 0, "ab"), kFrameSizeError));
    CHECK(expect_fail(frame(kPriority, 0, 1, "ab"), kFrameSizeError));
    CHECK(expect_fail(frame(kData, 0x8, 1, std::string("\x09" "ab", 3)), kProtocolError));  // pad length beyond the frame
    CHECK(expect_fail(frame(kHeaders, 0x4, 1, std::string(1, char(0x80))), kCompressionError));  // index 0
    CHECK(expect_fail(std::string("\x00\x40\x01\x00\x00\x00\x00\x00\x01", 9) + std::string(16385, 'x'), kFrameSizeError));
    // More data than the connection window allows.
    {
      H2Client c;
      open(c);
      std::string e;
      c.submit(kGet, "", e);
      c.take_output();
      feed(c, frame(kHeaders, 0x4, 1, "\x88"));
      bool failed = false;
      for (int k = 0; k < 2000 && !failed; ++k) failed = !feed(c, frame(kData, 0, 1, std::string(16384, 'x')));
      // The window is raised and replenished as data is consumed, so honest data never fails; only a window
      // violation does. 2000 * 16 KiB would exceed the 1 MiB stream limit if I did not replenish, and I do.
      CHECK(!failed || c.error_code() == kFlowControlError || c.error_code() == kEnhanceYourCalm);
    }
    // Unknown frame types are ignored.
    {
      H2Client c;
      open(c);
      CHECK(feed(c, frame(0xfa, 0, 0, "whatever")) && !c.failed());
    }
  }

  // ---- PING is answered with the same bytes; GOAWAY stops new requests and ends later streams
  {
    H2Client c;
    open(c);
    CHECK(feed(c, frame(kPing, 0, 0, "12345678")));
    auto out = parse(c.take_output(), false);
    CHECK(out.size() == 1 && out[0].type == kPing && (out[0].flags & 1) && out[0].payload == "12345678");
    CHECK(feed(c, frame(kPing, 1, 0, "12345678")) && c.take_output().empty());  // an ack is not answered
    std::string err;
    CHECK(c.submit(kGet, "", err) == 1 && c.submit(kGet, "", err) == 3);
    c.take_output();
    CHECK(feed(c, frame(kGoAway, 0, 0, u32(1) + u32(kNoError))));
    CHECK(c.going_away() && !c.usable() && c.goaway_last_stream() == 1);
    CHECK(!c.response(1)->ended);                        // stream 1 was handled
    CHECK(c.response(3)->ended && c.response(3)->reset_code == kRefusedStream);  // stream 3 was not
    CHECK(c.submit(kGet, "", err) == 0 && !err.empty());
  }

  // ---- Request bodies obey the server's flow control and frame size
  {
    H2Client c;
    c.take_output();
    CHECK(feed(c, frame(kSettings, 0, 0, setting(5, 20000))));  // max frame 20000
    c.take_output();
    std::string err, body(100000, 'b');
    std::vector<H2Header> post = {{":method", "POST"}, {":scheme", "https"}, {":authority", "example.test"}, {":path", "/up"}};
    const uint32_t id = c.submit(post, body, err);
    CHECK(id == 1);
    auto first = parse(c.take_output(), false);
    size_t data = 0;
    bool end = false;
    for (const auto &f : first)
      if (f.type == kData) {
        CHECK(f.payload.size() <= 20000);
        data += f.payload.size();
        end = end || (f.flags & 1);
      }
    CHECK(data == 65535 && !end && c.connection_send_window() == 0);  // the default 65535 window, then it waits
    CHECK(first[0].type == kHeaders && first[0].flags == 0x4);       // END_HEADERS only: the body follows
    // The connection window opens by 50000; the stream window is still empty.
    CHECK(feed(c, frame(kWindowUpdate, 0, 0, u32(50000))));
    CHECK(c.take_output().empty());
    CHECK(feed(c, frame(kWindowUpdate, 0, 1, u32(50000))));
    auto second = parse(c.take_output(), false);
    size_t more = 0;
    for (const auto &f : second)
      if (f.type == kData) {
        more += f.payload.size();
        end = end || (f.flags & 1);
      }
    CHECK(data + more == body.size() && end);
    // A larger INITIAL_WINDOW_SIZE later grants the difference to streams already open.
    H2Client d;
    d.take_output();
    feed(d, frame(kSettings, 0, 0, setting(4, 10)));
    d.take_output();
    d.submit(post, std::string(100, 'x'), err);
    size_t sent = 0;
    for (const auto &f : parse(d.take_output(), false))
      if (f.type == kData) sent += f.payload.size();
    CHECK(sent == 10);
    H2Client e;
    e.take_output();
    feed(e, frame(kSettings, 0, 0, setting(4, 10)));
    e.take_output();
    e.submit(post, std::string(100, 'x'), err);
    e.take_output();
    feed(e, frame(kSettings, 0, 0, setting(4, 60)));
    size_t after = 0;
    for (const auto &f : parse(e.take_output(), false))
      if (f.type == kData) after += f.payload.size();
    CHECK(after == 50);
    // A header block bigger than one frame is split with CONTINUATION.
    H2Client f;
    f.take_output();
    feed(f, frame(kSettings, 0, 0, ""));
    f.take_output();
    std::vector<H2Header> big = kGet;
    big.emplace_back("x-big", std::string(40000, 'v'));  // random-looking would not compress; 'v' Huffman-codes well
    for (size_t i = 0; i < 40000; ++i) big.back().second[i] = char('a' + (i * 7919 + i / 13) % 26);
    f.submit(big, "", err);
    auto split = parse(f.take_output(), false);
    CHECK(split.size() >= 2 && split[0].type == kHeaders && !(split[0].flags & 4) && split.back().type == kContinuation && (split.back().flags & 4));
    std::string joined;
    for (const auto &fr : split) joined += fr.payload;
    HpackDecoder dd;
    std::vector<H2Header> back;
    CHECK(dd.decode(reinterpret_cast<const uint8_t *>(joined.data()), joined.size(), back, 1 << 20, err) && back == big);
  }

  // ---- Received DATA is acknowledged with WINDOW_UPDATE so a download is never stalled
  {
    H2Client c;
    open(c);
    std::string err;
    c.submit(kGet, "", err);
    c.take_output();
    feed(c, frame(kHeaders, 0x4, 1, "\x88"));
    size_t updates = 0, conn_updates = 0;
    for (int k = 0; k < 20; ++k) {
      feed(c, frame(kData, 0, 1, std::string(16384, 'd')));
      for (const auto &f : parse(c.take_output(), false))
        if (f.type == kWindowUpdate) { ++updates; if (f.stream == 0) ++conn_updates; }
    }
    CHECK(updates > 0 && conn_updates > 0 && c.response(1)->body.size() == 20 * 16384);
  }

  // ---- Sequential reuse: the same connection carries several requests
  {
    H2Client c;
    open(c);
    std::string err;
    for (int round = 0; round < 5; ++round) {
      const uint32_t id = c.submit(kGet, "", err);
      CHECK(id == uint32_t(1 + 2 * round));
      c.take_output();
      CHECK(feed(c, frame(kHeaders, 0x4, id, "\x88")) && feed(c, frame(kData, 0x1, id, "r" + std::to_string(round))));
      CHECK(c.response(id)->body == "r" + std::to_string(round));
      c.forget(id);
    }
    CHECK(c.usable() && c.active_streams() == 0);
  }

  // ---- The renderer command queue: a flood of pointer moves must not bury a click (found when the app was
  // reported laggy with buttons that did nothing: moves were queued one by one and clicks were refused when full).
  {
    auto msg = [](const char *tag, int n = 0) {
      Json j = Json::make_object();
      j.set("tag", tag);
      j.set("n", double(n));
      return j;
    };
    std::deque<Json> q;
    for (int i = 0; i < 5000; ++i) CHECK(push_coalescing(q, msg("pointermove", i)));
    CHECK(q.size() == 1 && q.back().num("n") == 4999);
    CHECK(push_coalescing(q, msg("pointerdown")) && push_coalescing(q, msg("pointermove", 1)) && push_coalescing(q, msg("pointerup")));
    CHECK(q.size() == 4 && q[0].str("tag") == "pointermove" && q[1].str("tag") == "pointerdown" && q[3].str("tag") == "pointerup");
    // resize and scroll keep only the latest, wherever they sit.
    push_coalescing(q, msg("resize", 1));
    push_coalescing(q, msg("key"));
    push_coalescing(q, msg("resize", 2));
    int resizes = 0;
    for (auto &m : q) if (m.str("tag") == "resize") { ++resizes; CHECK(m.num("n") == 2); }
    CHECK(resizes == 1);
    // A full queue gives up an old move for a click, and refuses only when there is nothing to give up.
    std::deque<Json> full;
    for (int i = 0; i < 8; ++i) push_coalescing(full, msg(i % 2 ? "pointermove" : "key", i), 8);
    CHECK(full.size() == 8 && push_coalescing(full, msg("pointerdown"), 8) && full.back().str("tag") == "pointerdown");
    std::deque<Json> keys;
    for (int i = 0; i < 4; ++i) push_coalescing(keys, msg("key", i), 4);
    CHECK(!push_coalescing(keys, msg("key", 9), 4) && keys.size() == 4);
  }
  return 0;
}
