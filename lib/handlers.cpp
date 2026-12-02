#include "micros3/handlers.h"

#include "micros3/digest.h"

#include <utility>

namespace micros3::handlers {

namespace {

// The largest body a handler that buffers its body accepts.
constexpr std::size_t kMaxBufferedBody = 1024 * 1024;

} // namespace

std::optional<S3Error> check_body_digests(const http::Request &request, std::string_view body) {
    if (auto value = request.header("content-md5")) {
        auto decoded = digest::base64_decode(*value);
        if (!decoded || decoded->size() != 16) return invalid_digest();
        const auto md5 = digest::md5(body);
        if (*decoded != std::string_view(reinterpret_cast<const char *>(md5.data()), md5.size())) return bad_digest();
    }
    for (digest::ChecksumAlgorithm algorithm : digest::kChecksumAlgorithms) {
        const auto value = request.header(digest::checksum_header(algorithm));
        if (!value) continue;
        auto expected = parse_checksum(algorithm, *value);
        if (auto *e = std::get_if<S3Error>(&expected)) return *e;
        if (digest::checksum(algorithm, body) != std::get<ExpectedChecksum>(expected).value) {
            return checksum_mismatch(algorithm);
        }
    }
    return std::nullopt;
}

http::Response xml_response(std::string body) {
    http::Response response;
    response.body = std::move(body);
    response.set_header("Content-Type", "application/xml");
    return response;
}

std::unique_ptr<http::Exchange> begin(Store &store, const http::Request &request, const router::Route &route) {
    using router::Operation;
    // The handler runs after the body, so it keeps its own copies.
    auto buffered = [&](auto handler) -> std::unique_ptr<http::Exchange> {
        return std::make_unique<http::BufferedExchange>(
            request, kMaxBufferedBody,
            [&store, request, route, handler](std::string body) { return handler(store, request, route, body); });
    };
    auto ignoring_body = [&](http::Response (*handler)(Store &, const http::Request &, const router::Route &)) {
        return buffered([handler](Store &s, const http::Request &q, const router::Route &r, const std::string &) {
            return handler(s, q, r);
        });
    };

    switch (route.op) {
    case Operation::ListBuckets: return ignoring_body(&list_buckets);
    case Operation::CreateBucket:
        return buffered([](Store &s, const http::Request &q, const router::Route &r, const std::string &body) {
            return create_bucket(s, q, r, body);
        });
    case Operation::HeadBucket: return ignoring_body(&head_bucket);
    case Operation::GetBucketLocation: return ignoring_body(&get_bucket_location);
    case Operation::GetBucketEncryption: return ignoring_body(&get_bucket_encryption);
    case Operation::DeleteBucket: return ignoring_body(&delete_bucket);
    case Operation::ListObjects: return ignoring_body(&list_objects);
    case Operation::ListObjectsV2: return ignoring_body(&list_objects_v2);
    case Operation::PutObject: return put_object(store, request, route);
    case Operation::GetObject: return ignoring_body(&get_object);
    case Operation::HeadObject: return ignoring_body(&head_object);
    case Operation::DeleteObject: return ignoring_body(&delete_object);
    case Operation::CopyObject: return ignoring_body(&copy_object);
    case Operation::PutBucketCors:
        return buffered([](Store &s, const http::Request &q, const router::Route &r, const std::string &body) {
            return put_bucket_cors(s, q, r, body);
        });
    case Operation::GetBucketCors: return ignoring_body(&get_bucket_cors);
    case Operation::DeleteBucketCors: return ignoring_body(&delete_bucket_cors);
    case Operation::Preflight: return ignoring_body(&preflight);
    case Operation::DeleteObjects:
        return buffered([](Store &s, const http::Request &q, const router::Route &r, const std::string &body) {
            return delete_objects(s, q, r, body);
        });
    case Operation::CreateMultipartUpload: return ignoring_body(&create_multipart_upload);
    case Operation::UploadPart: return upload_part(store, request, route);
    case Operation::ListParts: return ignoring_body(&list_parts);
    case Operation::ListMultipartUploads: return ignoring_body(&list_multipart_uploads);
    case Operation::CompleteMultipartUpload:
        return buffered([](Store &s, const http::Request &q, const router::Route &r, const std::string &body) {
            return complete_multipart_upload(s, q, r, body);
        });
    case Operation::AbortMultipartUpload: return ignoring_body(&abort_multipart_upload);
    default: return nullptr;
    }
}

} // namespace micros3::handlers
