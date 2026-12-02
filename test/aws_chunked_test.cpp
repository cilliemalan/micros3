// The aws-chunked decoder (aws_chunked.h) and chunk signatures (sigv4.h).

#include "micros3/aws_chunked.h"
#include "micros3/sigv4.h"

#include "aws_chunked_encode.h"

#include <gtest/gtest.h>

#include <string>
#include <variant>

namespace {

namespace sigv4 = micros3::sigv4;
namespace digest = micros3::digest;
using micros3::aws_chunked::Decoder;
using micros3::http::Request;

// The example in https://docs.aws.amazon.com/AmazonS3/latest/API/sigv4-streaming.html:
// 66,560 bytes of `a` in a 65,536-byte chunk and a 1,024-byte one.
const sigv4::Credentials kExample{"AKIAIOSFODNN7EXAMPLE", "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY"};

// A request with the example's headers.
Request example_request() {
    Request request;
    request.method = "PUT";
    request.path = "/examplebucket/chunkObject.txt";
    request.headers = {{"host", "s3.amazonaws.com"},
                       {"x-amz-date", "20130524T000000Z"},
                       {"x-amz-storage-class", "REDUCED_REDUNDANCY"},
                       {"x-amz-content-sha256", std::string(sigv4::kStreamingSigned)},
                       {"content-encoding", "aws-chunked"},
                       {"x-amz-decoded-content-length", "66560"},
                       {"content-length", "66824"}};
    return request;
}

TEST(AwsChunked, AwsExampleChunkSignatures) {
    sigv4::Streaming streaming;
    streaming.signed_chunks = true;
    streaming.key = sigv4::signing_key(kExample.secret_access_key, "20130524", "us-east-1", "s3");
    streaming.amz_date = "20130524T000000Z";
    streaming.scope = "20130524/us-east-1/s3/aws4_request";
    const std::string seed = "4f232c4386841ef735655705268965c44a0e4690baa4adea153f7db9fa80a0a9";
    const std::string first = sigv4::chunk_signature(streaming, seed, digest::sha256(std::string(65536, 'a')));
    EXPECT_EQ(first, "ad80c730a21e5b8d04586a2213dd63b9a0e99e0e2307b0ade35a65485a288648");
    const std::string second = sigv4::chunk_signature(streaming, first, digest::sha256(std::string(1024, 'a')));
    EXPECT_EQ(second, "0055627c9e194cb4542bae2aa5492e3c1575bbb81b612b7d234b86a503ef5497");
    const std::string last = sigv4::chunk_signature(streaming, second, digest::sha256(""));
    EXPECT_EQ(last, "b6c6ea8a5354eaf15b3cb7646744f4275b71ea724fed81ceb9323e279d449df9");

    // The whole example body decodes, and its length matches the example's
    // Content-Length.
    streaming.seed_signature = seed;
    const std::string body = micros3::test::aws_chunked(std::string(66560, 'a'), streaming, 65536);
    EXPECT_EQ(body.size(), 66824u);
    Decoder decoder(streaming);
    std::string decoded;
    EXPECT_FALSE(decoder.feed(body, [&](std::string_view d) { decoded += d; }));
    EXPECT_FALSE(decoder.finish());
    EXPECT_EQ(decoded, std::string(66560, 'a'));
}

TEST(AwsChunked, AuthenticateReturnsStreamingContext) {
    const sigv4::Credentials credentials{"test", "test"};
    for (std::string_view mode :
         {sigv4::kStreamingSigned, sigv4::kStreamingSignedTrailer, sigv4::kStreamingUnsignedTrailer}) {
        Request request = example_request();
        for (auto &[name, value] : request.headers) {
            if (name == "x-amz-content-sha256") value = mode;
        }
        request.headers.emplace_back(
            "authorization", sigv4::authorization_header(request, credentials, "eu-west-1",
                                                         {"host", "x-amz-content-sha256", "x-amz-date"}));
        const auto result = sigv4::authenticate(request, credentials);
        ASSERT_TRUE(std::holds_alternative<sigv4::PayloadCheck>(result)) << mode;
        const auto &check = std::get<sigv4::PayloadCheck>(result);
        EXPECT_FALSE(check.expected);
        ASSERT_TRUE(check.streaming);
        EXPECT_EQ(check.streaming->signed_chunks, mode != sigv4::kStreamingUnsignedTrailer) << mode;
        EXPECT_EQ(check.streaming->trailer, mode != sigv4::kStreamingSigned) << mode;
        if (check.streaming->signed_chunks) {
            const std::string authorization(request.header("authorization").value());
            EXPECT_EQ(check.streaming->seed_signature, authorization.substr(authorization.rfind('=') + 1));
            EXPECT_EQ(check.streaming->scope, "20130524/eu-west-1/s3/aws4_request");
            EXPECT_EQ(check.streaming->amz_date, "20130524T000000Z");
        }
    }
}

sigv4::Streaming streaming(bool signed_chunks, bool trailer) {
    sigv4::Streaming s;
    s.signed_chunks = signed_chunks;
    s.trailer = trailer;
    if (signed_chunks) {
        s.key = sigv4::signing_key("test", "20261120", "us-east-1", "s3");
        s.amz_date = "20261120T101500Z";
        s.scope = "20261120/us-east-1/s3/aws4_request";
        s.seed_signature = std::string(64, 'e');
    }
    return s;
}

struct Decoded {
    std::optional<micros3::S3Error> error;
    std::string data;
    micros3::http::Headers trailers;
};

// Decodes `body`, fed `step` bytes at a time (0: all at once).
Decoded decode(const sigv4::Streaming &s, const std::string &body, std::size_t step = 0) {
    Decoder decoder(s);
    Decoded out;
    const auto sink = [&](std::string_view d) { out.data += d; };
    if (step == 0) step = body.size() + 1;
    for (std::size_t at = 0; at < body.size() && !out.error; at += step) {
        out.error = decoder.feed(std::string_view(body).substr(at, step), sink);
    }
    if (!out.error) out.error = decoder.finish();
    out.trailers = decoder.trailers();
    if (!out.error) EXPECT_EQ(decoder.decoded_length(), out.data.size());
    return out;
}

std::string code(const Decoded &d) { return d.error ? d.error->code : "OK"; }

TEST(AwsChunked, DecodesEveryModeInAnySplit) {
    std::string content;
    for (int i = 0; i < 1000; ++i) content += static_cast<char>(i * 7);
    const micros3::http::Headers trailers = {{"x-amz-checksum-crc32", "AAAAAA=="}};
    for (const auto &[signed_chunks, trailer] : {std::pair{true, false}, {true, true}, {false, true}}) {
        const sigv4::Streaming s = streaming(signed_chunks, trailer);
        for (const std::string &data : {content, std::string()}) {
            const std::string body = micros3::test::aws_chunked(data, s, 300, trailers);
            for (std::size_t step : {std::size_t{0}, std::size_t{1}, std::size_t{7}, std::size_t{301}}) {
                const Decoded d = decode(s, body, step);
                EXPECT_EQ(code(d), "OK") << signed_chunks << trailer << step;
                EXPECT_EQ(d.data, data);
                EXPECT_EQ(d.trailers, trailer ? trailers : micros3::http::Headers{});
            }
        }
    }
}

TEST(AwsChunked, UnsignedChunksMayCarryExtensionsAndUpperCaseHex) {
    const sigv4::Streaming s = streaming(false, true);
    const Decoded d = decode(s, "A;ext=1\r\n0123456789\r\n0\r\nX-Amz-Checksum-CRC32 : AAAAAA== \r\n\r\n");
    EXPECT_EQ(code(d), "OK");
    EXPECT_EQ(d.data, "0123456789");
    EXPECT_EQ(d.trailers, (micros3::http::Headers{{"x-amz-checksum-crc32", "AAAAAA=="}}));
}

TEST(AwsChunked, RejectsBadSignatures) {
    const sigv4::Streaming s = streaming(true, true);
    const micros3::http::Headers trailers = {{"x-amz-checksum-crc32", "AAAAAA=="}};
    const std::string body = micros3::test::aws_chunked("hello world", s, 4, trailers);

    // Altered data, a different seed, and an altered trailer.
    std::string altered = body;
    altered[altered.find("\r\n") + 2] = 'j';
    EXPECT_EQ(code(decode(s, altered)), "SignatureDoesNotMatch");
    sigv4::Streaming other = s;
    other.seed_signature = std::string(64, 'f');
    EXPECT_EQ(code(decode(other, body)), "SignatureDoesNotMatch");
    altered = body;
    altered.replace(altered.find("AAAAAA=="), 8, "AAAAAB==");
    EXPECT_EQ(code(decode(s, altered)), "SignatureDoesNotMatch");

    // Chunks reordered: each is signed after the one before it.
    const std::string a = micros3::test::aws_chunked("abcdefgh", s, 4, trailers);
    const std::size_t second = a.find("\r\n", a.find("\r\n") + 2) + 2;
    const std::size_t third = a.find("\r\n", a.find("\r\n", second) + 2) + 2;
    const std::string swapped = a.substr(second, third - second) + a.substr(0, second) + a.substr(third);
    EXPECT_EQ(code(decode(s, swapped)), "SignatureDoesNotMatch");

    // A signed trailer needs its signature.
    altered = body.substr(0, body.find("x-amz-trailer-signature")) + "\r\n";
    EXPECT_EQ(code(decode(s, altered)), "MalformedTrailerError");
    // Signed chunks need theirs.
    EXPECT_EQ(code(decode(s, "5\r\nhello\r\n0\r\n\r\n")), "InvalidRequest");
}

TEST(AwsChunked, RejectsMalformedBodies) {
    const sigv4::Streaming unsigned_trailer = streaming(false, true);
    for (const char *body : {
             "5\r\nhello!\r\n0\r\n\r\n",     // data longer than its size
             "5\nhello\r\n0\r\n\r\n",         // bare LF
             "x\r\nhello\r\n0\r\n\r\n",       // not hex
             "\r\n",                          // no size
             "11111111111111111\r\n",         // more than 64 bits
             "0\r\n\r\nextra",                // data after the end
         }) {
        EXPECT_EQ(code(decode(unsigned_trailer, body)), "InvalidRequest") << body;
    }
    for (const char *body : {"5\r\nhel", "5\r\nhello\r\n", "0\r\n", "0\r\nx-amz-checksum-crc32:AAAAAA==\r\n"}) {
        EXPECT_EQ(code(decode(unsigned_trailer, body)), "IncompleteBody") << body;
    }
    EXPECT_EQ(code(decode(unsigned_trailer, "0\r\nno colon\r\n\r\n")), "MalformedTrailerError");
    EXPECT_EQ(code(decode(unsigned_trailer, "0\r\n" + std::string(5000, 'a') + "\r\n\r\n")),
              "MalformedTrailerError");
    // No trailer without -TRAILER, and no trailer signature on unsigned chunks.
    EXPECT_EQ(code(decode(streaming(true, false),
                          micros3::test::aws_chunked("", streaming(true, true), 1, {{"x-amz-checksum-crc32", "AAAAAA=="}}))),
              "MalformedTrailerError");
    EXPECT_EQ(code(decode(unsigned_trailer, "0\r\nx-amz-trailer-signature:" + std::string(64, 'a') + "\r\n\r\n")),
              "MalformedTrailerError");
}

TEST(AwsChunked, StoredContentEncodingDropsAwsChunked) {
    using micros3::aws_chunked::stored_content_encoding;
    EXPECT_EQ(stored_content_encoding("aws-chunked"), std::nullopt);
    EXPECT_EQ(stored_content_encoding("AWS-Chunked, "), std::nullopt);
    EXPECT_EQ(stored_content_encoding("aws-chunked,gzip"), "gzip");
    EXPECT_EQ(stored_content_encoding("gzip, aws-chunked, br"), "gzip,br");
    EXPECT_EQ(stored_content_encoding("gzip"), "gzip");
}

} // namespace
