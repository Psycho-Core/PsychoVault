// PsychoVault original source. HPACK Huffman code, RFC 7541 Appendix B.
#pragma once
#include <cstdint>
namespace pv {
namespace hpack_data {
struct HuffmanSymbol { uint32_t code; uint8_t bits; };
extern const HuffmanSymbol kHuffman[257];  // 0..255 bytes, 256 = EOS
} // namespace hpack_data
} // namespace pv
