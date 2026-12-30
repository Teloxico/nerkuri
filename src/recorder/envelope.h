#pragma once

#include "private_files.h"
#include <array>
#include <string>
#include <vector>
#include <openssl/hpke.h>
#include <openssl/mem.h>
#include <openssl/mldsa.h>
#include <openssl/xwing.h>

namespace rm::recorder::crypto {
using View = std::span<const uint8_t>;
using Bytes = std::vector<uint8_t>;
using Digest = std::array<uint8_t, 48>;
using Signature = std::array<uint8_t, MLDSA65_SIGNATURE_BYTES>;

template<class T> struct Secret {
    T value{};
    Secret() = default;
    Secret(const Secret&) = delete;
    Secret& operator=(const Secret&) = delete;
    ~Secret() { OPENSSL_cleanse(&value, sizeof(value)); }
};

Digest hash(View data);
std::string hex(View data);
std::string enroll(const Path& root, std::string_view password);
class Identity {
public:
    Identity(const Path& root, std::string_view expectedPin);
    Digest pin;
    void checkPin(const Path& root) const;
    void verify(View message, View signature) const;
    Bytes seal(View context, View plaintext) const;
    bssl::ScopedEVP_HPKE_KEY unlock(const Path& root, std::string_view password) const;
private:
    std::array<uint8_t, XWING_PUBLIC_KEY_BYTES> recipient_{};
    MLDSA65_public_key verifier_{};
};

class Signer {
public:
    explicit Signer(const Path& root);
    Signature sign(View message) const;
private:
    Secret<MLDSA65_private_key> signing_;
};
void open(const EVP_HPKE_KEY* key, View context, View ciphertext, Bytes& plaintext);
} // namespace rm::recorder::crypto
