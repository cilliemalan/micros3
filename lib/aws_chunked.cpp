#include "micros3/aws_chunked.h"

#include "micros3/handlers.h"

#include <utility>

namespace micros3::aws_chunked {

namespace {

// The longest chunk header or trailer line, and the most trailer bytes.
constexpr std::size_t kMaxLine = 4096;
constexpr std::size_t kMaxTrailerBytes = 16 * 1024;

constexpr std::string_view kSignatureExtension = "chunk-signature=";
constexpr std::string_view kTrailerSignature = "x-amz-trailer-signature";

S3Error malformed() { return {400, "InvalidRequest", "The aws-chunked request body is malformed."}; }

S3Error incomplete() { return {400, "IncompleteBody", "The request body terminated unexpectedly"}; }

S3Error malformed_trailer() {
    return {400, "MalformedTrailerError",
            "The request contained trailing data that was not well-formed or did not conform to our published "
            "schema."};
}

S3Error does_not_match() {
    return {403, "SignatureDoesNotMatch",
            "The request signature we calculated does not match the signature you provided. Check your key and "
            "signing method."};
}

bool is_space(char c) { return c == ' ' || c == '\t'; }

std::string_view trim(std::string_view text) {
    while (!text.empty() && is_space(text.front())) text.remove_prefix(1);
    while (!text.empty() && is_space(text.back())) text.remove_suffix(1);
    return text;
}

std::string lower(std::string_view text) {
    std::string out(text);
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool is_signature(std::string_view text) {
    if (text.size() != 64) return false;
    for (char c : text) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

} // namespace

Decoder::Decoder(sigv4::Streaming streaming)
    : streaming_(std::move(streaming)), previous_signature_(streaming_.seed_signature) {}

std::optional<S3Error> Decoder::feed(std::string_view bytes, const Sink &sink) {
    while (!bytes.empty()) {
        if (state_ == State::Done) return malformed();
        if (state_ == State::ChunkData) {
            const std::size_t n = remaining_ < bytes.size() ? static_cast<std::size_t>(remaining_) : bytes.size();
            const std::string_view data = bytes.substr(0, n);
            if (chunk_hash_) chunk_hash_->update(data);
            decoded_ += n;
            remaining_ -= n;
            bytes.remove_prefix(n);
            sink(data);
            if (remaining_ == 0) state_ = State::ChunkEnd;
            continue;
        }
        // The other states read lines ending in CRLF.
        const std::size_t newline = bytes.find('\n');
        const std::size_t take = newline == std::string_view::npos ? bytes.size() : newline + 1;
        if (line_.size() + take > kMaxLine) return state_ == State::Trailer ? malformed_trailer() : malformed();
        line_.append(bytes.substr(0, take));
        bytes.remove_prefix(take);
        if (newline == std::string_view::npos) break;
        if (line_.size() < 2 || line_[line_.size() - 2] != '\r') {
            return state_ == State::Trailer ? malformed_trailer() : malformed();
        }
        const std::string line = line_.substr(0, line_.size() - 2);
        line_.clear();
        if (auto error = on_line(line)) return error;
    }
    return std::nullopt;
}

std::optional<S3Error> Decoder::on_line(std::string_view line) {
    switch (state_) {
    case State::ChunkHeader: return on_chunk_header(line);
    case State::ChunkEnd:
        if (!line.empty()) return malformed();
        if (auto error = check_chunk_signature()) return error;
        state_ = State::ChunkHeader;
        return std::nullopt;
    case State::Trailer: return on_trailer_line(line);
    case State::ChunkData:
    case State::Done: break;
    }
    return malformed();
}

std::optional<S3Error> Decoder::on_chunk_header(std::string_view line) {
    const std::size_t semicolon = line.find(';');
    const std::string_view size = line.substr(0, semicolon);
    if (size.empty() || size.size() > 16) return malformed();
    std::uint64_t value = 0;
    for (char c : size) {
        const int digit = hex_value(c);
        if (digit < 0) return malformed();
        value = value * 16 + static_cast<std::uint64_t>(digit);
    }

    chunk_signature_.clear();
    if (streaming_.signed_chunks) {
        // Exactly one extension, the chunk signature.
        if (semicolon == std::string_view::npos) return malformed();
        const std::string_view extension = line.substr(semicolon + 1);
        if (extension.substr(0, kSignatureExtension.size()) != kSignatureExtension) return malformed();
        chunk_signature_ = extension.substr(kSignatureExtension.size());
        if (!is_signature(chunk_signature_)) return malformed();
        chunk_hash_.emplace();
    }

    remaining_ = value;
    if (value > 0) {
        state_ = State::ChunkData;
        return std::nullopt;
    }
    // The final chunk, which has no data and no CRLF after it: the trailer
    // (or just the blank line) follows.
    last_chunk_ = true;
    if (auto error = check_chunk_signature()) return error;
    state_ = State::Trailer;
    return std::nullopt;
}

std::optional<S3Error> Decoder::check_chunk_signature() {
    if (!streaming_.signed_chunks) return std::nullopt;
    const std::string expected = sigv4::chunk_signature(streaming_, previous_signature_, chunk_hash_->finish());
    chunk_hash_.reset();
    if (!sigv4::constant_time_equal(expected, chunk_signature_)) return does_not_match();
    previous_signature_ = expected;
    return std::nullopt;
}

std::optional<S3Error> Decoder::on_trailer_line(std::string_view line) {
    if (line.empty()) {
        if (streaming_.signed_chunks && streaming_.trailer) {
            if (!trailer_signature_) return malformed_trailer();
            const std::string expected =
                sigv4::trailer_signature(streaming_, previous_signature_, canonical_trailers_);
            if (!sigv4::constant_time_equal(expected, *trailer_signature_)) return does_not_match();
        }
        state_ = State::Done;
        return std::nullopt;
    }
    if (!streaming_.trailer || trailer_signature_) return malformed_trailer();
    trailer_bytes_ += line.size() + 2;
    if (trailer_bytes_ > kMaxTrailerBytes) return malformed_trailer();
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos) return malformed_trailer();
    const std::string name = lower(trim(line.substr(0, colon)));
    const std::string_view value = trim(line.substr(colon + 1));
    if (name.empty()) return malformed_trailer();
    if (name == kTrailerSignature) {
        if (!streaming_.signed_chunks || !is_signature(value)) return malformed_trailer();
        trailer_signature_ = std::string(value);
        return std::nullopt;
    }
    canonical_trailers_ += name;
    canonical_trailers_ += ':';
    canonical_trailers_ += value;
    canonical_trailers_ += '\n';
    trailers_.emplace_back(name, std::string(value));
    return std::nullopt;
}

std::optional<S3Error> Decoder::finish() const {
    if (state_ != State::Done) return incomplete();
    return std::nullopt;
}

namespace {

class ChunkedExchange : public http::Exchange {
public:
    ChunkedExchange(std::unique_ptr<http::Exchange> inner, const sigv4::Streaming &streaming,
                    const http::Request &request, std::vector<digest::ChecksumAlgorithm> trailer_checksums,
                    std::optional<std::uint64_t> decoded_length)
        : inner_(std::move(inner)), decoder_(streaming), decoded_length_(decoded_length) {
        request_.method = request.method;
        request_.path = request.path;
        request_.request_id = request.request_id;
        for (digest::ChecksumAlgorithm algorithm : trailer_checksums) checksums_.emplace_back(algorithm);
    }

