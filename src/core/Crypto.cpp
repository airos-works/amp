#include "Crypto.h"
#include <cstring>
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

namespace amp {
namespace crypto {

namespace {

Bytes ToBytes(const BIGNUM* number, size_t padTo = 0)
{
    size_t size = (size_t)BN_num_bytes(number);
    Bytes out(std::max(size, padTo));
    BN_bn2bin(number, out.data() + (out.size() - size));
    return out;
}

BIGNUM* FromBytes(const Bytes& bytes)
{
    return BN_bin2bn(bytes.data(), (int)bytes.size(), nullptr);
}

Bytes Hash(std::initializer_list<const Bytes*> parts)
{
    Bytes out(64);
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    EVP_DigestInit_ex(context, EVP_sha512(), nullptr);
    for (const Bytes* part : parts)
        EVP_DigestUpdate(context, part->data(), part->size());
    unsigned int size = 0;
    EVP_DigestFinal_ex(context, out.data(), &size);
    EVP_MD_CTX_free(context);
    return out;
}

Bytes Text(const std::string& text)
{
    return Bytes(text.begin(), text.end());
}

} // namespace

Bytes Random(size_t count)
{
    Bytes out(count);
    if (RAND_bytes(out.data(), (int)count) != 1) {
        // never seen; still better than zeros
        for (size_t i = 0; i < count; i++)
            out[i] = (uint8_t)(rand() >> 7);
    }
    return out;
}

Bytes Sha512(const Bytes& data)
{
    return Hash({&data});
}

Bytes HkdfSha512(const Bytes& key, const std::string& salt, const std::string& info, size_t length)
{
    unsigned char prk[64];
    unsigned int prkSize = 0;
    HMAC(EVP_sha512(), salt.data(), (int)salt.size(), key.data(), key.size(), prk, &prkSize);
    Bytes out;
    Bytes block;
    uint8_t counter = 1;
    while (out.size() < length) {
        Bytes input = block;
        input.insert(input.end(), info.begin(), info.end());
        input.push_back(counter++);
        unsigned char digest[64];
        unsigned int digestSize = 0;
        HMAC(EVP_sha512(), prk, (int)prkSize, input.data(), input.size(), digest, &digestSize);
        block.assign(digest, digest + digestSize);
        out.insert(out.end(), block.begin(), block.end());
    }
    out.resize(length);
    return out;
}

bool Seal(const uint8_t* key, const uint8_t* nonce, const uint8_t* aad, size_t aadSize,
    const uint8_t* in, size_t size, uint8_t* out, uint8_t* tag)
{
    EVP_CIPHER_CTX* context = EVP_CIPHER_CTX_new();
    int length = 0;
    bool ok = EVP_EncryptInit_ex(context, EVP_chacha20_poly1305(), nullptr, nullptr, nullptr) == 1
        && EVP_CIPHER_CTX_ctrl(context, EVP_CTRL_AEAD_SET_IVLEN, 12, nullptr) == 1
        && EVP_EncryptInit_ex(context, nullptr, nullptr, key, nonce) == 1
        && (aadSize == 0 || EVP_EncryptUpdate(context, nullptr, &length, aad, (int)aadSize) == 1)
        && EVP_EncryptUpdate(context, out, &length, in, (int)size) == 1
        && EVP_EncryptFinal_ex(context, out + length, &length) == 1
        && EVP_CIPHER_CTX_ctrl(context, EVP_CTRL_AEAD_GET_TAG, 16, tag) == 1;
    EVP_CIPHER_CTX_free(context);
    return ok;
}

bool Open(const uint8_t* key, const uint8_t* nonce, const uint8_t* aad, size_t aadSize,
    const uint8_t* in, size_t size, const uint8_t* tag, uint8_t* out)
{
    EVP_CIPHER_CTX* context = EVP_CIPHER_CTX_new();
    int length = 0;
    uint8_t expected[16];
    memcpy(expected, tag, 16);
    bool ok = EVP_DecryptInit_ex(context, EVP_chacha20_poly1305(), nullptr, nullptr, nullptr) == 1
        && EVP_CIPHER_CTX_ctrl(context, EVP_CTRL_AEAD_SET_IVLEN, 12, nullptr) == 1
        && EVP_DecryptInit_ex(context, nullptr, nullptr, key, nonce) == 1
        && (aadSize == 0 || EVP_DecryptUpdate(context, nullptr, &length, aad, (int)aadSize) == 1)
        && EVP_DecryptUpdate(context, out, &length, in, (int)size) == 1
        && EVP_CIPHER_CTX_ctrl(context, EVP_CTRL_AEAD_SET_TAG, 16, expected) == 1
        && EVP_DecryptFinal_ex(context, out + length, &length) == 1;
    EVP_CIPHER_CTX_free(context);
    return ok;
}

// #pragma mark - SRP

struct SrpClient::Numbers {
    BN_CTX* context = BN_CTX_new();
    BIGNUM* N = BN_get_rfc3526_prime_3072(nullptr);   // the RFC 5054 3072-bit group
    BIGNUM* g = BN_new();
    BIGNUM* a = BN_new();
    BIGNUM* A = BN_new();

