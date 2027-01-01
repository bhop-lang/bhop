// Lengths are restricted to INT_MAX by the safe BunnyHopper boundary.
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#if defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonCryptoError.h>
#include <CommonCrypto/CommonHMAC.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#include <Security/SecRandom.h>
#elif defined(__linux__)
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#else
#error No supported platform crypto provider
#endif

int bhop_crypto_random(uint8_t *out, size_t n) {
#ifdef __APPLE__
    return SecRandomCopyBytes(kSecRandomDefault, n, out) == 0;
#else
    return RAND_bytes(out, (int)n) == 1;
#endif
}

int bhop_crypto_equal(const uint8_t *a, const uint8_t *b, size_t n) {
#ifdef __APPLE__
    return timingsafe_bcmp(a, b, n) == 0;
#else
    return CRYPTO_memcmp(a, b, n) == 0;
#endif
}

int bhop_crypto_sha256(const uint8_t *data, size_t n, uint8_t *out) {
#ifdef __APPLE__
    return CC_SHA256(data, (CC_LONG)n, out) != NULL;
#else
    size_t written = 0;
    return EVP_Q_digest(NULL, "SHA256", NULL, data, n, out, &written) == 1 && written == 32;
#endif
}

int bhop_crypto_hmac(const uint8_t *key, size_t key_len, const uint8_t *data, size_t n, uint8_t *out) {
#ifdef __APPLE__
    CCHmac(kCCHmacAlgSHA256, key, key_len, data, n, out);
    return 1;
#else
    size_t written = 0;
    return EVP_Q_mac(NULL, "HMAC", NULL, "SHA256", NULL, key, key_len, data, n,
                     out, 32, &written) != NULL && written == 32;
#endif
}

int bhop_crypto_pbkdf2(const uint8_t *password, size_t length, const uint8_t *salt,
                      size_t count, int iterations, uint8_t *out) {
#ifdef __APPLE__
    return CCKeyDerivationPBKDF(kCCPBKDF2, (const char *)password, length, salt, count,
                               kCCPRFHmacAlgSHA256, (unsigned)iterations, out, 32) == kCCSuccess;
#else
    return PKCS5_PBKDF2_HMAC((const char *)password, (int)length, salt, (int)count,
                             iterations, EVP_sha256(), 32, out) == 1;
#endif
}