    void on_data(std::string_view chunk) override {
        if (error_) return;
        error_ = decoder_.feed(chunk, [this](std::string_view data) {
            for (digest::Checksum &checksum : checksums_) checksum.update(data);
            inner_->on_data(data);
        });
        if (error_) abort_inner();
    }

    http::Response on_end() override {
        if (!error_) error_ = decoder_.finish();
        if (!error_ && decoded_length_ && *decoded_length_ != decoder_.decoded_length()) {
            error_ = S3Error{400, "IncompleteBody",
                             "You did not provide the number of bytes specified by the "
                             "x-amz-decoded-content-length HTTP header"};
        }
        std::vector<handlers::ExpectedChecksum> received;
        if (!error_) error_ = check_trailers(received);
        if (error_) {
            abort_inner();
            return http::error_response(*error_, request_);
        }
        http::Response response = inner_->on_end();
        inner_.reset();
        if (response.status == 200) {
            for (const auto &checksum : received) {
                response.set_header(std::string(digest::checksum_header(checksum.algorithm)),
                                    digest::base64_encode(checksum.value));
            }
        }
        return response;
    }

    void on_abort() override { abort_inner(); }

private:
    void abort_inner() {
        if (inner_) inner_->on_abort();
        inner_.reset();
    }

    // Checks that the trailer holds exactly the declared checksums, and that
    // they match the decoded body.
    std::optional<S3Error> check_trailers(std::vector<handlers::ExpectedChecksum> &received) {
        const http::Headers &trailers = decoder_.trailers();
        if (trailers.size() != checksums_.size()) return malformed_trailer();
        for (digest::Checksum &checksum : checksums_) {
            const std::string_view name = digest::checksum_header(checksum.algorithm());
            const std::string *value = nullptr;
            for (const auto &[trailer, text] : trailers) {
                if (trailer == name) value = &text;
            }
            if (value == nullptr) return malformed_trailer();
            auto expected = handlers::parse_checksum(checksum.algorithm(), *value);
            if (auto *e = std::get_if<S3Error>(&expected)) return *e;
            auto &parsed = std::get<handlers::ExpectedChecksum>(expected);
            if (checksum.finish() != parsed.value) return handlers::checksum_mismatch(checksum.algorithm());
            received.push_back(std::move(parsed));
        }
        return std::nullopt;
    }

