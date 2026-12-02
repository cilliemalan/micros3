// TLS: the certificate check (TLS8) and HTTPS listeners (TLS1, TLS2).
//
// Certificates are made here with OpenSSL for each test; nothing is committed.

#include "micros3/server.h"
#include "micros3/tls.h"

#include "temp_dir.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;
using micros3::test::TempDir;

using KeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using CertPtr = std::unique_ptr<X509, decltype(&X509_free)>;

KeyPtr new_key() { return KeyPtr(EVP_EC_gen("P-256"), EVP_PKEY_free); }

// A self-signed certificate for localhost, valid for an hour.
CertPtr self_signed(EVP_PKEY *key) {
    CertPtr cert(X509_new(), X509_free);
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert.get()), 0);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()), 3600);
    X509_set_pubkey(cert.get(), key);
    X509_NAME *name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("localhost"), -1,
                               -1, 0);
    X509_set_issuer_name(cert.get(), name);
    X509_sign(cert.get(), key, EVP_sha256());
    return cert;
}

void write_cert(const fs::path &path, X509 *cert) {
    std::FILE *file = std::fopen(path.c_str(), "w");
    ASSERT_NE(file, nullptr);
    PEM_write_X509(file, cert);
    std::fclose(file);
}

void write_key(const fs::path &path, EVP_PKEY *key, const char *password = nullptr) {
    std::FILE *file = std::fopen(path.c_str(), "w");
    ASSERT_NE(file, nullptr);
    if (password != nullptr) {
        PEM_write_PrivateKey(file, key, EVP_aes_256_cbc(), nullptr, 0, nullptr, const_cast<char *>(password));
    } else {
        PEM_write_PrivateKey(file, key, nullptr, nullptr, 0, nullptr, nullptr);
    }
    std::fclose(file);
}

void write_text(const fs::path &path, const std::string &text) { std::ofstream(path) << text; }

// A matching certificate and key in a temporary directory.
struct CertFiles {
    TempDir dir;
    micros3::tls::Files files;
    CertFiles() {
        KeyPtr key = new_key();
        CertPtr cert = self_signed(key.get());
        files.cert_file = (dir.path() / "cert.pem").string();
        files.key_file = (dir.path() / "key.pem").string();
        write_cert(files.cert_file, cert.get());
        write_key(files.key_file, key.get());
    }
};

} // namespace

TEST(TlsCheck, MatchingCertificateAndKeyPass) {
    CertFiles certs;
    EXPECT_EQ(micros3::tls::check(certs.files), "");
}

TEST(TlsCheck, MissingCertificateIsReported) {
    CertFiles certs;
    certs.files.cert_file = (certs.dir.path() / "missing.pem").string();
    const std::string problem = micros3::tls::check(certs.files);
    EXPECT_NE(problem.find("cannot read TLS certificate file"), std::string::npos) << problem;
    EXPECT_NE(problem.find("missing.pem"), std::string::npos) << problem;
}

TEST(TlsCheck, MissingKeyIsReported) {
    CertFiles certs;
    certs.files.key_file = (certs.dir.path() / "missing.pem").string();
    const std::string problem = micros3::tls::check(certs.files);
    EXPECT_NE(problem.find("cannot read TLS key file"), std::string::npos) << problem;
}

TEST(TlsCheck, CertificateThatDoesNotParseIsReported) {
    CertFiles certs;
    write_text(certs.files.cert_file, "not a certificate\n");
    const std::string problem = micros3::tls::check(certs.files);
    EXPECT_NE(problem.find("is not a usable PEM certificate"), std::string::npos) << problem;
}

TEST(TlsCheck, KeyThatDoesNotParseIsReported) {
    CertFiles certs;
    write_text(certs.files.key_file, "-----BEGIN PRIVATE KEY-----\nAAAA\n-----END PRIVATE KEY-----\n");
    const std::string problem = micros3::tls::check(certs.files);
    EXPECT_NE(problem.find("is not an unencrypted PEM private key"), std::string::npos) << problem;
}

