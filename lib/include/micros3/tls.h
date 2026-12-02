#pragma once

// TLS certificate files (design.md, "TLS").
//
// micros3 serves HTTPS on both ports when it is given a PEM certificate and
// an unencrypted PEM private key. They are checked before listening, since
// uSockets only reports that a context could not be made, not why.

#include <string>

namespace micros3::tls {

struct Files {
    std::string cert_file;
    std::string key_file;
};

// Loads the certificate chain and the key with OpenSSL and checks that they
// parse and that the key matches the certificate. Returns an empty string
// when they are usable, or a message saying what is wrong. An encrypted key
// is refused without prompting for a password.
std::string check(const Files &files);

} // namespace micros3::tls
