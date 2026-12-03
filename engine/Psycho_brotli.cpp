// PsychoVault original source. See Psycho_brotli.hpp. Written from RFC 7932; section numbers below are the RFC's.
#include "Psycho_brotli.hpp"
#include "Psycho_brotli_data.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace pv {
namespace {

// 1.5: bits are packed from the least significant bit of each byte. Reading past the end gives zeros and sets
// `failed`, so a cut-off stream is an error instead of an out-of-range read.
struct Bits {
  const uint8_t *data;
  size_t size, pos = 0;
  uint64_t buf = 0;
  int count = 0;
  uint64_t consumed = 0;
  bool failed = false;
  Bits(const uint8_t *d, size_t s) : data(d), size(s) {}
  void fill(int need) {
    while (count < need) {
      uint64_t byte = pos < size ? data[pos++] : 0;
      buf |= byte << count;
      count += 8;
    }
  }
  uint32_t peek(int n) {
    fill(n);
    return uint32_t(buf & ((uint64_t(1) << n) - 1));
  }
  void drop(int n) {
    buf >>= n;
    count -= n;
    consumed += uint64_t(n);
    if (consumed > uint64_t(size) * 8) failed = true;
  }
  uint32_t take(int n) {
    if (n == 0) return 0;
    uint32_t v = peek(n);
    drop(n);
    return v;
  }
  // Discards the bits up to the next byte boundary; they must all be zero.
  bool align() {
    int rest = int((8 - consumed % 8) % 8);
    return take(rest) == 0;
  }
  uint64_t bits_left() const { return failed ? 0 : uint64_t(size) * 8 - consumed; }
};

// 3.2: canonical prefix codes. Decoding walks the code one bit at a time (the first bit read is the code's
// most significant bit).
struct Huffman {
  std::array<uint16_t, 16> count{};
  std::vector<uint16_t> symbols;
  bool single = false;
  uint16_t only = 0;
};

bool build_huffman(const std::vector<uint8_t> &lengths, Huffman &h) {
  h = Huffman();
  size_t used = 0;
  uint16_t last = 0;
  for (size_t i = 0; i < lengths.size(); ++i)
    if (lengths[i]) {
      ++used;
      last = uint16_t(i);
      ++h.count[lengths[i]];
    }
  if (used == 0) return false;
  if (used == 1) {
    h.single = true;
    h.only = last;
    return true;
  }
  std::array<uint16_t, 17> offset{};
  for (int len = 1; len < 16; ++len) offset[len + 1] = uint16_t(offset[len] + h.count[len]);
  h.symbols.assign(used, 0);
  for (size_t i = 0; i < lengths.size(); ++i)
    if (lengths[i]) h.symbols[offset[lengths[i]]++] = uint16_t(i);
  return true;
}

int decode_symbol(Bits &in, const Huffman &h) {
  if (h.single) return h.only;
  int code = 0, first = 0, index = 0;
  for (int len = 1; len <= 15; ++len) {
    code |= int(in.take(1));
    int count = h.count[len];
    if (code - count < first) return h.symbols[size_t(index + (code - first))];
    index += count;
    first += count;
    first <<= 1;
    code <<= 1;
  }
  return -1;
}

int alphabet_bits(int alphabet) {
  int bits = 0;
  for (int v = alphabet - 1; v > 0; v >>= 1) ++bits;
  return bits;
}

// 3.4 / 3.5: reads one prefix code over an alphabet of `alphabet` symbols.
bool read_prefix_code(Bits &in, int alphabet, Huffman &h, std::string &error) {
  std::vector<uint8_t> lengths(size_t(alphabet), 0);
  uint32_t kind = in.take(2);
  if (kind == 1) {
    uint32_t nsym = in.take(2) + 1;
    int bits = alphabet_bits(alphabet);
    int symbols[4] = {0, 0, 0, 0};
    for (uint32_t i = 0; i < nsym; ++i) {
      symbols[i] = int(in.take(bits));
      if (symbols[i] >= alphabet) {
        error = "a simple prefix code names a symbol outside its alphabet";
        return false;
      }
      for (uint32_t j = 0; j < i; ++j)
        if (symbols[j] == symbols[i]) {
          error = "a simple prefix code repeats a symbol";
          return false;
        }
    }
    static const uint8_t kLens2[2] = {1, 1};
    static const uint8_t kLens3[3] = {1, 2, 2};
    static const uint8_t kLens4a[4] = {2, 2, 2, 2};
    static const uint8_t kLens4b[4] = {1, 2, 3, 3};
    const uint8_t *use = nullptr;
    if (nsym == 1) {
      lengths[size_t(symbols[0])] = 1; // single symbol: no bits are read for it
    } else {
      if (nsym == 2) use = kLens2;
      else if (nsym == 3) use = kLens3;
      else use = in.take(1) ? kLens4b : kLens4a;
      for (uint32_t i = 0; i < nsym; ++i) lengths[size_t(symbols[i])] = use[i];
    }
    if (in.failed) {
      error = "the brotli data ended inside a prefix code";
      return false;
    }
    if (!build_huffman(lengths, h)) {
      error = "a prefix code has no symbols";
      return false;
    }
    return true;
  }
  // Complex code. `kind` is HSKIP (0, 2 or 3; 1 was the simple code above).
  static const uint8_t kOrder[18] = {1, 2, 3, 4, 0, 5, 17, 6, 16, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  // 3.5: the fixed code for the code-length code lengths, indexed by the next four bits of the stream.
  static const uint8_t kClLen[16] = {2, 2, 2, 3, 2, 2, 2, 4, 2, 2, 2, 3, 2, 2, 2, 4};
  static const uint8_t kClVal[16] = {0, 4, 3, 2, 0, 4, 3, 1, 0, 4, 3, 2, 0, 4, 3, 5};
  std::vector<uint8_t> cl(18, 0);
  int space = 32, nonzero = 0;
  for (int i = int(kind); i < 18 && space > 0; ++i) {
    uint32_t p = in.peek(4);
    in.drop(kClLen[p]);
    uint8_t v = kClVal[p];
    cl[kOrder[i]] = v;
    if (v) {
      space -= 32 >> v;
      ++nonzero;
    }
  }
  if (in.failed) {
    error = "the brotli data ended inside a prefix code";
    return false;
  }
  if (!(nonzero == 1 || space == 0)) {
    error = "the code length code of a prefix code is not complete";
    return false;
  }
  Huffman clh;
  if (!build_huffman(cl, clh)) {
    error = "the code length code has no symbols";
    return false;
  }
  int symbol = 0, prev_len = 8, repeat = 0, repeat_len = 0, left = 32768;
  while (symbol < alphabet && left > 0) {
    int c = decode_symbol(in, clh);
    if (c < 0 || in.failed) {
      error = "the brotli data ended inside a prefix code";
      return false;
    }
    if (c < 16) {
      repeat = 0;
      lengths[size_t(symbol++)] = uint8_t(c);
      if (c) {
        prev_len = c;
        left -= 32768 >> c;
      }
    } else {
      int extra = c == 16 ? 2 : 3;
      int new_len = c == 16 ? prev_len : 0;
      if (repeat_len != new_len) {
        repeat = 0;
        repeat_len = new_len;
      }
      int old_repeat = repeat;
      if (repeat > 0) {
        repeat -= 2;
        repeat <<= extra;
      }
      repeat += int(in.take(extra)) + 3;
      int delta = repeat - old_repeat;
      if (symbol + delta > alphabet) {
        error = "a prefix code repeats more lengths than its alphabet has";
        return false;
      }
      for (int i = 0; i < delta; ++i) lengths[size_t(symbol++)] = uint8_t(repeat_len);
      if (repeat_len) left -= delta << (15 - repeat_len);
    }
  }
  if (left != 0 || in.failed) {
    error = "a prefix code is not complete";
    return false;
  }
  if (!build_huffman(lengths, h)) {
    error = "a prefix code has no symbols";
    return false;
  }
  return true;
}

// 9.2: the variable-length number of block types / prefix trees.
int read_var_count(Bits &in) {
  if (!in.take(1)) return 1;
  uint32_t n = in.take(3);
  if (n == 0) return 2;
  return int(in.take(int(n)) + (1u << n) + 1);
}

// 6: block count codes.
const uint8_t kBlockExtra[26] = {2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 6, 6, 7, 8, 9, 10, 11, 12, 13, 24};
// 5: insert and copy length codes.
const uint8_t kInsertExtra[24] = {0, 0, 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 7, 8, 9, 10, 12, 14, 24};
const uint8_t kCopyExtra[24] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 7, 8, 9, 10, 24};

struct Tables {
  uint32_t block_base[26], insert_base[24], copy_base[24];
  Tables() {
    uint32_t b = 1;
    for (int i = 0; i < 26; ++i) {
      block_base[i] = b;
      b += 1u << kBlockExtra[i];
    }
    b = 0;
    for (int i = 0; i < 24; ++i) {
      insert_base[i] = b;
      b += 1u << kInsertExtra[i];
    }
    b = 2;
    for (int i = 0; i < 24; ++i) {
      copy_base[i] = b;
      b += 1u << kCopyExtra[i];
    }
  }
};
const Tables &tables() {
  static const Tables t;
  return t;
}

// 8 + Appendix B: the static dictionary and its 121 transforms.
struct Transform {
  std::string prefix, suffix;
  int type;
};
const std::vector<Transform> &transforms() {
  static const std::vector<Transform> all = [] {
    std::vector<Transform> list;
    size_t at = 0;
    const unsigned char *b = brotli_data::kTransformBytes;
    while (at < sizeof(brotli_data::kTransformBytes)) {
      Transform t;
      while (b[at]) t.prefix.push_back(char(b[at++]));
      ++at;
      t.type = b[at++];
      while (b[at]) t.suffix.push_back(char(b[at++]));
      ++at;
      list.push_back(std::move(t));
    }
    return list;
  }();
  return all;
}

const uint8_t kNdBits[25] = {0, 0, 0, 0, 10, 10, 11, 11, 10, 10, 10, 10, 10, 9, 9, 8, 7, 7, 8, 7, 7, 6, 6, 5, 5};
struct DictIndex {
  uint32_t offset[26];
  DictIndex() {
    offset[0] = 0;
    for (int len = 0; len < 25; ++len)
      offset[len + 1] = offset[len] + uint32_t(len) * (len < 4 ? 0u : (1u << kNdBits[len]));
  }
};
const DictIndex &dict_index() {
  static const DictIndex d;
  return d;
}

int ferment(std::string &w, size_t pos) {
  unsigned char c = (unsigned char)w[pos];
  if (c < 192) {
    if (c >= 97 && c <= 122) w[pos] = char(c ^ 32);
    return 1;
  }
  if (c < 224) {
    if (pos + 1 < w.size()) w[pos + 1] = char((unsigned char)w[pos + 1] ^ 32);
    return 2;
  }
  if (pos + 2 < w.size()) w[pos + 2] = char((unsigned char)w[pos + 2] ^ 5);
  return 3;
}

// Appends the transformed dictionary word to `out`.
void append_transformed(std::string &out, const unsigned char *word, int length, const Transform &t) {
  std::string w(reinterpret_cast<const char *>(word), size_t(length));
  if (t.type == 1) {
    if (!w.empty()) ferment(w, 0);
  } else if (t.type == 2) {
    for (size_t i = 0; i < w.size();) i += size_t(ferment(w, i));
  } else if (t.type >= 3 && t.type <= 11) {
    size_t k = size_t(t.type - 2);
    w = w.size() < k ? std::string() : w.substr(k);
  } else if (t.type >= 12) {
    size_t k = size_t(t.type - 11);
    w = w.size() < k ? std::string() : w.substr(0, w.size() - k);
  }
  out += t.prefix;
  out += w;
  out += t.suffix;
}

// 7.3: a context map, with run lengths of zero and the optional inverse move-to-front.
bool read_context_map(Bits &in, size_t size, int ntrees, std::vector<uint8_t> &map, std::string &error) {
  map.assign(size, 0);
  if (ntrees < 2) return true;
  int rlemax = 0;
  if (in.take(1)) rlemax = int(in.take(4)) + 1;
  Huffman h;
  if (!read_prefix_code(in, ntrees + rlemax, h, error)) return false;
  size_t i = 0;
  while (i < size) {
    int sym = decode_symbol(in, h);
    if (sym < 0 || in.failed) {
      error = "the brotli data ended inside a context map";
      return false;
    }
    if (sym == 0) {
      map[i++] = 0;
    } else if (sym <= rlemax) {
      size_t reps = (size_t(1) << sym) + in.take(sym);
      if (i + reps > size) {
        error = "a context map run is longer than the map";
        return false;
      }
      i += reps; // already zero
    } else {
      map[i++] = uint8_t(sym - rlemax);
    }
  }
  if (in.take(1)) {
    uint8_t mtf[256];
    for (int k = 0; k < 256; ++k) mtf[k] = uint8_t(k);
    for (size_t k = 0; k < size; ++k) {
      int index = map[k];
      uint8_t value = mtf[index];
      map[k] = value;
      for (; index; --index) mtf[index] = mtf[index - 1];
      mtf[0] = value;
    }
  }
  return !in.failed;
}

struct BlockState {
  int types = 1;
  int type = 0, previous = 1;
  uint32_t left = 1u << 24;
  Huffman type_code, count_code;
};

bool read_block_header(Bits &in, BlockState &b, std::string &error) {
  b = BlockState();
  b.types = read_var_count(in);
  if (b.types >= 2) {
    if (!read_prefix_code(in, b.types + 2, b.type_code, error)) return false;
    if (!read_prefix_code(in, 26, b.count_code, error)) return false;
    int s = decode_symbol(in, b.count_code);
    if (s < 0 || in.failed) {
      error = "the brotli data ended inside a block header";
      return false;
    }
    b.left = tables().block_base[s] + in.take(kBlockExtra[s]);
  }
  return true;
}

// 6: switches to the next block of one category.
bool block_switch(Bits &in, BlockState &b, std::string &error) {
  int code = decode_symbol(in, b.type_code);
  int s = decode_symbol(in, b.count_code);
  if (code < 0 || s < 0 || in.failed) {
    error = "the brotli data ended inside a block switch";
    return false;
  }
  int next;
  if (code == 0) next = b.previous;
  else if (code == 1) next = b.type + 1;
  else next = code - 2;
  if (next >= b.types) next -= b.types;
  b.previous = b.type;
  b.type = next;
  b.left = tables().block_base[s] + in.take(kBlockExtra[s]);
  return !in.failed;
}

bool fail(std::string &error, const char *why) {
  error = why;
  return false;
}

} // namespace