TEST(TlsCheck, MismatchedKeyIsReported) {
    CertFiles certs;
    KeyPtr other = new_key();
    write_key(certs.files.key_file, other.get());
    const std::string problem = micros3::tls::check(certs.files);
    EXPECT_NE(problem.find("does not match the certificate"), std::string::npos) << problem;
    EXPECT_NE(problem.find(certs.files.key_file), std::string::npos) << problem;
}

TEST(TlsCheck, EncryptedKeyIsRefusedWithoutPrompting) {
    CertFiles certs;
    KeyPtr key = new_key();
    CertPtr cert = self_signed(key.get());
    write_cert(certs.files.cert_file, cert.get());
    write_key(certs.files.key_file, key.get(), "secret");
    const std::string problem = micros3::tls::check(certs.files);
    EXPECT_NE(problem.find("is not an unencrypted PEM private key"), std::string::npos) << problem;
}

TEST(TlsCheck, KeyGivenAsCertificateIsRefused) {
    CertFiles certs;
    certs.files.cert_file = certs.files.key_file;
    EXPECT_FALSE(micros3::tls::check(certs.files).empty());
}

namespace {

// A fixed answer, to tell listeners apart.
class NamedService : public micros3::http::Service {
public:
    explicit NamedService(std::string name) : name_(std::move(name)) {}
    std::unique_ptr<micros3::http::Exchange> begin(const micros3::http::Request &) override {
        micros3::http::Response response;
        response.body = name_;
        return std::make_unique<micros3::http::FixedExchange>(response);
    }

private:
    std::string name_;
};

// A two-listener HTTPS server on free ports, run on its own thread.
class TlsServer {
public:
    TlsServer(micros3::http::Service &first, micros3::http::Service &second, const micros3::tls::Files &files)
        : server_({&first, &second}) {
        std::promise<std::vector<int>> bound;
        auto future = bound.get_future();
        thread_ = std::thread([this, &bound, files] {
            server_.run({0, 0}, [&bound](const std::vector<int> &ports) { bound.set_value(ports); }, files);
        });
        ports_ = future.get();
    }
    ~TlsServer() {
        server_.stop();
        thread_.join();
    }
    const std::vector<int> &ports() const { return ports_; }

private:
    micros3::Server server_;
    std::thread thread_;
    std::vector<int> ports_;
};

int connect_to(int port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    EXPECT_GE(fd, 0);
    timeval timeout{5, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    EXPECT_EQ(::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof address), 0);
    return fd;
}

// A TLS client connection that trusts only `cert_file`.
class TlsClient {
public:
    TlsClient(int port, const std::string &cert_file) : fd_(connect_to(port)) {
        context_ = SSL_CTX_new(TLS_client_method());
        SSL_CTX_load_verify_locations(context_, cert_file.c_str(), nullptr);
        SSL_CTX_set_verify(context_, SSL_VERIFY_PEER, nullptr);
        ssl_ = SSL_new(context_);
        SSL_set_fd(ssl_, fd_);
        SSL_set_tlsext_host_name(ssl_, "localhost");
        SSL_set1_host(ssl_, "localhost");
        connected_ = SSL_connect(ssl_) == 1;
    }
    ~TlsClient() {
        SSL_free(ssl_);
        SSL_CTX_free(context_);
        ::close(fd_);
    }
    bool connected() const { return connected_; }

