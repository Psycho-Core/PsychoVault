// PsychoVault original source. P4/S102: a brotli decoder written from RFC 7932. A response body is untrusted,
// so the decoder has a hard output limit, rejects every malformed stream the RFC says to reject, and reads
// nothing past the end of its input.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace pv {

// Decodes one complete brotli stream (the RFC's header, meta-blocks and final empty/last meta-block).
// `limit` bounds the decoded size. On failure `error` says why and `out` is left empty.
bool brotli_decode(const uint8_t *data, size_t size, size_t limit, std::string &out, std::string &error);

} // namespace pv
