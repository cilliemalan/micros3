#pragma once

// Builds aws-chunked bodies for tests, the way AWS SDKs send them.

#include "micros3/digest.h"
#include "micros3/http.h"
#include "micros3/sigv4.h"

#include <cstdio>
#include <string>
#include <string_view>

namespace micros3::test {

// Encodes `body` in chunks of `chunk` bytes. Signed chunks (and a signed
// trailer) when `streaming.signed_chunks`; `trailers` follow the last chunk
// when `streaming.trailer`.
inline std::string aws_chunked(std::string_view body, const sigv4::Streaming &streaming, std::size_t chunk,
                               const http::Headers &trailers = {}) {
    std::string out;
    std::string previous = streaming.seed_signature;
    const auto add_chunk = [&](std::string_view piece) {
        char size[32];
        std::snprintf(size, sizeof size, "%zx", piece.size());
        out += size;
        if (streaming.signed_chunks) {
            previous = sigv4::chunk_signature(streaming, previous, digest::sha256(piece));
            out += ";chunk-signature=" + previous;
        }
        out += "\r\n";
        if (!piece.empty()) {
            out += piece;
            out += "\r\n";
        }
    };
    for (std::size_t at = 0; at < body.size(); at += chunk) add_chunk(body.substr(at, chunk));
    add_chunk({});
    if (streaming.trailer) {
        std::string canonical;
        for (const auto &[name, value] : trailers) {
            out += name + ":" + value + "\r\n";
            canonical += name + ":" + value + "\n";
        }
        if (streaming.signed_chunks) {
            out += "x-amz-trailer-signature:" + sigv4::trailer_signature(streaming, previous, canonical) + "\r\n";
        }
    }
    return out + "\r\n";
}

} // namespace micros3::test