    // Sends a request and reads one response with a body of `body_length` bytes.
    std::string get(const std::string &host, std::size_t body_length) {
        const std::string request = "GET / HTTP/1.1\r\nHost: " + host + "\r\n\r\n";
        if (SSL_write(ssl_, request.data(), static_cast<int>(request.size())) <= 0) return "";
        std::string response;
        char buffer[4096];
        for (;;) {
            const auto end = response.find("\r\n\r\n");
            if (end != std::string::npos && response.size() >= end + 4 + body_length) break;
            const int n = SSL_read(ssl_, buffer, sizeof buffer);
            if (n <= 0) break;
            response.append(buffer, static_cast<std::size_t>(n));
        }
        return response;
    }

private:
    int fd_;
    SSL_CTX *context_ = nullptr;
    SSL *ssl_ = nullptr;
    bool connected_ = false;
};

// Sends `bytes` in plain text and reads until the server closes the connection.
std::string plain_exchange(int port, const std::string &bytes) {
    const int fd = connect_to(port);
    ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
    std::string received;
    char buffer[4096];
    for (;;) {
        const ssize_t n = ::recv(fd, buffer, sizeof buffer, 0);
        if (n <= 0) break;
        received.append(buffer, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return received;
}

std::string body_of(const std::string &response) {
    const auto end = response.find("\r\n\r\n");
    return end == std::string::npos ? "<no response>" : response.substr(end + 4);
}

} // namespace

TEST(TlsServer, BothListenersServeHttps) {
    CertFiles certs;
    NamedService s3("s3"), ui("ui");
    TlsServer server(s3, ui, certs.files);
    ASSERT_NE(server.ports()[0], 0);
    ASSERT_NE(server.ports()[1], 0);
    TlsClient first(server.ports()[0], certs.files.cert_file);
    ASSERT_TRUE(first.connected());
    EXPECT_EQ(body_of(first.get("localhost", 2)), "s3");
    // Keep-alive works over TLS.
    EXPECT_EQ(body_of(first.get("localhost", 2)), "s3");
    TlsClient second(server.ports()[1], certs.files.cert_file);
    ASSERT_TRUE(second.connected());
    EXPECT_EQ(body_of(second.get("localhost", 2)), "ui");
}

TEST(TlsServer, PlainHttpGetsNoHttpResponse) {
    CertFiles certs;
    NamedService s3("s3"), ui("ui");
    TlsServer server(s3, ui, certs.files);
    for (int port : server.ports()) {
        const std::string received =
            plain_exchange(port, "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        EXPECT_EQ(received.rfind("HTTP/", 0), std::string::npos) << received;
    }
}

TEST(TlsServer, FailedHandshakeDoesNotAffectOtherConnections) {
    CertFiles certs;
    NamedService s3("s3"), ui("ui");
    TlsServer server(s3, ui, certs.files);
    const int port = server.ports()[0];

    TlsClient before(port, certs.files.cert_file);
    ASSERT_TRUE(before.connected());
    EXPECT_EQ(body_of(before.get("localhost", 2)), "s3");

    // A stalled connection that sends half a record and waits.
    const int stalled = connect_to(port);
    const char partial[] = {0x16, 0x03, 0x01, 0x02, 0x00, 0x01};
    ::send(stalled, partial, sizeof partial, MSG_NOSIGNAL);
    // Garbage instead of a ClientHello.
    plain_exchange(port, std::string(1024, '\x7f'));
    // A client that does not trust the certificate gives up on the handshake.
    {
        TempDir other_dir;
        KeyPtr other_key = new_key();
        CertPtr other_cert = self_signed(other_key.get());
        const fs::path other = other_dir.path() / "other.pem";
        write_cert(other, other_cert.get());
        TlsClient untrusting(port, other.string());
        EXPECT_FALSE(untrusting.connected());
    }

    EXPECT_EQ(body_of(before.get("localhost", 2)), "s3");
    TlsClient after(port, certs.files.cert_file);
    ASSERT_TRUE(after.connected());
    EXPECT_EQ(body_of(after.get("localhost", 2)), "s3");
    ::close(stalled);
}

TEST(TlsServer, BadCertificateThrowsBeforeListening) {
    CertFiles certs;
    write_text(certs.files.cert_file, "not a certificate\n");
    NamedService s3("s3"), ui("ui");
    micros3::Server server({&s3, &ui});
    bool called = false;
    EXPECT_THROW(server.run({0, 0}, [&called](const std::vector<int> &) { called = true; }, certs.files),
                 std::runtime_error);
    EXPECT_FALSE(called);
}