    Numbers()
    {
        BN_set_word(g, (BN_ULONG)GroupGenerator());
    }
    ~Numbers()
    {
        BN_free(N);
        BN_free(g);
        BN_clear_free(a);
        BN_free(A);
        BN_CTX_free(context);
    }
    size_t Size() const { return (size_t)BN_num_bytes(N); }
    void SetA(const Bytes& value)
    {
        BN_bin2bn(value.data(), (int)value.size(), a);
        BN_mod_exp(A, g, a, N, context);
    }
};

SrpClient::SrpClient(const std::string& user, const std::string& password)
    : fNumbers(new Numbers()), fUser(user), fPassword(password)
{
    fNumbers->SetA(Random(32));
}

SrpClient::~SrpClient() = default;

void SrpClient::SetPrivateKey(const Bytes& a)
{
    fNumbers->SetA(a);
}

Bytes SrpClient::GroupPrime()
{
    BIGNUM* N = BN_get_rfc3526_prime_3072(nullptr);
    Bytes out = ToBytes(N);
    BN_free(N);
    return out;
}

Bytes SrpClient::PublicKey() const
{
    return ToBytes(fNumbers->A, fNumbers->Size());
}

bool SrpClient::Compute(const Bytes& salt, const Bytes& serverKey)
{
    Numbers& n = *fNumbers;
    size_t size = n.Size();
    BIGNUM* B = FromBytes(serverKey);
    BIGNUM* check = BN_new();
    BN_mod(check, B, n.N, n.context);
    bool ok = !BN_is_zero(check);
    BN_free(check);
    if (!ok) {
        BN_free(B);
        return false;
    }
    Bytes NBytes = ToBytes(n.N);
    Bytes gPadded = ToBytes(n.g, size);
    Bytes gBytes = ToBytes(n.g);
    Bytes APadded = ToBytes(n.A, size);
    Bytes BPadded = ToBytes(B, size);

    // k = H(N | PAD(g)), u = H(PAD(A) | PAD(B)), x = H(s | H(I ":" P))
    Bytes kHash = Hash({&NBytes, &gPadded});
    Bytes uHash = Hash({&APadded, &BPadded});
    Bytes identity = Text(fUser + ":" + fPassword);
    Bytes inner = Hash({&identity});
    Bytes xHash = Hash({&salt, &inner});
    BIGNUM* k = FromBytes(kHash);
    BIGNUM* u = FromBytes(uHash);
    BIGNUM* x = FromBytes(xHash);

    // S = (B - k * g^x) ^ (a + u * x) mod N
    BIGNUM* gx = BN_new();
    BIGNUM* kgx = BN_new();
    BIGNUM* base = BN_new();
    BIGNUM* ux = BN_new();
    BIGNUM* exponent = BN_new();
    BIGNUM* S = BN_new();
    BN_mod_exp(gx, n.g, x, n.N, n.context);
    BN_mod_mul(kgx, k, gx, n.N, n.context);
    BN_mod_sub(base, B, kgx, n.N, n.context);
    BN_mul(ux, u, x, n.context);
    BN_add(exponent, n.a, ux);
    BN_mod_exp(S, base, exponent, n.N, n.context);

    Bytes SBytes = ToBytes(S);
    fKey = Hash({&SBytes});
    // M1 = H(H(N) xor H(g) | H(I) | s | A | B | K)
    Bytes hN = Hash({&NBytes});
    Bytes hg = Hash({&gBytes});
    for (size_t i = 0; i < hN.size(); i++)
        hN[i] ^= hg[i];
    Bytes user = Text(fUser);
    Bytes hI = Hash({&user});
    Bytes ABytes = ToBytes(n.A);
    Bytes BBytes = ToBytes(B);
    fProof = Hash({&hN, &hI, &salt, &ABytes, &BBytes, &fKey});
    // M2 = H(A | M1 | K)
    fExpected = Hash({&ABytes, &fProof, &fKey});

    BN_free(B);
    BN_free(k);
    BN_free(u);
    BN_clear_free(x);
    BN_free(gx);
    BN_free(kgx);
    BN_free(base);
    BN_free(ux);
    BN_clear_free(exponent);
    BN_clear_free(S);
    return true;
}

bool SrpClient::Verify(const Bytes& serverProof) const
{
    return !fExpected.empty() && serverProof == fExpected;
}

} // namespace crypto
} // namespace amp