    std::unique_ptr<http::Exchange> inner_;
    Decoder decoder_;
    std::optional<std::uint64_t> decoded_length_;
    std::vector<digest::Checksum> checksums_;
    std::optional<S3Error> error_;
    http::Request request_; // path and request ID, for error responses
};

} // namespace

std::variant<std::unique_ptr<http::Exchange>, S3Error> wrap(std::unique_ptr<http::Exchange> inner,
                                                            const sigv4::Streaming &streaming,
                                                            const http::Request &request) {
    std::vector<digest::ChecksumAlgorithm> checksums;
    if (auto header = request.header("x-amz-trailer")) {
        const S3Error unsupported{400, "InvalidRequest",
                                  "The value specified in the x-amz-trailer header is not supported"};
        if (!streaming.trailer) return unsupported;
        std::string_view rest = *header;
        while (!rest.empty()) {
            const std::size_t comma = rest.find(',');
            const std::string_view name = trim(rest.substr(0, comma));
            rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
            const auto algorithm = digest::checksum_from_header(name);
            if (!algorithm) return unsupported;
            for (digest::ChecksumAlgorithm seen : checksums) {
                if (seen == *algorithm) return unsupported;
            }
            checksums.push_back(*algorithm);
        }
    }
    std::optional<std::uint64_t> decoded_length;
    if (auto header = request.header("x-amz-decoded-content-length")) {
        if (header->empty() || header->size() > 19) {
            return invalid_argument("x-amz-decoded-content-length must be a non-negative integer.");
        }
        std::uint64_t value = 0;
        for (char c : *header) {
            if (c < '0' || c > '9') {
                return invalid_argument("x-amz-decoded-content-length must be a non-negative integer.");
            }
            value = value * 10 + static_cast<std::uint64_t>(c - '0');
        }
        decoded_length = value;
    }
    return std::unique_ptr<http::Exchange>(
        std::make_unique<ChunkedExchange>(std::move(inner), streaming, request, std::move(checksums), decoded_length));
}

std::optional<std::string> stored_content_encoding(std::string_view value) {
    std::string out;
    while (true) {
        const std::size_t comma = value.find(',');
        const std::string_view coding = trim(value.substr(0, comma));
        if (!coding.empty() && lower(coding) != "aws-chunked") {
            if (!out.empty()) out += ",";
            out += coding;
        }
        if (comma == std::string_view::npos) break;
        value.remove_prefix(comma + 1);
    }
    if (out.empty()) return std::nullopt;
    return out;
}

} // namespace micros3::aws_chunked
