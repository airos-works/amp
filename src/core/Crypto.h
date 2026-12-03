// The cryptography AirPlay 2 needs, over OpenSSL's libcrypto: SHA-512, HKDF, ChaCha20-Poly1305
// and the client side of SRP-6a as HomeKit's pair-setup uses it (the 3072-bit group of
// RFC 5054, SHA-512). Portable C++.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace amp {
namespace crypto {

using Bytes = std::vector<uint8_t>;

Bytes Random(size_t count);
Bytes Sha512(const Bytes& data);
// HKDF (RFC 5869) with SHA-512.
Bytes HkdfSha512(const Bytes& key, const std::string& salt, const std::string& info, size_t length);

// ChaCha20-Poly1305 (RFC 8439): a 32-byte key, a 12-byte nonce, a 16-byte tag.
// `out` may be `in`. Open returns false when the tag does not match.
bool Seal(const uint8_t* key, const uint8_t* nonce, const uint8_t* aad, size_t aadSize,
    const uint8_t* in, size_t size, uint8_t* out, uint8_t* tag);
bool Open(const uint8_t* key, const uint8_t* nonce, const uint8_t* aad, size_t aadSize,
    const uint8_t* in, size_t size, const uint8_t* tag, uint8_t* out);

// The client of an SRP-6a exchange.
class SrpClient {
public:
    SrpClient(const std::string& user, const std::string& password);
    ~SrpClient();

    // A, padded to the group's size.
    Bytes PublicKey() const;
    // From the server's salt and B: the session key and the proof. False when B is unusable.
    bool Compute(const Bytes& salt, const Bytes& serverKey);
    const Bytes& Proof() const { return fProof; }          // M1
    bool Verify(const Bytes& serverProof) const;            // M2
    const Bytes& SessionKey() const { return fKey; }        // K

    // For the tests: a fixed private value instead of a random one.
    void SetPrivateKey(const Bytes& a);

    // The group, for the tests' server side.
    static Bytes GroupPrime();
    static int GroupGenerator() { return 5; }

private:
    struct Numbers;
    std::unique_ptr<Numbers> fNumbers;
    std::string fUser, fPassword;
    Bytes fProof, fKey, fExpected;
};

} // namespace crypto
} // namespace amp
