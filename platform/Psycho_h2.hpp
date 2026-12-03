// PsychoVault original source. P4/S105: HTTP/2 (RFC 9113) with HPACK (RFC 7541), written from the RFCs.
// The protocol engine (H2Client) is pure: bytes in, bytes out, no sockets, so every rule can be tested with
// scripted frames. h2_exchange() then drives it over a Stream. The client only ever sends one request at a time
// on a connection it keeps for the next one; multiplexing several requests is a later step, and the engine
// already tracks per-stream state and flow control so it can be added without changing the wire code.
#pragma once
#include "Psycho_transport.hpp"
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace pv {

using H2Header = std::pair<std::string, std::string>;

// ---- HPACK (RFC 7541)
bool hpack_huffman_decode(const uint8_t *data, size_t size, std::string &out, std::string &error);
void hpack_huffman_encode(const std::string &in, std::string &out);
// Prefix-integer coding (5.1). decode returns false on a truncated or absurdly large value.
void hpack_encode_integer(uint32_t value, int prefix_bits, uint8_t first_byte_flags, std::string &out);
bool hpack_decode_integer(const uint8_t *&p, const uint8_t *end, int prefix_bits, uint32_t &value);

class HpackDecoder {
public:
  explicit HpackDecoder(size_t max_table_size = 4096) : limit_(max_table_size), max_(max_table_size) {}
  // A header block already joined from HEADERS and CONTINUATION. `max_list_bytes` bounds the decoded list
  // (sum of name + value + 32 per field, as RFC 9113 6.5.2 counts it).
  bool decode(const uint8_t *data, size_t size, std::vector<H2Header> &out, size_t max_list_bytes,
              std::string &error);
  size_t table_size() const { return size_; }
  size_t table_entries() const { return table_.size(); }
  const H2Header &dynamic_entry(size_t index_from_one) const { return table_[index_from_one - 1]; }

private:
  bool lookup(uint32_t index, H2Header &out) const;
  void add(const H2Header &field);
  void evict_to(size_t limit);
  std::vector<H2Header> table_;  // newest first
  size_t size_ = 0;
  size_t limit_;  // the SETTINGS_HEADER_TABLE_SIZE I advertised: updates may not exceed it
  size_t max_;    // the current maximum set by the peer's size updates
};

// A request header list. Fields that are present in the static table are sent as indexed fields; the rest are
// sent as literals that are NOT added to the peer's dynamic table, so the encoder needs no state. Cookie and
// authorization fields are sent never-indexed, as 7.1.3 advises.
std::string hpack_encode_block(const std::vector<H2Header> &fields);

// ---- Frames (RFC 9113 4)
enum H2FrameType : uint8_t {
  kData = 0, kHeaders = 1, kPriority = 2, kRstStream = 3, kSettings = 4, kPushPromise = 5,
  kPing = 6, kGoAway = 7, kWindowUpdate = 8, kContinuation = 9
};
enum H2Error : uint32_t {
  kNoError = 0, kProtocolError = 1, kInternalError = 2, kFlowControlError = 3, kSettingsTimeout = 4,
  kStreamClosed = 5, kFrameSizeError = 6, kRefusedStream = 7, kCancel = 8, kCompressionError = 9,
  kConnectError = 10, kEnhanceYourCalm = 11, kInadequateSecurity = 12, kHttp11Required = 13
};
const char *h2_error_name(uint32_t code);

struct H2Response {
  int status = 0;
  std::vector<H2Header> headers;   // names lowercase, as received
  std::vector<H2Header> trailers;
  std::string body;
  bool headers_done = false;       // the final (non-1xx) header block arrived
  bool ended = false;              // END_STREAM seen (or the stream was reset)
  bool reset = false;              // RST_STREAM received or sent
  uint32_t reset_code = 0;
  std::string error;               // why the stream failed, empty when it did not
};

class H2Client {
public:
  struct Limits {
    size_t max_header_list = 256 * 1024;    // decoded header bytes per block
    size_t max_header_block = 256 * 1024;   // compressed header bytes across HEADERS + CONTINUATION
    size_t max_body = kMaxResourceBytes;    // per response
    uint32_t initial_window = 1u << 20;     // SETTINGS_INITIAL_WINDOW_SIZE I advertise
    uint32_t connection_window = 1u << 24;  // what I raise the connection window to
  };
  H2Client() : H2Client(Limits()) {}
  explicit H2Client(Limits limits);

  // Queues a request; returns the stream id, or 0 with `error` set (no capacity, connection closing).
  // `fields` holds the pseudo-headers first (:method :scheme :authority :path), then ordinary fields.
  uint32_t submit(const std::vector<H2Header> &fields, const std::string &body, std::string &error);
  // Feeds bytes received from the server. Returns false once the connection has failed (see error()).
  bool receive(const uint8_t *data, size_t size);
  // Bytes to send (the preface, SETTINGS, acknowledgements, request frames). Moves them out.
  std::string take_output();
  bool has_output() const { return !out_.empty(); }
  // Sends more of any request body that flow control had held back.
  void pump();
  void set_max_body(size_t bytes) { limits_.max_body = bytes; }

  const H2Response *response(uint32_t stream) const;
  void forget(uint32_t stream) { streams_.erase(stream); }
  bool failed() const { return failed_; }
  const std::string &error() const { return error_; }
  uint32_t error_code() const { return error_code_; }
  bool going_away() const { return goaway_received_; }
  uint32_t goaway_last_stream() const { return goaway_last_; }
  // True when the connection can carry another request.
  bool usable() const { return !failed_ && !goaway_received_ && next_stream_ < 0x7fffffffu - 2; }
  bool settings_received() const { return settings_seen_; }
  // The peer's settings, after SETTINGS arrived.
  uint32_t peer_max_frame() const { return peer_max_frame_; }
  uint32_t peer_max_concurrent() const { return peer_max_concurrent_; }
  int64_t connection_send_window() const { return conn_send_; }
  // Open streams that have not ended.
  size_t active_streams() const;

private:
  struct StreamState {
    H2Response response;
    std::string pending_body;
    size_t sent = 0;
    bool body_done = true;   // false while body bytes still wait for window
    int64_t send_window = 0;
    int64_t recv_window = 0;
    int64_t recv_consumed = 0;
    int64_t content_length = -1;
    int64_t data_seen = 0;
    bool head_request = false;
    bool local_closed = false;  // I sent END_STREAM
    bool saw_headers = false;
  };
  void queue_frame(uint8_t type, uint8_t flags, uint32_t stream, const std::string &payload);
  void connection_error(uint32_t code, const std::string &why);
  void stream_error(uint32_t id, uint32_t code, const std::string &why);
  bool handle_frame(uint8_t type, uint8_t flags, uint32_t stream, const uint8_t *p, size_t n);
  bool handle_settings(uint8_t flags, const uint8_t *p, size_t n);
  bool handle_headers_block(uint32_t stream, bool end_stream);
  bool handle_data(uint8_t flags, uint32_t stream, const uint8_t *p, size_t n);
  void send_body(uint32_t id, StreamState &s);
  void window_update(uint32_t id, uint32_t increment);

  Limits limits_;
  std::string in_, out_;
  bool failed_ = false, settings_seen_ = false, goaway_received_ = false;
  std::string error_;
  uint32_t error_code_ = 0, goaway_last_ = 0;
  uint32_t next_stream_ = 1;
  std::map<uint32_t, StreamState> streams_;
  HpackDecoder hpack_;
  // Header block being assembled across CONTINUATION.
  uint32_t block_stream_ = 0;
  bool block_end_stream_ = false;
  std::string block_;
  // Peer settings and flow control.
  uint32_t peer_max_frame_ = 16384, peer_max_concurrent_ = 0xffffffffu, peer_initial_window_ = 65535;
  int64_t conn_send_ = 65535, conn_recv_ = 65535, conn_recv_consumed_ = 0;
  uint32_t last_client_stream_ = 0;
};

// One request and its answer over a stream. The connection state (SETTINGS, the HPACK table, the next stream id)
// lives in `stream.app_state`, so a pooled connection carries it to the next request. `https` only chooses the
// :scheme pseudo-header (cleartext HTTP/2 with prior knowledge, used by tests, is "http").
bool h2_exchange(Stream &stream, const HttpRequest &request, bool https, HttpResponse &response,
                 std::string &error);

} // namespace pv
