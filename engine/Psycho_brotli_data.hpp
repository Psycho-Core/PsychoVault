// PsychoVault original source. Tables for the brotli decoder, taken from RFC 7932 Appendices A and B and
// Section 7.1. Each table has a length and CRC-32 the RFC publishes; the tests check them.
#pragma once
namespace pv {
namespace brotli_data {
extern const unsigned char kDictionary[122784];     // Appendix A: CRC-32 0x5136cb04
extern const unsigned char kTransformBytes[648];    // Appendix B serialised as the RFC describes: CRC-32 0x3d965f81
extern const unsigned char kLut0[256];              // Section 7.1: CRC-32 0x8e91efb7
extern const unsigned char kLut1[256];              // 0xd01a32f4
extern const unsigned char kLut2[256];              // 0x0dd7a0d6
} // namespace brotli_data
} // namespace pv
