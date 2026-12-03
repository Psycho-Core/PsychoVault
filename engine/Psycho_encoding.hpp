// PsychoVault original source. P4/S102: HTTP content decoding written from RFC 1951 (DEFLATE), RFC 1952
// (gzip) and RFC 1950 (zlib). A response body is untrusted, so every decoder has a hard output limit, checks
// its own checksums, and says exactly why it stopped.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace pv {

uint32_t crc32_of(const uint8_t *data, size_t size, uint32_t seed = 0);
uint32_t adler32_of(const uint8_t *data, size_t size);

// Raw DEFLATE. `used` is how many input bytes the stream took (a gzip member continues after them).
bool inflate_raw(const uint8_t *data, size_t size, size_t limit, std::string &out, size_t &used,
                 std::string &error);
// gzip: one or more members (a server may concatenate them), CRC-32 and length checked.
bool gzip_decode(const std::string &in, size_t limit, std::string &out, std::string &error);
// zlib-wrapped DEFLATE, with Adler-32 checked.
bool zlib_decode(const std::string &in, size_t limit, std::string &out, std::string &error);

// Applies a Content-Encoding header value ("gzip", "deflate", "br" (brotli, RFC 7932), "identity", or a list such as "deflate, gzip",
// undone last-applied-first). "deflate" is zlib as the RFC says; servers that send raw DEFLATE are accepted,
// as browsers do. An encoding I cannot undo is an error, never a silent pass-through. `limit` bounds the
// decoded size, so a small compressed bomb cannot fill memory.
bool decode_content_encoding(const std::string &header_value, const std::string &body, size_t limit,
                             std::string &out, std::string &error);
// The encodings I can undo, for an Accept-Encoding header.
const char *supported_encodings();

} // namespace pv
