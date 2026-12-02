#include "micros3/digest.h"

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <zlib.h>

#include <array>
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

namespace {

// Table-driven reflected CRCs: CRC-32C (Castagnoli) and CRC-64/NVME.
template <typename T, T Polynomial> struct ReflectedCrc {
    static const std::array<T, 256> &table() {
        static const std::array<T, 256> t = [] {
            std::array<T, 256> out{};
            for (std::size_t n = 0; n < 256; ++n) {
                T c = static_cast<T>(n);
                for (int k = 0; k < 8; ++k) c = (c & 1) ? static_cast<T>(Polynomial ^ (c >> 1)) : static_cast<T>(c >> 1);
                out[n] = c;
            }
            return out;
        }();
        return t;
    }
    // `crc` is the register (initially all ones, complemented at the end).
    static T update(T crc, const void *data, std::size_t size) {
        const auto &t = table();
        auto *p = static_cast<const std::uint8_t *>(data);
        for (std::size_t i = 0; i < size; ++i) crc = t[(crc ^ p[i]) & 0xff] ^ (crc >> 8);
        return crc;
    }
};

using Crc32c = ReflectedCrc<std::uint32_t, 0x82F63B78u>;
using Crc64Nvme = ReflectedCrc<std::uint64_t, 0x9A6C9329AC4BC9B5ull>;

template <typename T> std::string big_endian(T value) {
    std::string out(sizeof(T), '\0');
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        out[i] = static_cast<char>(value >> (8 * (sizeof(T) - 1 - i)));
    }
    return out;
}

} // namespace

std::string_view checksum_name(ChecksumAlgorithm algorithm) {
    switch (algorithm) {
    case ChecksumAlgorithm::Crc32: return "CRC32";
    case ChecksumAlgorithm::Crc32c: return "CRC32C";
    case ChecksumAlgorithm::Crc64Nvme: return "CRC64NVME";
    case ChecksumAlgorithm::Sha1: return "SHA1";
    case ChecksumAlgorithm::Sha256: return "SHA256";
    }
    return "";
}

std::string_view checksum_header(ChecksumAlgorithm algorithm) {
    switch (algorithm) {
    case ChecksumAlgorithm::Crc32: return "x-amz-checksum-crc32";
    case ChecksumAlgorithm::Crc32c: return "x-amz-checksum-crc32c";
    case ChecksumAlgorithm::Crc64Nvme: return "x-amz-checksum-crc64nvme";
    case ChecksumAlgorithm::Sha1: return "x-amz-checksum-sha1";
    case ChecksumAlgorithm::Sha256: return "x-amz-checksum-sha256";
    }
    return "";
}

std::optional<ChecksumAlgorithm> checksum_from_header(std::string_view name) {
    for (ChecksumAlgorithm algorithm : kChecksumAlgorithms) {
        const std::string_view header = checksum_header(algorithm);
        if (header.size() != name.size()) continue;
        bool same = true;
        for (std::size_t i = 0; i < name.size() && same; ++i) {
            const char c = name[i] >= 'A' && name[i] <= 'Z' ? static_cast<char>(name[i] - 'A' + 'a') : name[i];
            same = c == header[i];
        }
        if (same) return algorithm;
    }
    return std::nullopt;
}

std::size_t checksum_size(ChecksumAlgorithm algorithm) {
    switch (algorithm) {
    case ChecksumAlgorithm::Crc32:
    case ChecksumAlgorithm::Crc32c: return 4;
    case ChecksumAlgorithm::Crc64Nvme: return 8;
    case ChecksumAlgorithm::Sha1: return 20;
    case ChecksumAlgorithm::Sha256: return 32;
    }
    return 0;
}

struct Checksum::State {
    std::uint64_t crc = 0;
    EVP_MD_CTX *ctx = nullptr;
    ~State() { EVP_MD_CTX_free(ctx); }
};

Checksum::Checksum(ChecksumAlgorithm algorithm) : algorithm_(algorithm), state_(std::make_unique<State>()) {
    switch (algorithm) {
    case ChecksumAlgorithm::Crc32: break;
    case ChecksumAlgorithm::Crc32c: state_->crc = 0xFFFFFFFFu; break;
    case ChecksumAlgorithm::Crc64Nvme: state_->crc = ~std::uint64_t{0}; break;
    case ChecksumAlgorithm::Sha1: state_->ctx = new_digest(EVP_sha1(), "SHA-1"); break;
    case ChecksumAlgorithm::Sha256: state_->ctx = new_digest(EVP_sha256(), "SHA-256"); break;
    }
}

Checksum::~Checksum() = default;
Checksum::Checksum(Checksum &&) noexcept = default;
Checksum &Checksum::operator=(Checksum &&) noexcept = default;

void Checksum::update(const void *data, std::size_t size) {
    switch (algorithm_) {
    case ChecksumAlgorithm::Crc32: {
        auto *p = static_cast<const Bytef *>(data);
        std::uint32_t crc = static_cast<std::uint32_t>(state_->crc);
        while (size > 0) {
            const uInt n = size > std::numeric_limits<uInt>::max() ? std::numeric_limits<uInt>::max()
                                                                     : static_cast<uInt>(size);
            crc = static_cast<std::uint32_t>(::crc32(crc, p, n));
            p += n;
            size -= n;
        }
        state_->crc = crc;
        break;
    }
    case ChecksumAlgorithm::Crc32c:
        state_->crc = Crc32c::update(static_cast<std::uint32_t>(state_->crc), data, size);
        break;
    case ChecksumAlgorithm::Crc64Nvme: state_->crc = Crc64Nvme::update(state_->crc, data, size); break;
    case ChecksumAlgorithm::Sha1:
    case ChecksumAlgorithm::Sha256: update_digest(state_->ctx, data, size); break;
    }
}

std::string Checksum::finish() {
    switch (algorithm_) {
    case ChecksumAlgorithm::Crc32: return big_endian(static_cast<std::uint32_t>(state_->crc));
    case ChecksumAlgorithm::Crc32c: return big_endian(static_cast<std::uint32_t>(~state_->crc));
    case ChecksumAlgorithm::Crc64Nvme: return big_endian(~state_->crc);
    case ChecksumAlgorithm::Sha1: {
        const auto d = finish_digest<20>(state_->ctx);
        return std::string(reinterpret_cast<const char *>(d.data()), d.size());
    }
    case ChecksumAlgorithm::Sha256: {
        const auto d = finish_digest<32>(state_->ctx);
        return std::string(reinterpret_cast<const char *>(d.data()), d.size());
    }
    }
    return {};
}

std::string checksum(ChecksumAlgorithm algorithm, std::string_view data) {
    Checksum c(algorithm);
    c.update(data);
    return c.finish();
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
