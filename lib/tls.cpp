#include "micros3/tls.h"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>

namespace micros3::tls {

namespace {

// Refuses to decrypt a key: there is no key password (TLS6), and OpenSSL's
// default would prompt on the terminal.
int no_password(char *, int, int, void *) { return 0; }

// The reason from OpenSSL's error queue, then clears the queue.
std::string openssl_reason() {
    std::string reason;
    unsigned long code = 0;
    while ((code = ERR_get_error()) != 0) {
        if (reason.empty()) {
            const char *text = ERR_reason_error_string(code);
            reason = text != nullptr ? text : "error code " + std::to_string(code);
        }
    }
    return reason.empty() ? "unknown error" : reason;
}

// Empty when `path` can be opened for reading, otherwise why not.
std::string unreadable(const std::string &path) {
    std::FILE *file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) return std::strerror(errno);
    std::fclose(file);
    return {};
}

} // namespace

std::string check(const Files &files) {
    for (const auto &[what, path] : {std::pair{"certificate", &files.cert_file}, std::pair{"key", &files.key_file}}) {
        if (std::string why = unreadable(*path); !why.empty()) {
            return std::string("cannot read TLS ") + what + " file " + *path + ": " + why;
        }
    }
    ERR_clear_error();
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    if (!context) return "cannot create a TLS context: " + openssl_reason();
    SSL_CTX_set_default_passwd_cb(context.get(), no_password);
    if (SSL_CTX_use_certificate_chain_file(context.get(), files.cert_file.c_str()) != 1) {
        return "TLS certificate file " + files.cert_file + " is not a usable PEM certificate: " + openssl_reason();
    }
    // Parsed on its own first, so a key that does not parse and one that does
    // not match the certificate get different messages.
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(nullptr, EVP_PKEY_free);
    if (std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_file(files.key_file.c_str(), "r"), BIO_free); bio) {
        key.reset(PEM_read_bio_PrivateKey(bio.get(), nullptr, no_password, nullptr));
    }
    if (!key) {
        return "TLS key file " + files.key_file + " is not an unencrypted PEM private key: " + openssl_reason();
    }
    if (SSL_CTX_use_PrivateKey(context.get(), key.get()) != 1 || SSL_CTX_check_private_key(context.get()) != 1) {
        return "TLS key file " + files.key_file + " does not match the certificate in " + files.cert_file + ": " +
               openssl_reason();
    }
    return {};
}

} // namespace micros3::tls
