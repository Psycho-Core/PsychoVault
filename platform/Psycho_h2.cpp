// PsychoVault original source. See Psycho_h2.hpp. Written from RFC 7541 (HPACK) and RFC 9113 (HTTP/2).
#include "Psycho_h2.hpp"
#include "Psycho_hpack_data.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>

namespace pv {
namespace {

const H2Header kStaticTable[61] = {
#include "Psycho_hpack_static.inc"
};

std::string lowered(std::string s) {
  for (char &c : s)
    if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
  return s;
}

// ---- Huffman decoding tree, built once from the RFC 7541 Appendix B code.
struct HuffNode {
  int32_t child[2] = {-1, -1};
  int32_t symbol = -1;
};
const std::vector<HuffNode> &huffman_tree() {
  static const std::vector<HuffNode> tree = [] {
    std::vector<HuffNode> nodes(1);
    for (int sym = 0; sym < 257; ++sym) {
      const auto &entry = hpack_data::kHuffman[sym];
      int at = 0;
      for (int bit = entry.bits - 1; bit >= 0; --bit) {
        int b = int((entry.code >> bit) & 1);
        if (nodes[size_t(at)].child[b] < 0) {
          nodes[size_t(at)].child[b] = int32_t(nodes.size());
          nodes.emplace_back();
        }
        at = nodes[size_t(at)].child[b];
      }
      nodes[size_t(at)].symbol = sym;
    }
    return nodes;
  }();
  return tree;
}

void put_u16(std::string &s, uint32_t v) {
  s.push_back(char((v >> 8) & 255));
  s.push_back(char(v & 255));
}
void put_u32(std::string &s, uint32_t v) {
  for (int i = 3; i >= 0; --i) s.push_back(char((v >> (8 * i)) & 255));
}
uint32_t get_u32(const uint8_t *p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

bool connection_specific(const std::string &name) {
  return name == "connection" || name == "keep-alive" || name == "proxy-connection" ||
         name == "transfer-encoding" || name == "upgrade";
}

} // namespace

// ================= HPACK =================

bool hpack_huffman_decode(const uint8_t *data, size_t size, std::string &out, std::string &error) {
  const auto &tree = huffman_tree();
  int at = 0, pad_bits = 0;
  bool pad_ones = true;
  for (size_t i = 0; i < size; ++i) {
    for (int bit = 7; bit >= 0; --bit) {
      int b = (data[i] >> bit) & 1;
      int next = tree[size_t(at)].child[b];
      if (next < 0) {
        error = "a Huffman string holds a code that does not exist";
        return false;
      }
      at = next;
      ++pad_bits;
      if (!b) pad_ones = false;
      if (tree[size_t(at)].symbol >= 0) {
        if (tree[size_t(at)].symbol == 256) {
          error = "a Huffman string contains the end-of-string symbol";
          return false;
        }
        out.push_back(char(tree[size_t(at)].symbol));
        at = 0;
        pad_bits = 0;
        pad_ones = true;
      }
    }
  }
  // 5.2: the padding is at most 7 bits and is the most significant bits of the EOS code, i.e. all ones.
  if (pad_bits > 7 || !pad_ones) {
    error = "a Huffman string has padding that is not valid";
    return false;
  }
  return true;
}

void hpack_huffman_encode(const std::string &in, std::string &out) {
  uint64_t acc = 0;
  int bits = 0;
  for (unsigned char c : in) {
    const auto &e = hpack_data::kHuffman[c];
    acc = (acc << e.bits) | e.code;
    bits += e.bits;
    while (bits >= 8) {
      out.push_back(char((acc >> (bits - 8)) & 255));
      bits -= 8;
    }
  }
  if (bits > 0) out.push_back(char(((acc << (8 - bits)) | ((1u << (8 - bits)) - 1)) & 255));
}

void hpack_encode_integer(uint32_t value, int prefix_bits, uint8_t first_byte_flags, std::string &out) {
  const uint32_t max_prefix = (1u << prefix_bits) - 1;
  if (value < max_prefix) {
    out.push_back(char(first_byte_flags | value));
    return;
  }
  out.push_back(char(first_byte_flags | max_prefix));
  value -= max_prefix;
  while (value >= 128) {
    out.push_back(char((value % 128) + 128));
    value /= 128;
  }
  out.push_back(char(value));
}

bool hpack_decode_integer(const uint8_t *&p, const uint8_t *end, int prefix_bits, uint32_t &value) {
  if (p >= end) return false;
  const uint32_t max_prefix = (1u << prefix_bits) - 1;
  uint64_t v = *p++ & max_prefix;
  if (v < max_prefix) {
    value = uint32_t(v);
    return true;
  }
  int shift = 0;
  for (;;) {
    if (p >= end || shift > 28) return false;  // truncated, or more than 5 continuation bytes
    uint8_t b = *p++;
    v += uint64_t(b & 127) << shift;
    shift += 7;
    if (v > 0xffffffffull) return false;
    if (!(b & 128)) break;
  }
  value = uint32_t(v);
  return true;
}

bool HpackDecoder::lookup(uint32_t index, H2Header &out) const {
  if (index == 0) return false;
  if (index <= 61) {
    out = kStaticTable[index - 1];
    return true;
  }
  const size_t dyn = index - 62;
  if (dyn >= table_.size()) return false;
  out = table_[dyn];
  return true;
}

void HpackDecoder::evict_to(size_t limit) {
  while (size_ > limit && !table_.empty()) {
    size_ -= table_.back().first.size() + table_.back().second.size() + 32;
    table_.pop_back();
  }
}

void HpackDecoder::add(const H2Header &field) {
  const size_t entry = field.first.size() + field.second.size() + 32;
  if (entry > max_) {  // 4.4: an entry larger than the table empties it and is not added
    table_.clear();
    size_ = 0;
    return;
  }
  evict_to(max_ - entry);
  table_.insert(table_.begin(), field);
  size_ += entry;
}

namespace {
bool read_string(const uint8_t *&p, const uint8_t *end, std::string &out, size_t limit, std::string &error) {
  if (p >= end) {
    error = "a header block ends inside a string";
    return false;
  }
  const bool huffman = (*p & 0x80) != 0;
  uint32_t length = 0;
  if (!hpack_decode_integer(p, end, 7, length)) {
    error = "a header block has a bad string length";
    return false;
  }
  if (length > limit || size_t(end - p) < length) {
    error = length > limit ? "a header string is longer than I allow" : "a header block ends inside a string";
    return false;
  }
  out.clear();
  if (huffman) {
    if (!hpack_huffman_decode(p, length, out, error)) return false;
  } else {
    out.assign(reinterpret_cast<const char *>(p), length);
  }
  p += length;
  return true;
}
} // namespace

bool HpackDecoder::decode(const uint8_t *data, size_t size, std::vector<H2Header> &out, size_t max_list_bytes,
                          std::string &error) {
  const uint8_t *p = data, *end = data + size;
  size_t list_bytes = 0;
  bool fields_started = false;
  while (p < end) {
    const uint8_t first = *p;
    H2Header field;
    bool emit = true;
    if (first & 0x80) {  // 6.1 indexed
      uint32_t index;
      if (!hpack_decode_integer(p, end, 7, index) || !lookup(index, field)) {
        error = "a header block names a table entry that does not exist";
        return false;
      }
      fields_started = true;
    } else if ((first & 0xe0) == 0x20) {  // 6.3 dynamic table size update
      uint32_t new_size;
      if (!hpack_decode_integer(p, end, 5, new_size)) {
        error = "a header block has a bad table size update";
        return false;
      }
      if (fields_started) {
        error = "a table size update came after a header field";
        return false;
      }
      if (new_size > limit_) {
        error = "a table size update is larger than I allowed";
        return false;
      }
      max_ = new_size;
      evict_to(max_);
      emit = false;
    } else {  // 6.2 literal: 01 incremental, 0000 without indexing, 0001 never indexed
      const bool incremental = (first & 0xc0) == 0x40;
      uint32_t name_index;
      if (!hpack_decode_integer(p, end, incremental ? 6 : 4, name_index)) {
        error = "a header block has a bad name index";
        return false;
      }
      if (name_index == 0) {
        if (!read_string(p, end, field.first, max_list_bytes, error)) return false;
      } else {
        H2Header named;
        if (!lookup(name_index, named)) {
          error = "a header block names a table entry that does not exist";
          return false;
        }
        field.first = named.first;
      }
      if (!read_string(p, end, field.second, max_list_bytes, error)) return false;
      if (incremental) add(field);
      fields_started = true;
    }
    if (emit) {
      list_bytes += field.first.size() + field.second.size() + 32;
      if (list_bytes > max_list_bytes) {
        error = "the header list is larger than I allow";
        return false;
      }
      out.push_back(std::move(field));
    }
  }
  return true;
}

std::string hpack_encode_block(const std::vector<H2Header> &fields) {
  std::string out;
  for (const auto &field : fields) {
    // An exact match in the static table is one byte.
    size_t exact = 0, name_only = 0;
    for (size_t i = 0; i < 61; ++i) {
      if (kStaticTable[i].first != field.first) continue;
      if (!name_only) name_only = i + 1;
      if (kStaticTable[i].second == field.second && !field.second.empty()) {
        exact = i + 1;
        break;
      }
    }
    const bool sensitive = field.first == "cookie" || field.first == "authorization" ||
                           field.first == "proxy-authorization" || field.first == "set-cookie";
    if (exact && !sensitive) {
      hpack_encode_integer(uint32_t(exact), 7, 0x80, out);
      continue;
    }
    const uint8_t flags = sensitive ? 0x10 : 0x00;  // never indexed / without indexing
    hpack_encode_integer(uint32_t(name_only), 4, flags, out);
    auto string_literal = [&out](const std::string &text) {
      std::string coded;
      hpack_huffman_encode(text, coded);
      if (coded.size() < text.size()) {
        hpack_encode_integer(uint32_t(coded.size()), 7, 0x80, out);
        out += coded;
      } else {
        hpack_encode_integer(uint32_t(text.size()), 7, 0x00, out);
        out += text;
      }
    };
    if (!name_only) string_literal(field.first);
    string_literal(field.second);
  }
  return out;
}

// ================= HTTP/2 =================

const char *h2_error_name(uint32_t code) {
  static const char *const names[] = {"NO_ERROR", "PROTOCOL_ERROR", "INTERNAL_ERROR", "FLOW_CONTROL_ERROR",
                                      "SETTINGS_TIMEOUT", "STREAM_CLOSED", "FRAME_SIZE_ERROR", "REFUSED_STREAM",
                                      "CANCEL", "COMPRESSION_ERROR", "CONNECT_ERROR", "ENHANCE_YOUR_CALM",
                                      "INADEQUATE_SECURITY", "HTTP_1_1_REQUIRED"};
  return code < 14 ? names[code] : "an unknown error";
}

H2Client::H2Client(Limits limits) : limits_(limits) {
  out_ = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
  std::string settings;
  put_u16(settings, 2);  // ENABLE_PUSH = 0: I never accept pushed streams
  put_u32(settings, 0);
  put_u16(settings, 4);  // INITIAL_WINDOW_SIZE
  put_u32(settings, limits_.initial_window);
  put_u16(settings, 6);  // MAX_HEADER_LIST_SIZE
  put_u32(settings, uint32_t(limits_.max_header_list));
  queue_frame(kSettings, 0, 0, settings);
  if (limits_.connection_window > 65535) {
    window_update(0, limits_.connection_window - 65535);
    conn_recv_ += limits_.connection_window - 65535;
  }
}

void H2Client::queue_frame(uint8_t type, uint8_t flags, uint32_t stream, const std::string &payload) {
  out_.push_back(char((payload.size() >> 16) & 255));
  out_.push_back(char((payload.size() >> 8) & 255));
  out_.push_back(char(payload.size() & 255));
  out_.push_back(char(type));
  out_.push_back(char(flags));
  put_u32(out_, stream & 0x7fffffffu);
  out_ += payload;
}

void H2Client::window_update(uint32_t id, uint32_t increment) {
  std::string payload;
  put_u32(payload, increment);
  queue_frame(kWindowUpdate, 0, id, payload);
}

std::string H2Client::take_output() {
  std::string result;
  result.swap(out_);
  return result;
}

void H2Client::connection_error(uint32_t code, const std::string &why) {
  if (failed_) return;
  failed_ = true;
  error_code_ = code;
  error_ = why + " (" + h2_error_name(code) + ")";
  std::string payload;
  put_u32(payload, 0);  // the last stream id I processed: a server opens none
  put_u32(payload, code);
  queue_frame(kGoAway, 0, 0, payload);
  for (auto &entry : streams_)
    if (!entry.second.response.ended) {
      entry.second.response.ended = true;
      entry.second.response.error = error_;
    }
}

void H2Client::stream_error(uint32_t id, uint32_t code, const std::string &why) {
  std::string payload;
  put_u32(payload, code);
  queue_frame(kRstStream, 0, id, payload);
  auto it = streams_.find(id);
  if (it == streams_.end()) return;
  it->second.response.reset = true;
  it->second.response.reset_code = code;
  it->second.response.ended = true;
  it->second.local_closed = true;
  if (it->second.response.error.empty()) it->second.response.error = why + " (" + h2_error_name(code) + ")";
}

size_t H2Client::active_streams() const {
  size_t n = 0;
  for (const auto &entry : streams_)
    if (!entry.second.response.ended) ++n;
  return n;
}

const H2Response *H2Client::response(uint32_t stream) const {
  auto it = streams_.find(stream);
  return it == streams_.end() ? nullptr : &it->second.response;
}

void H2Client::send_body(uint32_t id, StreamState &s) {
  while (s.sent < s.pending_body.size()) {
    int64_t room = (std::min)(conn_send_, s.send_window);
    if (room <= 0) return;
    size_t chunk = (std::min)({size_t(room), size_t(peer_max_frame_), s.pending_body.size() - s.sent});
    const bool last = s.sent + chunk == s.pending_body.size();
    queue_frame(kData, last ? 0x1 : 0x0, id, s.pending_body.substr(s.sent, chunk));
    s.sent += chunk;
    conn_send_ -= int64_t(chunk);
    s.send_window -= int64_t(chunk);
    if (last) {
      s.body_done = true;
      s.local_closed = true;
      s.pending_body.clear();
      s.sent = 0;
    }
  }
}

void H2Client::pump() {
  for (auto &entry : streams_)
    if (!entry.second.body_done && !entry.second.response.ended) send_body(entry.first, entry.second);
}

uint32_t H2Client::submit(const std::vector<H2Header> &fields, const std::string &body, std::string &error) {
  if (failed_) {
    error = this->error_;
    return 0;
  }
  if (goaway_received_) {
    error = "the server is shutting this connection down";
    return 0;
  }
  if (active_streams() >= peer_max_concurrent_) {
    error = "the server allows no more requests at once on this connection";
    return 0;
  }
  if (next_stream_ >= 0x7fffffffu - 2) {
    error = "this connection has used all its stream numbers";
    return 0;
  }
  const uint32_t id = next_stream_;
  next_stream_ += 2;
  StreamState s;
  s.send_window = peer_initial_window_;
  s.recv_window = limits_.initial_window;
  for (const auto &f : fields)
    if (f.first == ":method" && f.second == "HEAD") s.head_request = true;
  s.pending_body = body;
  s.body_done = body.empty();
  s.local_closed = body.empty();
  StreamState &stored = streams_.emplace(id, std::move(s)).first->second;
  const std::string block = hpack_encode_block(fields);
  size_t at = 0;
  bool first = true;
  do {
    const size_t chunk = (std::min)(size_t(peer_max_frame_), block.size() - at);
    const bool end_headers = at + chunk == block.size();
    if (first) {
      uint8_t flags = end_headers ? 0x4 : 0;
      if (body.empty()) flags |= 0x1;
      queue_frame(kHeaders, flags, id, block.substr(at, chunk));
    } else {
      queue_frame(kContinuation, end_headers ? 0x4 : 0, id, block.substr(at, chunk));
    }
    first = false;
    at += chunk;
  } while (at < block.size());
  last_client_stream_ = id;
  if (!body.empty()) send_body(id, stored);
  return id;
}

bool H2Client::receive(const uint8_t *data, size_t size) {
  if (failed_) return false;
  in_.append(reinterpret_cast<const char *>(data), size);
  size_t at = 0;
  while (!failed_) {
    if (in_.size() - at < 9) break;
    const uint8_t *h = reinterpret_cast<const uint8_t *>(in_.data()) + at;
    const size_t length = (size_t(h[0]) << 16) | (size_t(h[1]) << 8) | h[2];
    const uint8_t type = h[3], flags = h[4];
    const uint32_t stream = get_u32(h + 5) & 0x7fffffffu;
    if (length > 16384) {
      connection_error(kFrameSizeError, "the server sent a frame larger than I allow");
      break;
    }
    if (in_.size() - at < 9 + length) break;
    const uint8_t *payload = h + 9;
    if (!settings_seen_ && (type != kSettings || (flags & 1))) {
      connection_error(kProtocolError, "the server's first frame was not SETTINGS");
      break;
    }
    if (block_stream_ != 0 && (type != kContinuation || stream != block_stream_)) {
      connection_error(kProtocolError, "a header block was interrupted by another frame");
      break;
    }
    if (!handle_frame(type, flags, stream, payload, length)) break;
    at += 9 + length;
  }
  in_.erase(0, at);
  return !failed_;
}

bool H2Client::handle_settings(uint8_t flags, const uint8_t *p, size_t n) {
  if (flags & 1) {
    if (n != 0) {
      connection_error(kFrameSizeError, "a SETTINGS acknowledgement has a body");
      return false;
    }
    return true;
  }
  if (n % 6 != 0) {
    connection_error(kFrameSizeError, "a SETTINGS frame has a bad length");
    return false;
  }
  for (size_t i = 0; i < n; i += 6) {
    const uint32_t id = (uint32_t(p[i]) << 8) | p[i + 1];
    const uint32_t value = get_u32(p + i + 2);
    switch (id) {
    case 2:
      if (value > 1) {
        connection_error(kProtocolError, "SETTINGS_ENABLE_PUSH is not 0 or 1");
        return false;
      }
      break;
    case 3: peer_max_concurrent_ = value; break;
    case 4: {
      if (value > 0x7fffffffu) {
        connection_error(kFlowControlError, "SETTINGS_INITIAL_WINDOW_SIZE is too large");
        return false;
      }
      const int64_t delta = int64_t(value) - int64_t(peer_initial_window_);
      for (auto &entry : streams_) {
        entry.second.send_window += delta;
        if (entry.second.send_window > 0x7fffffffll) {
          connection_error(kFlowControlError, "a stream window grew past its limit");
          return false;
        }
      }
      peer_initial_window_ = value;
      break;
    }
    case 5:
      if (value < 16384 || value > 16777215) {
        connection_error(kProtocolError, "SETTINGS_MAX_FRAME_SIZE is out of range");
        return false;
      }
      peer_max_frame_ = value;
      break;
    default: break;  // 1 (table size: my encoder keeps no table), 6, and unknown settings
    }
  }
  settings_seen_ = true;
  queue_frame(kSettings, 1, 0, std::string());
  pump();
  return true;
}

bool H2Client::handle_headers_block(uint32_t id, bool end_stream) {
  std::vector<H2Header> fields;
  std::string why;
  // The block is always decoded, even for a stream I no longer track: the table is shared by all streams.
  if (!hpack_.decode(reinterpret_cast<const uint8_t *>(block_.data()), block_.size(), fields,
                     limits_.max_header_list, why)) {
    connection_error(kCompressionError, why);
    return false;
  }
  block_.clear();
  auto it = streams_.find(id);
  if (it == streams_.end()) return true;
  StreamState &s = it->second;
  if (s.response.ended) return true;
  bool malformed = false;
  std::string reason;
  bool seen_regular = false;
  int status = -1;
  int64_t content_length = -1;
  for (const auto &f : fields) {
    const bool pseudo = !f.first.empty() && f.first[0] == ':';
    for (unsigned char c : f.first)
      if (c >= 'A' && c <= 'Z') {
        malformed = true;
        reason = "a header name has uppercase letters";
      }
    if (f.first.empty()) {
      malformed = true;
      reason = "a header name is empty";
    }
    if (connection_specific(f.first)) {
      malformed = true;
      reason = "the response has a connection-specific header";
    }
    if (pseudo) {
      if (seen_regular || f.first != ":status" || status >= 0 || s.saw_headers) {
        malformed = true;
        reason = "the response has a pseudo-header that is not allowed here";
      } else {
        const std::string &v = f.second;
        if (v.size() != 3 || !isdigit((unsigned char)v[0]) || !isdigit((unsigned char)v[1]) ||
            !isdigit((unsigned char)v[2])) {
          malformed = true;
          reason = "the :status is not three digits";
        } else {
          status = (v[0] - '0') * 100 + (v[1] - '0') * 10 + (v[2] - '0');
        }
      }
    } else {
      seen_regular = true;
      if (f.first == "content-length" && !s.saw_headers) {
        char *tail = nullptr;
        const long long v = std::strtoll(f.second.c_str(), &tail, 10);
        if (f.second.empty() || *tail || v < 0 || (content_length >= 0 && content_length != v)) {
          malformed = true;
          reason = "the content-length is not valid";
        } else {
          content_length = v;
        }
      }
    }
  }
  if (!malformed && s.saw_headers) {
    // Trailers: no :status, and the block must end the stream.
    if (!end_stream) {
      malformed = true;
      reason = "trailers did not end the stream";
    } else {
      s.response.trailers = std::move(fields);
    }
  } else if (!malformed) {
    if (status < 0) {
      malformed = true;
      reason = "the response has no :status";
    } else if (status == 101) {
      malformed = true;
      reason = "HTTP/2 has no 101 response";
    } else if (status < 200) {
      if (end_stream) {
        malformed = true;
        reason = "an interim response ended the stream";
      } else {
        return true;  // informational: wait for the final response
      }
    } else {
      s.saw_headers = true;
      s.response.status = status;
      s.response.headers_done = true;
      s.content_length = content_length;
      for (auto &f : fields)
        if (f.first[0] != ':') s.response.headers.push_back(std::move(f));
    }
  }
  if (malformed) {
    stream_error(id, kProtocolError, reason);
    return true;
  }
  if (end_stream) {
    s.response.ended = true;
    if (s.content_length >= 0 && !s.head_request && s.response.status != 204 && s.response.status != 304 &&
        int64_t(s.response.body.size()) != s.content_length) {
      s.response.error = "the body length does not match the content-length";
    }
  }
  return true;
}

bool H2Client::handle_data(uint8_t flags, uint32_t id, const uint8_t *p, size_t n) {
  size_t pad = 0;
  const uint8_t *body = p;
  size_t body_len = n;
  if (flags & 0x8) {
    if (n < 1 || p[0] >= n) {
      connection_error(kProtocolError, "a DATA frame has bad padding");
      return false;
    }
    pad = p[0];
    body = p + 1;
    body_len = n - 1 - pad;
  }
  conn_recv_ -= int64_t(n);
  if (conn_recv_ < 0) {
    connection_error(kFlowControlError, "the server sent more data than the connection window allows");
    return false;
  }
  conn_recv_consumed_ += int64_t(n);
  auto it = streams_.find(id);
  if (id >= next_stream_ && (id & 1)) {
    connection_error(kProtocolError, "DATA arrived on a stream I never opened");
    return false;
  }
  if (it != streams_.end() && !it->second.response.ended) {
    StreamState &s = it->second;
    s.recv_window -= int64_t(n);
    if (s.recv_window < 0) {
      connection_error(kFlowControlError, "the server sent more data than the stream window allows");
      return false;
    }
    if (!s.saw_headers) {
      stream_error(id, kProtocolError, "DATA arrived before the response headers");
    } else if (s.response.body.size() + body_len > limits_.max_body) {
      stream_error(id, kCancel, "the response is larger than I will hold");
    } else {
      s.response.body.append(reinterpret_cast<const char *>(body), body_len);
      s.data_seen += int64_t(body_len);
      s.recv_consumed += int64_t(n);
      if (flags & 0x1) {
        s.response.ended = true;
        if (s.content_length >= 0 && !s.head_request && s.response.status != 204 && s.response.status != 304 &&
            int64_t(s.response.body.size()) != s.content_length)
          s.response.error = "the body length does not match the content-length";
      } else if (s.recv_consumed >= 32768) {
        window_update(id, uint32_t(s.recv_consumed));
        s.recv_window += s.recv_consumed;
        s.recv_consumed = 0;
      }
    }
  }
  if (conn_recv_consumed_ >= 32768) {
    window_update(0, uint32_t(conn_recv_consumed_));
    conn_recv_ += conn_recv_consumed_;
    conn_recv_consumed_ = 0;
  }
  return true;
}

bool H2Client::handle_frame(uint8_t type, uint8_t flags, uint32_t id, const uint8_t *p, size_t n) {
  switch (type) {
  case kData:
    if (id == 0) {
      connection_error(kProtocolError, "a DATA frame names stream 0");
      return false;
    }
    return handle_data(flags, id, p, n);
  case kHeaders: {
    if (id == 0 || !(id & 1)) {
      connection_error(kProtocolError, id == 0 ? "a HEADERS frame names stream 0" : "the server opened a stream");
      return false;
    }
    if (id >= next_stream_) {
      connection_error(kProtocolError, "HEADERS arrived on a stream I never opened");
      return false;
    }
    size_t skip = 0, pad = 0;
    if (flags & 0x8) {
      if (n < 1) {
        connection_error(kProtocolError, "a HEADERS frame has bad padding");
        return false;
      }
      pad = p[0];
      skip = 1;
    }
    if (flags & 0x20) skip += 5;
    if (skip + pad > n) {
      connection_error(kProtocolError, "a HEADERS frame has bad padding");
      return false;
    }
    block_.assign(reinterpret_cast<const char *>(p) + skip, n - skip - pad);
    block_stream_ = id;
    block_end_stream_ = (flags & 0x1) != 0;
    if (flags & 0x4) {
      block_stream_ = 0;
      return handle_headers_block(id, block_end_stream_);
    }
    return true;
  }
  case kContinuation: {
    if (block_stream_ == 0 || id != block_stream_) {
      connection_error(kProtocolError, "a CONTINUATION frame has nothing to continue");
      return false;
    }
    if (block_.size() + n > limits_.max_header_block) {
      connection_error(kEnhanceYourCalm, "a header block is larger than I allow");
      return false;
    }
    block_.append(reinterpret_cast<const char *>(p), n);
    if (flags & 0x4) {
      block_stream_ = 0;
      return handle_headers_block(id, block_end_stream_);
    }
    return true;
  }
  case kPriority:
    if (id == 0) {
      connection_error(kProtocolError, "a PRIORITY frame names stream 0");
      return false;
    }
    if (n != 5) {
      connection_error(kFrameSizeError, "a PRIORITY frame has a bad length");
      return false;
    }
    return true;
  case kRstStream: {
    if (id == 0) {
      connection_error(kProtocolError, "a RST_STREAM frame names stream 0");
      return false;
    }
    if (n != 4) {
      connection_error(kFrameSizeError, "a RST_STREAM frame has a bad length");
      return false;
    }
    if ((id & 1) && id >= next_stream_) {
      connection_error(kProtocolError, "RST_STREAM arrived on a stream I never opened");
      return false;
    }
    auto it = streams_.find(id);
    if (it != streams_.end() && !it->second.response.ended) {
      const uint32_t code = get_u32(p);
      it->second.response.reset = true;
      it->second.response.reset_code = code;
      it->second.response.ended = true;
      it->second.response.error = std::string("the server reset the stream (") + h2_error_name(code) + ")";
    }
    return true;
  }
  case kSettings:
    if (id != 0) {
      connection_error(kProtocolError, "a SETTINGS frame names a stream");
      return false;
    }
    return handle_settings(flags, p, n);
  case kPushPromise:
    connection_error(kProtocolError, "the server pushed a stream although I turned push off");
    return false;
  case kPing:
    if (id != 0) {
      connection_error(kProtocolError, "a PING frame names a stream");
      return false;
    }
    if (n != 8) {
      connection_error(kFrameSizeError, "a PING frame has a bad length");
      return false;
    }
    if (!(flags & 1)) queue_frame(kPing, 1, 0, std::string(reinterpret_cast<const char *>(p), 8));
    return true;
  case kGoAway: {
    if (id != 0) {
      connection_error(kProtocolError, "a GOAWAY frame names a stream");
      return false;
    }
    if (n < 8) {
      connection_error(kFrameSizeError, "a GOAWAY frame has a bad length");
      return false;
    }
    goaway_received_ = true;
    goaway_last_ = get_u32(p) & 0x7fffffffu;
    const uint32_t code = get_u32(p + 4);
    for (auto &entry : streams_)
      if (entry.first > goaway_last_ && !entry.second.response.ended) {
        entry.second.response.ended = true;
        entry.second.response.reset = true;
        entry.second.response.reset_code = kRefusedStream;
        entry.second.response.error = std::string("the server closed the connection before it handled this request (") +
                                      h2_error_name(code) + ")";
      }
    return true;
  }
  case kWindowUpdate: {
    if (n != 4) {
      connection_error(kFrameSizeError, "a WINDOW_UPDATE frame has a bad length");
      return false;
    }
    const uint32_t inc = get_u32(p) & 0x7fffffffu;
    if (id == 0) {
      if (inc == 0) {
        connection_error(kProtocolError, "a WINDOW_UPDATE adds nothing");
        return false;
      }
      conn_send_ += inc;
      if (conn_send_ > 0x7fffffffll) {
        connection_error(kFlowControlError, "the connection window grew past its limit");
        return false;
      }
      pump();
      return true;
    }
    if ((id & 1) && id >= next_stream_) {
      connection_error(kProtocolError, "WINDOW_UPDATE arrived on a stream I never opened");
      return false;
    }
    auto it = streams_.find(id);
    if (inc == 0) {
      stream_error(id, kProtocolError, "a WINDOW_UPDATE adds nothing");
      return true;
    }
    if (it != streams_.end() && !it->second.response.ended) {
      it->second.send_window += inc;
      if (it->second.send_window > 0x7fffffffll) {
        stream_error(id, kFlowControlError, "the stream window grew past its limit");
        return true;
      }
      if (!it->second.body_done) send_body(id, it->second);
    }
    return true;
  }
  default:
    return true;  // unknown frame types are ignored (4.1)
  }
}

// ================= exchange over a stream =================

bool h2_exchange(Stream &stream, const HttpRequest &request, bool https, HttpResponse &response,
                 std::string &error) {
  auto client = std::static_pointer_cast<H2Client>(stream.app_state);
  if (!client) {
    client = std::make_shared<H2Client>();
    stream.app_state = client;
  }
  if (!client->usable()) {
    error = client->failed() ? client->error() : "the HTTP/2 connection can carry no more requests";
    return false;
  }
  client->set_max_body(request.max_bytes);
  const int default_port = https ? 443 : 80;
  std::string authority = request.host;
  if (request.port > 0 && request.port != default_port) authority += ":" + std::to_string(request.port);
  std::vector<H2Header> fields;
  fields.emplace_back(":method", request.method);
  fields.emplace_back(":scheme", https ? "https" : "http");
  fields.emplace_back(":authority", authority);
  fields.emplace_back(":path", request.path);
  for (const auto &h : request.headers) {
    const std::string name = lowered(h.first);
    if (name == "host" || name == "content-length" || name == "te" || connection_specific(name)) continue;
    fields.emplace_back(name, h.second);
  }
  if (!request.body.empty() || request.method == "POST" || request.method == "PUT")
    fields.emplace_back("content-length", std::to_string(request.body.size()));
  const uint32_t id = client->submit(fields, request.body, error);
  if (id == 0) return false;
  auto flush = [&]() {
    std::string out = client->take_output();
    return out.empty() || stream.write_all(reinterpret_cast<const uint8_t *>(out.data()), out.size(), error);
  };
  if (!flush()) return false;
  uint8_t buffer[16384];
  for (;;) {
    const H2Response *r = client->response(id);
    if (r && r->ended) break;
    size_t got = 0;
    if (!stream.read_some(buffer, sizeof buffer, got, error)) {
      if (error.empty()) error = "the server closed the connection before it finished the response";
      return false;
    }
    if (got == 0) {
      error = "the server closed the connection before it finished the response";
      return false;
    }
    client->receive(buffer, got);
    if (!flush()) return false;
  }
  const H2Response *r = client->response(id);
  if (!r->error.empty()) {
    error = r->error;
    client->forget(id);
    return false;
  }
  response.status = r->status;
  response.reason.clear();
  response.headers = r->headers;
  response.body = r->body;
  response.bytes.assign(response.body.begin(), response.body.end());
  response.chunked = false;
  response.minor_version = 1;
  response.protocol = "h2";
  response.reusable = client->usable();
  client->forget(id);
  return true;
}

} // namespace pv