bool brotli_decode(const uint8_t *data, size_t size, size_t limit, std::string &out, std::string &error) {
  out.clear();
  std::string result;
  Bits in(data, size);
  const Tables &tab = tables();

  // 9.1: window size.
  int wbits;
  if (!in.take(1)) {
    wbits = 16;
  } else {
    uint32_t n = in.take(3);
    if (n) {
      wbits = 17 + int(n);
    } else {
      n = in.take(3);
      if (n == 1) return fail(error, "the brotli window size is not a valid one");
      wbits = n == 0 ? 17 : 8 + int(n);
    }
  }
  if (in.failed) return fail(error, "the brotli data is empty");
  const uint64_t window = (uint64_t(1) << wbits) - 16;

  int rb[4] = {16, 15, 11, 4}; // the four last distances, the most recent last
  bool finished = false;
  while (!finished) {
    bool is_last = in.take(1) != 0;
    if (is_last && in.take(1)) {
      finished = true;
      break;
    }
    uint32_t nibbles_code = in.take(2);
    if (in.failed) return fail(error, "the brotli data was cut short");
    if (nibbles_code == 3) {
      // Metadata meta-block (9.2): skipped.
      if (in.take(1)) return fail(error, "a brotli reserved bit is set");
      uint32_t skip_bytes = in.take(2);
      uint64_t skip_len = 0;
      for (uint32_t i = 0; i < skip_bytes; ++i) {
        uint32_t b = in.take(8);
        skip_len |= uint64_t(b) << (8 * i);
        if (i + 1 == skip_bytes && skip_bytes > 1 && b == 0) return fail(error, "a brotli metadata length is not minimal");
      }
      if (skip_bytes) ++skip_len;
      if (!in.align()) return fail(error, "brotli padding bits are not zero");
      if (in.failed || skip_len * 8 > in.bits_left()) return fail(error, "the brotli data was cut short");
      for (uint64_t i = 0; i < skip_len; ++i) in.take(8);
      if (is_last) finished = true;
      continue;
    }
    int nibbles = 4 + int(nibbles_code);
    uint32_t mlen = 0;
    for (int i = 0; i < nibbles; ++i) {
      uint32_t nib = in.take(4);
      mlen |= nib << (4 * i);
      if (i + 1 == nibbles && nibbles > 4 && nib == 0) return fail(error, "a brotli length is not minimal");
    }
    ++mlen;
    if (in.failed) return fail(error, "the brotli data was cut short");
    if (result.size() + mlen > limit) return fail(error, "the decoded data is larger than allowed");
    if (!is_last && in.take(1)) {
      // Uncompressed meta-block.
      if (!in.align()) return fail(error, "brotli padding bits are not zero");
      if (uint64_t(mlen) * 8 > in.bits_left()) return fail(error, "the brotli data was cut short");
      for (uint32_t i = 0; i < mlen; ++i) result.push_back(char(in.take(8)));
      continue;
    }

    BlockState bl, bi, bd;
    if (!read_block_header(in, bl, error)) return false;
    if (!read_block_header(in, bi, error)) return false;
    if (!read_block_header(in, bd, error)) return false;
    int npostfix = int(in.take(2));
    int ndirect = int(in.take(4)) << npostfix;
    std::vector<uint8_t> cmode(size_t(bl.types));
    for (auto &m : cmode) m = uint8_t(in.take(2));
    int ntreesl = read_var_count(in);
    std::vector<uint8_t> cmapl, cmapd;
    if (!read_context_map(in, size_t(64) * size_t(bl.types), ntreesl, cmapl, error)) return false;
    int ntreesd = read_var_count(in);
    if (!read_context_map(in, size_t(4) * size_t(bd.types), ntreesd, cmapd, error)) return false;
    std::vector<Huffman> lit(static_cast<size_t>(ntreesl)), iac(static_cast<size_t>(bi.types)),
        dist(static_cast<size_t>(ntreesd));
    for (auto &h : lit)
      if (!read_prefix_code(in, 256, h, error)) return false;
    for (auto &h : iac)
      if (!read_prefix_code(in, 704, h, error)) return false;
    const int dist_alphabet = 16 + ndirect + (48 << npostfix);
    for (auto &h : dist)
      if (!read_prefix_code(in, dist_alphabet, h, error)) return false;
    if (in.failed) return fail(error, "the brotli data was cut short");

    uint32_t produced = 0;
    while (produced < mlen) {
      if (bi.left == 0 && !block_switch(in, bi, error)) return false;
      --bi.left;
      int code = decode_symbol(in, iac[size_t(bi.type)]);
      if (code < 0 || in.failed) return fail(error, "the brotli data was cut short");
      static const uint8_t kInsertOff[11] = {0, 0, 0, 0, 8, 8, 0, 16, 8, 16, 16};
      static const uint8_t kCopyOff[11] = {0, 8, 0, 8, 0, 8, 16, 0, 16, 8, 16};
      int cell = code >> 6;
      int icode = kInsertOff[cell] + ((code >> 3) & 7);
      int ccode = kCopyOff[cell] + (code & 7);
      uint32_t ilen = tab.insert_base[icode] + in.take(kInsertExtra[icode]);
      uint32_t clen = tab.copy_base[ccode] + in.take(kCopyExtra[ccode]);
      if (in.failed) return fail(error, "the brotli data was cut short");
      if (ilen > mlen - produced) return fail(error, "a brotli literal run is longer than its meta-block");
      for (uint32_t i = 0; i < ilen; ++i) {
        if (bl.left == 0 && !block_switch(in, bl, error)) return false;
        --bl.left;
        unsigned p1 = result.empty() ? 0 : (unsigned char)result[result.size() - 1];
        unsigned p2 = result.size() < 2 ? 0 : (unsigned char)result[result.size() - 2];
        unsigned cid;
        switch (cmode[size_t(bl.type)]) {
        case 0: cid = p1 & 0x3f; break;
        case 1: cid = p1 >> 2; break;
        case 2: cid = brotli_data::kLut0[p1] | brotli_data::kLut1[p2]; break;
        default: cid = (unsigned(brotli_data::kLut2[p1]) << 3) | brotli_data::kLut2[p2]; break;
        }
        int sym = decode_symbol(in, lit[cmapl[size_t(64 * bl.type) + cid]]);
        if (sym < 0 || in.failed) return fail(error, "the brotli data was cut short");
        result.push_back(char(sym));
      }
      produced += ilen;
      if (produced == mlen) break; // the copy length of the last command is ignored (9.3)

      int64_t distance;
      bool is_zero_code = code < 128;
      bool push = true;
      if (is_zero_code) {
        distance = rb[3];
        push = false;
      } else {
        if (bd.left == 0 && !block_switch(in, bd, error)) return false;
        --bd.left;
        int cid = clen > 4 ? 3 : int(clen) - 2;
        int dcode = decode_symbol(in, dist[cmapd[size_t(4 * bd.type + cid)]]);
        if (dcode < 0 || in.failed) return fail(error, "the brotli data was cut short");
        if (dcode < 16) {
          static const int kShort[16] = {3, 2, 1, 0, 3, 3, 3, 3, 3, 3, 2, 2, 2, 2, 2, 2};
          static const int kDelta[16] = {0, 0, 0, 0, -1, 1, -2, 2, -3, 3, -1, 1, -2, 2, -3, 3};
          distance = int64_t(rb[kShort[dcode]]) + kDelta[dcode];
          if (dcode == 0) push = false;
          if (distance <= 0) return fail(error, "a brotli distance is not positive");
        } else if (dcode < 16 + ndirect) {
          distance = dcode - 15;
        } else {
          int64_t rest = dcode - ndirect - 16;
          int nbits = 1 + int(rest >> (npostfix + 1));
          int64_t hcode = rest >> npostfix;
          int64_t lcode = rest & ((1 << npostfix) - 1);
          int64_t offset = ((2 + (hcode & 1)) << nbits) - 4;
          int64_t extra = in.take(nbits);
          distance = ((offset + extra) << npostfix) + lcode + ndirect + 1;
        }
      }
      if (in.failed) return fail(error, "the brotli data was cut short");

      const uint64_t max_distance = (std::min)(window, uint64_t(result.size()));
      if (uint64_t(distance) <= max_distance) {
        if (clen > mlen - produced) return fail(error, "a brotli copy runs past its meta-block");
        if (push) {
          rb[0] = rb[1];
          rb[1] = rb[2];
          rb[2] = rb[3];
          rb[3] = int(distance);
        }
        size_t from = result.size() - size_t(distance);
        for (uint32_t i = 0; i < clen; ++i) result.push_back(result[from + i]);
        produced += clen;
      } else {
        // 8: a reference past the window is a static dictionary word.
        if (clen < 4 || clen > 24) return fail(error, "a brotli dictionary reference has an invalid length");
        uint64_t word_id = uint64_t(distance) - max_distance - 1;
        uint32_t nwords = 1u << kNdBits[clen];
        uint64_t index = word_id & (nwords - 1);
        uint64_t transform_id = word_id >> kNdBits[clen];
        if (transform_id > 120) return fail(error, "a brotli dictionary reference names no transform");
        const unsigned char *word = brotli_data::kDictionary + dict_index().offset[clen] + index * clen;
        size_t before = result.size();
        append_transformed(result, word, int(clen), transforms()[size_t(transform_id)]);
        uint32_t added = uint32_t(result.size() - before);
        if (added > mlen - produced) return fail(error, "a brotli copy runs past its meta-block");
        produced += added;
      }
      if (result.size() > limit) return fail(error, "the decoded data is larger than allowed");
    }
    if (is_last) finished = true;
  }
  if (!in.align()) return fail(error, "brotli padding bits are not zero");
  if (in.failed) return fail(error, "the brotli data was cut short");
  // Whole bytes still unread (the bit buffer may hold some it prefetched) mean extra data after the stream.
  if (in.bits_left() != 0) return fail(error, "there is extra data after the brotli stream");
  out = std::move(result);
  return true;
}

} // namespace pv
