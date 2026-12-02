#include "micros3/digest.h"

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <zlib.h>

#include <limits>
#include <stdexcept>

namespace micros3::digest {

namespace {

// One streaming EVP digest. Md5 and Sha256 differ only in the algorithm.
EVP_MD_CTX *new_digest(const EVP_MD *md, const char *name) {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (ctx == nullptr || EVP_DigestInit_ex(ctx, md, nullptr) != 1) {
        EVP_MD_CTX_free(ctx);
        throw std::runtime_error(std::string("EVP_DigestInit_ex failed for ") + name);
    }
    return ctx;
}

void update_digest(EVP_MD_CTX *ctx, const void *data, std::size_t size) {
    if (size != 0 && EVP_DigestUpdate(ctx, data, size) != 1) {
        throw std::runtime_error("EVP_DigestUpdate failed");
    }
}

template <std::size_t N> std::array<std::uint8_t, N> finish_digest(EVP_MD_CTX *ctx) {
    std::array<std::uint8_t, N> out{};
    unsigned int written = 0;
    if (EVP_DigestFinal_ex(ctx, out.data(), &written) != 1 || written != N) {
        throw std::runtime_error("EVP_DigestFinal_ex failed");
    }
    return out;
}

} // namespace

struct Md5::State {
    EVP_MD_CTX *ctx;
};

Md5::Md5() : state_(std::make_unique<State>(State{new_digest(EVP_md5(), "MD5")})) {}

Md5::~Md5() {
    EVP_MD_CTX_free(state_->ctx);
}

void Md5::update(const void *data, std::size_t size) {
    update_digest(state_->ctx, data, size);
}

Md5Digest Md5::finish() {
    return finish_digest<16>(state_->ctx);
}

struct Sha256::State {
    EVP_MD_CTX *ctx;
};

Sha256::Sha256() : state_(std::make_unique<State>(State{new_digest(EVP_sha256(), "SHA-256")})) {}

Sha256::~Sha256() {
    EVP_MD_CTX_free(state_->ctx);
}

void Sha256::update(const void *data, std::size_t size) {
    update_digest(state_->ctx, data, size);
}

Sha256Digest Sha256::finish() {
    return finish_digest<32>(state_->ctx);
}

void Crc32::update(const void *data, std::size_t size) {
    auto *p = static_cast<const Bytef *>(data);
    while (size > 0) {
        uInt chunk = size > std::numeric_limits<uInt>::max()
                         ? std::numeric_limits<uInt>::max()
                         : static_cast<uInt>(size);
        crc_ = static_cast<std::uint32_t>(::crc32(crc_, p, chunk));
        p += chunk;
        size -= chunk;
    }
}

std::array<std::uint8_t, 4> Crc32::bytes() const {
    return {static_cast<std::uint8_t>(crc_ >> 24), static_cast<std::uint8_t>(crc_ >> 16),
            static_cast<std::uint8_t>(crc_ >> 8), static_cast<std::uint8_t>(crc_)};
}

Md5Digest md5(std::string_view data) {
    Md5 h;
    h.update(data);
    return h.finish();
}

Sha256Digest sha256(std::string_view data) {
    Sha256 h;
    h.update(data);
    return h.finish();
}

std::uint32_t crc32(std::string_view data) {
    Crc32 c;
    c.update(data);
    return c.value();
}

Sha256Digest hmac_sha256(std::string_view key, std::string_view data) {
    Sha256Digest out{};
    unsigned int written = 0;
    // HMAC() with a null key pointer would use a static buffer; an empty key
    // still needs a valid pointer.
    static const unsigned char empty = 0;
    const void *key_data = key.empty() ? static_cast<const void *>(&empty) : key.data();
    if (key.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        HMAC(EVP_sha256(), key_data, static_cast<int>(key.size()),
             reinterpret_cast<const unsigned char *>(data.data()), data.size(), out.data(),
             &written) == nullptr ||
        written != out.size()) {
        throw std::runtime_error("HMAC-SHA256 failed");
    }
    return out;
}

std::string hex(const void *data, std::size_t size) {
    static constexpr char digits[] = "0123456789abcdef";
    auto *p = static_cast<const std::uint8_t *>(data);
    std::string out;
    out.reserve(size * 2);
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(digits[p[i] >> 4]);
        out.push_back(digits[p[i] & 0x0f]);
    }
    return out;
}

std::string base64_encode(const void *data, std::size_t size) {
    // EVP_EncodeBlock takes an int length, so encode in chunks that are a
    // multiple of 3 bytes, which concatenate with no padding inside. Each call
    // also writes a NUL after its output, hence the extra byte.
    constexpr std::size_t chunk = 3 * 1024 * 1024;
    auto *p = static_cast<const unsigned char *>(data);
    std::string out(4 * ((size + 2) / 3) + 1, '\0');
    std::size_t at = 0;
    while (size > 0) {
        std::size_t n = size < chunk ? size : chunk;
        int written = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(&out[at]), p,
                                      static_cast<int>(n));
        if (written < 0) {
            throw std::runtime_error("EVP_EncodeBlock failed");
        }
        at += static_cast<std::size_t>(written);
        p += n;
        size -= n;
    }
    out.resize(at);
    return out;
}

std::optional<std::string> base64_decode(std::string_view encoded) {
    // EVP_DecodeBlock skips leading and trailing whitespace and returns the
    // padding as zero bytes. S3 headers must be exact, so require a padded
    // multiple of 4 from the base64 alphabet, with `=` only as the last one or
    // two characters, before decoding.
    if (encoded.size() % 4 != 0) {
        return std::nullopt;
    }
    std::size_t padding = 0;
    if (!encoded.empty() && encoded.back() == '=') {
        padding = encoded.size() >= 2 && encoded[encoded.size() - 2] == '=' ? 2 : 1;
    }
    for (std::size_t i = 0; i < encoded.size() - padding; ++i) {
        char c = encoded[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '+' || c == '/';
        if (!ok) {
            return std::nullopt;
        }
    }
    if (encoded.empty()) {
        return std::string();
    }
    if (encoded.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return std::nullopt;
    }
    std::string out(encoded.size() / 4 * 3, '\0');
    int written = EVP_DecodeBlock(reinterpret_cast<unsigned char *>(out.data()),
                                  reinterpret_cast<const unsigned char *>(encoded.data()),
                                  static_cast<int>(encoded.size()));
    if (written < 0 || static_cast<std::size_t>(written) != out.size()) {
        return std::nullopt;
    }
    out.resize(out.size() - padding);
    return out;
}

} // namespace micros3::digest
