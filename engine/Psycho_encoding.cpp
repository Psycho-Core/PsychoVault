// PsychoVault original source. See Psycho_encoding.hpp.
#include "Psycho_encoding.hpp"
#include "Psycho_brotli.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <vector>

namespace pv {
namespace {

std::array<uint32_t, 256> make_crc_table() {
  std::array<uint32_t, 256> table{};
  for (uint32_t n = 0; n < 256; ++n) {
    uint32_t c = n;
    for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    table[n] = c;
  }
  return table;
}

// LSB-first bit reader over the compressed bytes.
struct BitReader {
  const uint8_t *data;
  size_t size, pos = 0;
  uint32_t bits = 0;
  int count = 0;
  bool failed = false;
  BitReader(const uint8_t *d, size_t s) : data(d), size(s) {}
  uint32_t take(int need) {
    while (count < need) {
      if (pos >= size) {
        failed = true;
        return 0;
      }
      bits |= uint32_t(data[pos++]) << count;
      count += 8;
    }
    const uint32_t value = bits & ((1u << need) - 1);
    bits >>= need;
    count -= need;
    return value;
  }
  void align() { bits = 0; count = 0; }
};

// A canonical Huffman code in the form RFC 1951 defines: symbols sorted by length, then by value.
struct Huffman {
  uint16_t counts[16] = {0};
  std::vector<uint16_t> symbols;
  // Returns false for an over-subscribed code set. An incomplete set is allowed only for what DEFLATE allows.
  bool build(const uint8_t *lengths, int n) {
    std::fill(std::begin(counts), std::end(counts), uint16_t(0));
    for (int i = 0; i < n; ++i) ++counts[lengths[i]];
    if (counts[0] == n) return true;  // no codes at all (a block with only literals can have no distances)
    int left = 1;
    for (int len = 1; len < 16; ++len) {
      left <<= 1;
      left -= counts[len];
      if (left < 0) return false;
    }
    uint16_t offsets[16];
    offsets[1] = 0;
    for (int len = 1; len < 15; ++len) offsets[len + 1] = uint16_t(offsets[len] + counts[len]);
    symbols.assign(size_t(n), 0);
    for (int i = 0; i < n; ++i)
      if (lengths[i]) symbols[offsets[lengths[i]]++] = uint16_t(i);
    return true;
  }
  int decode(BitReader &in) const {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; ++len) {
      code |= int(in.take(1));
      if (in.failed) return -1;
      const int count = counts[len];
      if (code - count < first) return symbols[size_t(index + (code - first))];
      index += count;
      first += count;
      first <<= 1;
      code <<= 1;
    }
    return -2;  // no code of any length matched
  }
};

const uint16_t kLengthBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t kLengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

bool fail(std::string &error, const std::string &why) {
  error = why;
  return false;
}

bool inflate_codes(BitReader &in, const Huffman &lit, const Huffman &dist, size_t limit, std::string &out,
                   std::string &error) {
  for (;;) {
    const int symbol = lit.decode(in);
    if (in.failed) return fail(error, "the compressed data ended in the middle of a block");
    if (symbol < 0) return fail(error, "the compressed data has an invalid code");
    if (symbol < 256) {
      if (out.size() >= limit) return fail(error, "the decoded body is larger than I will hold in memory");
      out.push_back(char(symbol));
    } else if (symbol == 256) {
      return true;
    } else {
      const int index = symbol - 257;
      if (index >= 29) return fail(error, "the compressed data has an invalid length code");
      const size_t length = size_t(kLengthBase[index]) + in.take(kLengthExtra[index]);
      const int d = dist.decode(in);
      if (in.failed) return fail(error, "the compressed data ended in the middle of a block");
      if (d < 0 || d >= 30) return fail(error, "the compressed data has an invalid distance code");
      const size_t back = size_t(kDistBase[d]) + in.take(kDistExtra[d]);
      if (in.failed) return fail(error, "the compressed data ended in the middle of a block");
      if (back > out.size()) return fail(error, "the compressed data points before its own start");
      if (out.size() + length > limit) return fail(error, "the decoded body is larger than I will hold in memory");
      const size_t from = out.size() - back;
      for (size_t i = 0; i < length; ++i) out.push_back(out[from + i]);
    }
  }
}

bool dynamic_tables(BitReader &in, Huffman &lit, Huffman &dist, std::string &error) {
  const int nlen = int(in.take(5)) + 257, ndist = int(in.take(5)) + 1, ncode = int(in.take(4)) + 4;
  if (in.failed) return fail(error, "the compressed data ended in a block header");
  if (nlen > 286 || ndist > 30) return fail(error, "the compressed data has too many codes");
  static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
  uint8_t lengths[320] = {0};
  for (int i = 0; i < ncode; ++i) lengths[order[i]] = uint8_t(in.take(3));
  if (in.failed) return fail(error, "the compressed data ended in a block header");
  Huffman code_lengths;
  if (!code_lengths.build(lengths, 19)) return fail(error, "the compressed data has an invalid code-length table");
  std::fill(lengths, lengths + 320, uint8_t(0));
  int index = 0;
  while (index < nlen + ndist) {
    const int symbol = code_lengths.decode(in);
    if (in.failed) return fail(error, "the compressed data ended in a block header");
    if (symbol < 0) return fail(error, "the compressed data has an invalid code-length code");
    if (symbol < 16) {
      lengths[index++] = uint8_t(symbol);
      continue;
    }
    int repeat, value = 0;
    if (symbol == 16) {
      if (index == 0) return fail(error, "the compressed data repeats a length that does not exist");
      value = lengths[index - 1];
      repeat = 3 + int(in.take(2));
    } else if (symbol == 17) {
      repeat = 3 + int(in.take(3));
    } else {
      repeat = 11 + int(in.take(7));
    }
    if (in.failed) return fail(error, "the compressed data ended in a block header");
    if (index + repeat > nlen + ndist) return fail(error, "the compressed data repeats past its tables");
    while (repeat--) lengths[index++] = uint8_t(value);
  }
  if (lengths[256] == 0) return fail(error, "the compressed data has no end-of-block code");
  if (!lit.build(lengths, nlen)) return fail(error, "the compressed data has an invalid literal table");
  if (!dist.build(lengths + nlen, ndist)) return fail(error, "the compressed data has an invalid distance table");
  return true;
}

std::string lowered(std::string text) {
  for (char &c : text) c = char(std::tolower((unsigned char)c));
  return text;
}
std::string trimmed(const std::string &text) {
  size_t a = 0, b = text.size();
  while (a < b && std::isspace((unsigned char)text[a])) ++a;
  while (b > a && std::isspace((unsigned char)text[b - 1])) --b;
  return text.substr(a, b - a);
}

} // namespace

