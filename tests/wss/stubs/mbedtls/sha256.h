#pragma once
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#else
#include <openssl/sha.h>
#endif
inline int mbedtls_sha256_ret(const uint8_t *data, size_t size, uint8_t *out, int is224) {
    if (is224) return -1;
#ifdef _WIN32
    BCRYPT_ALG_HANDLE algorithm{};
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0)) return -1;
    BCRYPT_HASH_HANDLE hash{};
    auto status = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0);
    if (!status) status = BCryptHashData(hash, const_cast<uint8_t *>(data), size, 0);
    if (!status) status = BCryptFinishHash(hash, out, 32, 0);
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    return status == 0 ? 0 : -1;
#else
    return SHA256(data, size, out) ? 0 : -1;
#endif
}
