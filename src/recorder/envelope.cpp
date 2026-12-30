#include "envelope.h"
#include <argon2.h>
#include <openssl/aead.h>
#include <openssl/bytestring.h>
#include <openssl/rand.h>
#include <openssl/sha2.h>
#include <algorithm>
#include <stdexcept>

namespace rm::recorder::crypto {
namespace {
// v1 pins both the public encryption key and the independent signing identity.
// The labels, algorithm suite and password work factors are format constants.
constexpr std::string_view version = "ResourceRecorder-XWing-v1";
constexpr size_t saltSize = 16, nonceSize = 12, tagSize = 16;
using Enrollment = std::array<uint8_t, version.size()+XWING_PUBLIC_KEY_BYTES+MLDSA65_PUBLIC_KEY_BYTES>;
using Wrapped = std::array<uint8_t, saltSize+nonceSize+XWING_PRIVATE_KEY_BYTES+tagSize>;
constexpr size_t offset = saltSize + nonceSize;
void require(bool ok) {
    if (!ok) throw std::runtime_error("cryptographic operation or authentication failed");
}

bssl::UniquePtr<EVP_AEAD_CTX> passwordKey(std::string_view password, const Wrapped& box) {
    Secret<std::array<uint8_t, 32>> key;
    require(argon2id_hash_raw(3, 65536, 4, password.data(), password.size(), box.data(), saltSize,
                              key.value.data(), key.value.size()) == ARGON2_OK);
    bssl::UniquePtr<EVP_AEAD_CTX> ctx(EVP_AEAD_CTX_new(EVP_aead_aes_256_gcm(), key.value.data(),
                                                     key.value.size(), tagSize));
    require(ctx != nullptr);
    return ctx;
}
} // namespace

Digest hash(View data) {
    Digest digest{};
    require(SHA384(data.data(), data.size(), digest.data()) != nullptr);
    return digest;
}

std::string hex(View data) {
    constexpr char chars[] = "0123456789abcdef";
    std::string result;
    result.reserve(data.size()*2);
    for (auto b : data) {
        result += chars[b >> 4];
        result += chars[b & 15];
    }
    return result;
}

std::string enroll(const Path& root, std::string_view password) {
    if (password.size() < 12 || password.size() > 1024)
        throw std::runtime_error("choose a strong passphrase of 12 to 1024 UTF-8 bytes");
    Enrollment enrollment{};
    std::copy(version.begin(), version.end(), enrollment.begin());
    auto* recipient = enrollment.data()+version.size();
    bssl::ScopedEVP_HPKE_KEY key;
    size_t n{};
    require(EVP_HPKE_KEY_generate(key.get(), EVP_hpke_xwing()));
    require(EVP_HPKE_KEY_public_key(key.get(), recipient, &n, XWING_PUBLIC_KEY_BYTES)
            && n == XWING_PUBLIC_KEY_BYTES);
    Secret<std::array<uint8_t, XWING_PRIVATE_KEY_BYTES>> reader;
    require(EVP_HPKE_KEY_private_key(key.get(), reader.value.data(), &n, reader.value.size())
            && n == reader.value.size());
    Secret<MLDSA65_private_key> signer;
    Secret<std::array<uint8_t, MLDSA_SEED_BYTES>> seed;
    require(MLDSA65_generate_key(recipient + XWING_PUBLIC_KEY_BYTES, seed.value.data(), &signer.value));
    const auto pin = hash(enrollment);
    Wrapped box{};
    require(RAND_bytes(box.data(), offset));
    auto ctx = passwordKey(password, box);
    require(EVP_AEAD_CTX_seal(ctx.get(), box.data()+offset, &n, box.size()-offset,
                               box.data()+saltSize, nonceSize, reader.value.data(), reader.value.size(),
                               pin.data(), pin.size()) && n == box.size()-offset);

    createVault(root);
    saveFile(root / "reader.key", box);
    saveFile(root / "writer.key", seed.value);
    saveFile(root / "public.keys", enrollment);
    saveFile(root / "writer.lock", {});
    return hex(pin);
}

Identity::Identity(const Path& root, std::string_view expectedPin) {
    checkVault(root);
    Enrollment data{};
    readFile(root / "public.keys", data);
    pin = hash(data);
    if (hex(pin) != expectedPin || !std::equal(version.begin(), version.end(), data.begin()))
        throw std::runtime_error("vault recipient or signing identity mismatch");
    std::copy_n(data.begin()+version.size(), recipient_.size(), recipient_.begin());
    CBS encoded;
    CBS_init(&encoded, data.data()+version.size()+recipient_.size(), MLDSA65_PUBLIC_KEY_BYTES);
    require(MLDSA65_parse_public_key(&verifier_, &encoded) && CBS_len(&encoded) == 0);
}

void Identity::checkPin(const Path& root) const {
    Enrollment data{};
    readFile(root / "public.keys", data);
    if (hash(data) != pin) throw std::runtime_error("enrollment changed during recording");
}

Signer::Signer(const Path& root) {
    Secret<std::array<uint8_t, MLDSA_SEED_BYTES>> seed;
    readFile(root / "writer.key", seed.value);
    require(MLDSA65_private_key_from_seed(&signing_.value, seed.value.data(), seed.value.size()));
}

Signature Signer::sign(View msg) const {
    Signature sig{};
    require(MLDSA65_sign(sig.data(), &signing_.value, msg.data(), msg.size(), nullptr, 0));
    return sig;
}
void Identity::verify(View msg, View sig) const {
    require(sig.size() == MLDSA65_SIGNATURE_BYTES &&
            MLDSA65_verify(&verifier_, sig.data(), sig.size(), msg.data(), msg.size(), nullptr, 0));
}

bssl::ScopedEVP_HPKE_KEY Identity::unlock(const Path& root, std::string_view password) const {
    Wrapped box{};
    readFile(root / "reader.key", box);
    auto ctx = passwordKey(password, box);
    Secret<std::array<uint8_t, XWING_PRIVATE_KEY_BYTES>> secret;
    size_t n{};
    if (!EVP_AEAD_CTX_open(ctx.get(), secret.value.data(), &n, secret.value.size(),
                           box.data()+saltSize, nonceSize, box.data()+offset, box.size()-offset,
                           pin.data(), pin.size()) || n != secret.value.size())
        throw std::runtime_error("password or protected reader key rejected");
    bssl::ScopedEVP_HPKE_KEY key;
    require(EVP_HPKE_KEY_init(key.get(), EVP_hpke_xwing(), secret.value.data(), secret.value.size()));
    decltype(recipient_) pub{};
    require(EVP_HPKE_KEY_public_key(key.get(), pub.data(), &n, pub.size()) &&
            n == pub.size() && pub == recipient_);
    return key;
}

Bytes Identity::seal(View context, View plaintext) const {
    constexpr size_t enc = XWING_CIPHERTEXT_BYTES;
    Bytes out(enc+plaintext.size()+tagSize);
    size_t count{};
    bssl::ScopedEVP_HPKE_CTX ctx;
    require(EVP_HPKE_CTX_setup_sender(ctx.get(), out.data(), &count, enc, EVP_hpke_xwing(),
                                       EVP_hpke_hkdf_sha256(), EVP_hpke_aes_256_gcm(),
                                       recipient_.data(), recipient_.size(),
                                       context.data(), context.size()) && count == enc);
    require(EVP_HPKE_CTX_seal(ctx.get(), out.data()+enc, &count, out.size()-enc,
                               plaintext.data(), plaintext.size(), nullptr, 0) &&
            count == out.size()-enc);
    return out;
}

void open(const EVP_HPKE_KEY* key, View context, View ciphertext, Bytes& plaintext) {
    constexpr size_t enc = XWING_CIPHERTEXT_BYTES;
    require(ciphertext.size() > enc+tagSize);
    bssl::ScopedEVP_HPKE_CTX ctx;
    require(EVP_HPKE_CTX_setup_recipient(ctx.get(), key, EVP_hpke_hkdf_sha256(),
                                          EVP_hpke_aes_256_gcm(), ciphertext.data(), enc,
                                          context.data(), context.size()));
    plaintext.resize(ciphertext.size()-enc-tagSize);
    size_t count{};
    require(EVP_HPKE_CTX_open(ctx.get(), plaintext.data(), &count, plaintext.size(),
                               ciphertext.data()+enc, ciphertext.size()-enc, nullptr, 0)
            && count == plaintext.size());
}
} // namespace rm::recorder::crypto