uint32_t crc32_of(const uint8_t *data, size_t size, uint32_t seed) {
  static const auto table = make_crc_table();
  uint32_t c = ~seed;
  for (size_t i = 0; i < size; ++i) c = table[(c ^ data[i]) & 0xFF] ^ (c >> 8);
  return ~c;
}

uint32_t adler32_of(const uint8_t *data, size_t size) {
  uint32_t a = 1, b = 0;
  for (size_t i = 0; i < size; ++i) {
    a = (a + data[i]) % 65521;
    b = (b + a) % 65521;
  }
  return (b << 16) | a;
}

bool inflate_raw(const uint8_t *data, size_t size, size_t limit, std::string &out, size_t &used,
                 std::string &error) {
  BitReader in(data, size);
  bool last = false;
  while (!last) {
    last = in.take(1) != 0;
    const int type = int(in.take(2));
    if (in.failed) return fail(error, "the compressed data ended before its last block");
    if (type == 0) {
      in.align();
      if (in.pos + 4 > size) return fail(error, "the compressed data ended in a stored block header");
      const size_t length = data[in.pos] | (data[in.pos + 1] << 8);
      const size_t complement = data[in.pos + 2] | (data[in.pos + 3] << 8);
      in.pos += 4;
      if ((length ^ 0xFFFF) != complement) return fail(error, "a stored block's length does not match its check");
      if (in.pos + length > size) return fail(error, "the compressed data ended inside a stored block");
      if (out.size() + length > limit) return fail(error, "the decoded body is larger than I will hold in memory");
      out.append(reinterpret_cast<const char *>(data + in.pos), length);
      in.pos += length;
    } else if (type == 1) {
      uint8_t lengths[288];
      for (int i = 0; i < 144; ++i) lengths[i] = 8;
      for (int i = 144; i < 256; ++i) lengths[i] = 9;
      for (int i = 256; i < 280; ++i) lengths[i] = 7;
      for (int i = 280; i < 288; ++i) lengths[i] = 8;
      uint8_t distances[30];
      std::fill(distances, distances + 30, uint8_t(5));
      Huffman lit, dist;
      lit.build(lengths, 288);
      dist.build(distances, 30);
      if (!inflate_codes(in, lit, dist, limit, out, error)) return false;
    } else if (type == 2) {
      Huffman lit, dist;
      if (!dynamic_tables(in, lit, dist, error)) return false;
      if (!inflate_codes(in, lit, dist, limit, out, error)) return false;
    } else {
      return fail(error, "the compressed data has a block of a type that does not exist");
    }
  }
  used = in.pos;  // whole bytes consumed; a partial last byte belongs to this stream
  return true;
}

