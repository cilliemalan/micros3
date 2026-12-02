// Streamed request bodies (PutObject, UploadPart): the expected digests and
// the exchange that stages, hashes and validates the body.

#include "micros3/handlers.h"

#include <iostream>

namespace micros3::handlers {

namespace {

std::string_view as_view(const void *data, std::size_t size) {
    return std::string_view(static_cast<const char *>(data), size);
}

} // namespace

std::variant<ExpectedChecksum, S3Error> parse_checksum(digest::ChecksumAlgorithm algorithm, std::string_view value) {
    auto decoded = digest::base64_decode(value);
    if (!decoded || decoded->size() != digest::checksum_size(algorithm)) {
        return S3Error{400, "InvalidRequest",
                       "Value for " + std::string(digest::checksum_header(algorithm)) + " header is invalid."};
    }
    return ExpectedChecksum{algorithm, std::move(*decoded)};
}

S3Error checksum_mismatch(digest::ChecksumAlgorithm algorithm) {
    return bad_digest("The " + std::string(digest::checksum_name(algorithm)) +
                      " you specified did not match the calculated checksum.");
}

std::variant<ExpectedDigests, S3Error> expected_digests(const http::Request &request) {
    ExpectedDigests out;
    if (auto value = request.header("content-md5")) {
        auto decoded = digest::base64_decode(*value);
        if (!decoded || decoded->size() != 16) return invalid_digest();
        out.md5 = std::move(*decoded);
    }
    for (digest::ChecksumAlgorithm algorithm : digest::kChecksumAlgorithms) {
        const auto value = request.header(digest::checksum_header(algorithm));
        if (!value) continue;
        auto parsed = parse_checksum(algorithm, *value);
        if (auto *e = std::get_if<S3Error>(&parsed)) return *e;
        out.checksums.push_back(std::get<ExpectedChecksum>(std::move(parsed)));
    }
    return out;
}

std::optional<S3Error> check_object_request(const http::Request &request, const router::Route &route,
                                            const http::Headers &metadata) {
    if (route.key.size() > objects::kMaxKeyBytes) return key_too_long();
    if (auto sse = request.header("x-amz-server-side-encryption"); sse && *sse != kSseAlgorithm) {
        return not_implemented("Only SSE-S3 (AES256) server-side encryption is implemented.");
    }
    if (objects::user_metadata_bytes(metadata) > objects::kMaxUserMetadataBytes) {
        return S3Error{400, "MetadataTooLarge", "Your metadata headers exceed the maximum allowed metadata size."};
    }
    return std::nullopt;
}

std::optional<S3Error> check_content_length(const Store &store, const http::Request &request) {
    // An aws-chunked body declares its decoded length separately.
    auto value = request.header("x-amz-decoded-content-length");
    if (!value) value = request.header("content-length");
    if (!value || value->empty()) return std::nullopt;
    std::uint64_t length = 0;
    for (char c : *value) {
        if (c < '0' || c > '9') return std::nullopt; // uWebSockets has already rejected it
        if (length > (UINT64_MAX - 9) / 10) return entity_too_large();
        length = length * 10 + static_cast<std::uint64_t>(c - '0');
    }
    if (length > store.max_body_bytes()) return entity_too_large();
    return std::nullopt;
}

StagedBodyExchange::StagedBodyExchange(Store &store, const http::Request &request, ExpectedDigests expected)
    : store_(store), expected_(std::move(expected)), blob_(store), max_bytes_(store.max_body_bytes()) {
    request_.method = request.method;
    request_.path = request.path;
    request_.request_id = request.request_id;
    for (const ExpectedChecksum &checksum : expected_.checksums) checksums_.emplace_back(checksum.algorithm);
}

void StagedBodyExchange::on_data(std::string_view chunk) {
    if (failed_ || too_large_) return;
    received_ += chunk.size();
    if (received_ > max_bytes_) {
        // The rest of the body is read and dropped; on_end answers the error.
        too_large_ = true;
        blob_.discard();
        return;
    }
    md5_.update(chunk);
    for (digest::Checksum &checksum : checksums_) checksum.update(chunk);
    try {
        blob_.write(chunk);
    } catch (const std::exception &e) {
        std::cerr << "Request " << request_.request_id << " failed: " << e.what() << std::endl;
        failed_ = true;
        blob_.discard();
    }
}

http::Response StagedBodyExchange::on_end() {
    if (too_large_) return error(entity_too_large());
    if (failed_) return error(internal_error());
    const digest::Md5Digest md5 = md5_.finish();
    if (expected_.md5 && *expected_.md5 != as_view(md5.data(), md5.size())) {
        blob_.discard();
        return error(bad_digest());
    }
    for (std::size_t i = 0; i < checksums_.size(); ++i) {
        const ExpectedChecksum &expected = expected_.checksums[i];
        if (checksums_[i].finish() != expected.value) {
            blob_.discard();
            return error(checksum_mismatch(expected.algorithm));
        }
        results_.push_back(expected);
    }
    return commit(blob_, md5);
}

void StagedBodyExchange::on_abort() { blob_.discard(); }

void StagedBodyExchange::add_checksum_headers(http::Response &response) const {
    for (const ExpectedChecksum &checksum : results_) {
        response.set_header(std::string(digest::checksum_header(checksum.algorithm)),
                            digest::base64_encode(checksum.value));
    }
}

} // namespace micros3::handlers
