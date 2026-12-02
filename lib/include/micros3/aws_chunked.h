#pragma once

// aws-chunked request bodies: the body encoding AWS SDKs use for streaming
// uploads, with x-amz-content-sha256 set to one of the STREAMING-... values in
// sigv4.h.
//
// Signed chunks look like
//
//     <hex size>;chunk-signature=<signature>\r\n<data>\r\n
//
// and end with a chunk of size 0. Unsigned chunks have no extension. With
// a trailer, the last chunk is followed by `name:value\r\n` lines (and, when
// signed, a final `x-amz-trailer-signature:<signature>\r\n`), then `\r\n`.
//
// See https://docs.aws.amazon.com/AmazonS3/latest/API/sigv4-streaming.html
// and https://docs.aws.amazon.com/AmazonS3/latest/API/sigv4-streaming-trailers.html

#include "micros3/digest.h"
#include "micros3/http.h"
#include "micros3/s3error.h"
#include "micros3/sigv4.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace micros3::aws_chunked {

// Decodes an aws-chunked body as it arrives, checking each chunk signature
// once its chunk is complete. Chunk data is passed on as it arrives, so a
// chunk is never buffered; a later error means the whole body is rejected.
class Decoder {
public:
    using Sink = std::function<void(std::string_view)>;

    explicit Decoder(sigv4::Streaming streaming);

    // Decodes `bytes`, passing chunk data to `sink`. Returns an error when the
    // body is malformed or a signature does not match; feed() must not be
    // called again after an error.
    std::optional<S3Error> feed(std::string_view bytes, const Sink &sink);

    // The body has ended. An error if it ended before the final chunk and the
    // trailer were complete.
    std::optional<S3Error> finish() const;

    // The trailing headers, names in lower case and values trimmed, without
    // x-amz-trailer-signature.
    const http::Headers &trailers() const { return trailers_; }
    std::uint64_t decoded_length() const { return decoded_; }

private:
    enum class State { ChunkHeader, ChunkData, ChunkEnd, Trailer, Done };

    std::optional<S3Error> on_line(std::string_view line);
    std::optional<S3Error> on_chunk_header(std::string_view line);
    std::optional<S3Error> on_trailer_line(std::string_view line);
    std::optional<S3Error> check_chunk_signature();

    sigv4::Streaming streaming_;
    State state_ = State::ChunkHeader;
    std::string line_;
    std::uint64_t remaining_ = 0;
    std::uint64_t decoded_ = 0;
    bool last_chunk_ = false;
    std::optional<digest::Sha256> chunk_hash_;
    std::string chunk_signature_;    // as sent in the current chunk's header
    std::string previous_signature_; // the chain so far, starting at the seed
    http::Headers trailers_;
    std::string canonical_trailers_; // `name:value\n` for each trailer
    std::optional<std::string> trailer_signature_;
    std::size_t trailer_bytes_ = 0;
};

// Wraps the exchange of a request with an aws-chunked body: decodes the body,
// passing the decoded bytes to `inner`, and checks the chunk signatures, the
// x-amz-decoded-content-length header and the checksums the x-amz-trailer
// header declares. When anything fails, `inner` is aborted (so it discards
// what it staged) and the response is the error. On success the response
// carries the trailing checksums as headers.
//
// Errors in the request headers (an unsupported x-amz-trailer, a malformed
// x-amz-decoded-content-length) are returned instead of an exchange.
std::variant<std::unique_ptr<http::Exchange>, S3Error> wrap(std::unique_ptr<http::Exchange> inner,
                                                            const sigv4::Streaming &streaming,
                                                            const http::Request &request);

// Content-Encoding without the aws-chunked coding, as S3 stores it: nullopt
// when nothing else is left.
std::optional<std::string> stored_content_encoding(std::string_view value);

} // namespace micros3::aws_chunked