bool zlib_decode(const std::string &in, size_t limit, std::string &out, std::string &error) {
  const auto *bytes = reinterpret_cast<const uint8_t *>(in.data());
  if (in.size() < 6) return fail(error, "the zlib data is too short");
  if ((bytes[0] & 15) != 8 || (bytes[0] >> 4) > 7 || ((uint32_t(bytes[0]) << 8 | bytes[1]) % 31) != 0)
    return fail(error, "the zlib header is not valid");
  if (bytes[1] & 32) return fail(error, "the zlib data wants a preset dictionary, which HTTP never uses");
  std::string result;
  size_t used = 0;
  if (!inflate_raw(bytes + 2, in.size() - 2, limit, result, used, error)) return false;
  if (2 + used + 4 > in.size()) return fail(error, "the zlib data ended before its checksum");
  const uint8_t *tail = bytes + 2 + used;
  const uint32_t expected = uint32_t(tail[0]) << 24 | uint32_t(tail[1]) << 16 | uint32_t(tail[2]) << 8 | tail[3];
  if (adler32_of(reinterpret_cast<const uint8_t *>(result.data()), result.size()) != expected)
    return fail(error, "the zlib checksum does not match, so the data was damaged");
  out = std::move(result);
  return true;
}

bool gzip_decode(const std::string &in, size_t limit, std::string &out, std::string &error) {
  const auto *bytes = reinterpret_cast<const uint8_t *>(in.data());
  size_t at = 0;
  std::string result;
  int members = 0;
  while (at < in.size()) {
    if (members > 0) {
      // Trailing zero padding after the last member is tolerated; anything else must be another member.
      bool all_zero = true;
      for (size_t i = at; i < in.size(); ++i) if (bytes[i]) { all_zero = false; break; }
      if (all_zero) break;
    }
    if (in.size() - at < 18) return fail(error, "the gzip data is too short");
    if (bytes[at] != 0x1f || bytes[at + 1] != 0x8b) return fail(error, "the gzip header is not valid");
    if (bytes[at + 2] != 8) return fail(error, "the gzip data uses a method I do not know");
    const uint8_t flags = bytes[at + 3];
    if (flags & 0xE0) return fail(error, "the gzip header sets bits that are reserved");
    size_t p = at + 10;
    if (flags & 4) {  // FEXTRA
      if (p + 2 > in.size()) return fail(error, "the gzip header is cut short");
      const size_t extra = bytes[p] | (bytes[p + 1] << 8);
      p += 2 + extra;
    }
    for (int bit : {8, 16}) {  // FNAME, FCOMMENT: zero-terminated
      if (!(flags & bit)) continue;
      while (p < in.size() && bytes[p]) ++p;
      ++p;
    }
    if (flags & 2) p += 2;  // FHCRC
    if (p >= in.size()) return fail(error, "the gzip header is cut short");
    const size_t before = result.size();
    size_t used = 0;
    if (!inflate_raw(bytes + p, in.size() - p, limit, result, used, error)) return false;
    p += used;
    if (p + 8 > in.size()) return fail(error, "the gzip data ended before its checksum");
    const uint32_t crc = uint32_t(bytes[p]) | uint32_t(bytes[p + 1]) << 8 | uint32_t(bytes[p + 2]) << 16 | uint32_t(bytes[p + 3]) << 24;
    const uint32_t isize = uint32_t(bytes[p + 4]) | uint32_t(bytes[p + 5]) << 8 | uint32_t(bytes[p + 6]) << 16 | uint32_t(bytes[p + 7]) << 24;
    const size_t member = result.size() - before;
    if (crc32_of(reinterpret_cast<const uint8_t *>(result.data()) + before, member) != crc)
      return fail(error, "the gzip checksum does not match, so the data was damaged");
    if (uint32_t(member) != isize) return fail(error, "the gzip length does not match, so the data was damaged");
    at = p + 8;
    ++members;
  }
  if (members == 0) return fail(error, "the gzip data is empty");
  out = std::move(result);
  return true;
}

const char *supported_encodings() { return "gzip, deflate, br"; }

bool decode_content_encoding(const std::string &header_value, const std::string &body, size_t limit,
                             std::string &out, std::string &error) {
  std::vector<std::string> steps;
  size_t start = 0;
  while (start <= header_value.size()) {
    size_t comma = header_value.find(',', start);
    if (comma == std::string::npos) comma = header_value.size();
    const std::string step = lowered(trimmed(header_value.substr(start, comma - start)));
    if (!step.empty() && step != "identity") steps.push_back(step);
    start = comma + 1;
  }
  std::string current = body;
  for (size_t i = steps.size(); i-- > 0;) {
    std::string next;
    const std::string &step = steps[i];
    if (step == "gzip" || step == "x-gzip") {
      if (!gzip_decode(current, limit, next, error)) return false;
    } else if (step == "deflate") {
      std::string why;
      if (!zlib_decode(current, limit, next, why)) {
        // Some servers send raw DEFLATE under this name; try that before giving up.
        size_t used = 0;
        next.clear();
        std::string raw_error;
        if (!inflate_raw(reinterpret_cast<const uint8_t *>(current.data()), current.size(), limit, next, used, raw_error))
          return fail(error, why);
      }
    } else if (step == "br") {
      if (!brotli_decode(reinterpret_cast<const uint8_t *>(current.data()), current.size(), limit, next, error))
        return false;
    } else {
      return fail(error, "the server used a content encoding I cannot undo: " + step);
    }
    current = std::move(next);
  }
  out = std::move(current);
  return true;
}

} // namespace pv
