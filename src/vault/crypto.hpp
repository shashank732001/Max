// maxvault: cryptographic primitives (Windows CNG + vendored Argon2 reference + DPAPI + miniz raw deflate).
#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>

#include "core/util.hpp"

namespace max::crypto {

struct CryptoError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

using ByteSpan = std::span<const uint8_t>;

Bytes random_bytes(size_t n);
Bytes sha256(ByteSpan data);
Bytes hmac_sha256(ByteSpan key, ByteSpan data);
/// RFC 5869 HKDF-SHA256 (extract + expand), like cryptography's HKDF(SHA256, length, salt, info).
SecureBytes hkdf_sha256(ByteSpan ikm, ByteSpan salt, ByteSpan info, size_t length = 32);

/// AES-256-GCM.  Returns ciphertext || 16-byte tag.
Bytes aes256gcm_encrypt(ByteSpan key, ByteSpan nonce12, ByteSpan aad, ByteSpan plaintext);
/// nullopt when authentication fails (wrong key, tampering); throws CryptoError on any other failure.
std::optional<SecureBytes> aes256gcm_decrypt(ByteSpan key, ByteSpan nonce12, ByteSpan aad, ByteSpan ct_and_tag);

/// Argon2id v1.3 raw hash (same as argon2-cffi hash_secret_raw(..., Type.ID, version=19)).
SecureBytes argon2id_raw(ByteSpan password, ByteSpan salt, uint32_t time_cost, uint32_t memory_kib, uint32_t lanes,
                         size_t out_len = 32);

/// Windows DPAPI (current user, UI forbidden) with the fixed entropy "maxbot/v1/pepper".  Throws CryptoError.
Bytes dpapi_protect(ByteSpan data);
SecureBytes dpapi_unprotect(ByteSpan blob);

/// Raw deflate (zlib wbits=-15, level 9) and bounded inflate.
Bytes deflate_raw(ByteSpan data);
/// nullopt when the stream is invalid/truncated or inflates to more than `max_out` bytes.
std::optional<Bytes> inflate_raw(ByteSpan data, size_t max_out);

}  // namespace max::crypto
