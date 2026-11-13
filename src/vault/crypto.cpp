#include "vault/crypto.hpp"

#include <windows.h>
#include <bcrypt.h>
#include <dpapi.h>  // CryptProtectData (crypt32)

#include <cstring>
#include <format>

extern "C" {
#include <argon2.h>
#include <miniz.h>
}

namespace max::crypto {

namespace {

constexpr NTSTATUS kAuthTagMismatch = static_cast<NTSTATUS>(0xC000A002);
constexpr uint8_t kEntropy[] = {'m', 'a', 'x', 'b', 'o', 't', '/', 'v', '1', '/', 'p', 'e', 'p', 'p', 'e', 'r'};

[[noreturn]] void fail(const char* what, NTSTATUS st) {
  throw CryptoError(std::format("{} failed (status 0x{:08X})", what, static_cast<unsigned>(st)));
}

struct Alg {
  BCRYPT_ALG_HANDLE h = nullptr;
  Alg(LPCWSTR id, ULONG flags) {
    NTSTATUS st = BCryptOpenAlgorithmProvider(&h, id, nullptr, flags);
    if (st < 0) fail("BCryptOpenAlgorithmProvider", st);
  }
  ~Alg() {
    if (h) BCryptCloseAlgorithmProvider(h, 0);
  }
  Alg(const Alg&) = delete;
  Alg& operator=(const Alg&) = delete;
};

struct Key {
  BCRYPT_KEY_HANDLE h = nullptr;
  ~Key() {
    if (h) BCryptDestroyKey(h);
  }
};

const uint8_t kDummy = 0;
const uint8_t* nz(ByteSpan s) { return s.empty() ? &kDummy : s.data(); }

}  // namespace

Bytes random_bytes(size_t n) {
  Bytes out(n);
  if (n == 0) return out;
  NTSTATUS st = BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
  if (st < 0) fail("BCryptGenRandom", st);
  return out;
}

Bytes sha256(ByteSpan data) {
  Alg a(BCRYPT_SHA256_ALGORITHM, 0);
  Bytes out(32);
  NTSTATUS st = BCryptHash(a.h, nullptr, 0, const_cast<PUCHAR>(nz(data)), static_cast<ULONG>(data.size()), out.data(), 32);
  if (st < 0) fail("BCryptHash", st);
  return out;
}

Bytes hmac_sha256(ByteSpan key, ByteSpan data) {
  Alg a(BCRYPT_SHA256_ALGORITHM, BCRYPT_ALG_HANDLE_HMAC_FLAG);
  Bytes out(32);
  NTSTATUS st = BCryptHash(a.h, const_cast<PUCHAR>(nz(key)), static_cast<ULONG>(key.size()),
                           const_cast<PUCHAR>(nz(data)), static_cast<ULONG>(data.size()), out.data(), 32);
  if (st < 0) fail("BCryptHash(HMAC)", st);
  return out;
}

SecureBytes hkdf_sha256(ByteSpan ikm, ByteSpan salt, ByteSpan info, size_t length) {
  if (length == 0 || length > 255 * 32) throw CryptoError("hkdf: bad length");
  Bytes zero_salt(32, 0);
  Bytes prk = hmac_sha256(salt.empty() ? ByteSpan(zero_salt) : salt, ikm);
  SecureBytes okm;
  Bytes t;
  uint8_t counter = 1;
  while (okm.size() < length) {
    Bytes block(t);
    block.insert(block.end(), info.begin(), info.end());
    block.push_back(counter++);
    t = hmac_sha256(prk, block);
    okm.insert(okm.end(), t.begin(), t.end());
    secure_zero(block.data(), block.size());
  }
  okm.resize(length);
  secure_zero(prk.data(), prk.size());
  secure_zero(t.data(), t.size());
  return okm;
}

namespace {
void gcm_setup(Alg& alg, ByteSpan key, Key& k) {
  if (key.size() != 32) throw CryptoError("AES-256-GCM needs a 32-byte key");
  NTSTATUS st = BCryptSetProperty(alg.h, BCRYPT_CHAINING_MODE, reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                                  sizeof(BCRYPT_CHAIN_MODE_GCM), 0);
  if (st < 0) fail("BCryptSetProperty(GCM)", st);
  st = BCryptGenerateSymmetricKey(alg.h, &k.h, nullptr, 0, const_cast<PUCHAR>(key.data()), 32, 0);
  if (st < 0) fail("BCryptGenerateSymmetricKey", st);
}
}  // namespace

Bytes aes256gcm_encrypt(ByteSpan key, ByteSpan nonce, ByteSpan aad, ByteSpan plaintext) {
  if (nonce.size() != 12) throw CryptoError("GCM nonce must be 12 bytes");
  Alg alg(BCRYPT_AES_ALGORITHM, 0);
  Key k;
  gcm_setup(alg, key, k);
  uint8_t tag[16] = {};
  BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
  BCRYPT_INIT_AUTH_MODE_INFO(info);
  info.pbNonce = const_cast<PUCHAR>(nonce.data());
  info.cbNonce = 12;
  info.pbAuthData = const_cast<PUCHAR>(nz(aad));
  info.cbAuthData = static_cast<ULONG>(aad.size());
  info.pbTag = tag;
  info.cbTag = 16;
  Bytes out(plaintext.size() + 16);
  ULONG written = 0;
  NTSTATUS st = BCryptEncrypt(k.h, const_cast<PUCHAR>(nz(plaintext)), static_cast<ULONG>(plaintext.size()), &info, nullptr, 0,
                              out.data(), static_cast<ULONG>(plaintext.size()), &written, 0);
  if (st < 0) fail("BCryptEncrypt", st);
  std::memcpy(out.data() + plaintext.size(), tag, 16);
  return out;
}

std::optional<SecureBytes> aes256gcm_decrypt(ByteSpan key, ByteSpan nonce, ByteSpan aad, ByteSpan ct) {
  if (nonce.size() != 12) throw CryptoError("GCM nonce must be 12 bytes");
  if (ct.size() < 16) return std::nullopt;
  Alg alg(BCRYPT_AES_ALGORITHM, 0);
  Key k;
  gcm_setup(alg, key, k);
  size_t n = ct.size() - 16;
  uint8_t tag[16];
  std::memcpy(tag, ct.data() + n, 16);
  BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
  BCRYPT_INIT_AUTH_MODE_INFO(info);
  info.pbNonce = const_cast<PUCHAR>(nonce.data());
  info.cbNonce = 12;
  info.pbAuthData = const_cast<PUCHAR>(nz(aad));
  info.cbAuthData = static_cast<ULONG>(aad.size());
  info.pbTag = tag;
  info.cbTag = 16;
  SecureBytes out(n);
  ULONG written = 0;
  NTSTATUS st = BCryptDecrypt(k.h, const_cast<PUCHAR>(nz(ByteSpan(ct.data(), n))), static_cast<ULONG>(n), &info, nullptr, 0,
                              out.data(), static_cast<ULONG>(n), &written, 0);
  if (st == kAuthTagMismatch) return std::nullopt;
  if (st < 0) fail("BCryptDecrypt", st);
  out.resize(written);
  return out;
}

SecureBytes argon2id_raw(ByteSpan password, ByteSpan salt, uint32_t t, uint32_t m, uint32_t p, size_t out_len) {
  SecureBytes out(out_len);
  int rc = argon2_hash(t, m, p, password.empty() ? &kDummy : password.data(), password.size(), salt.data(), salt.size(),
                       out.data(), out_len, nullptr, 0, Argon2_id, ARGON2_VERSION_13);
  if (rc != ARGON2_OK) throw CryptoError(std::format("argon2 failed: {}", argon2_error_message(rc)));
  return out;
}

Bytes dpapi_protect(ByteSpan data) {
  DATA_BLOB in{static_cast<DWORD>(data.size()), const_cast<BYTE*>(nz(data))};
  DATA_BLOB ent{static_cast<DWORD>(sizeof(kEntropy)), const_cast<BYTE*>(kEntropy)};
  DATA_BLOB out{};
  if (!CryptProtectData(&in, nullptr, &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
    throw CryptoError(std::format("Windows DPAPI CryptProtectData failed (error {})", GetLastError()));
  Bytes r(out.pbData, out.pbData + out.cbData);
  SecureZeroMemory(out.pbData, out.cbData);
  LocalFree(out.pbData);
  return r;
}

SecureBytes dpapi_unprotect(ByteSpan blob) {
  DATA_BLOB in{static_cast<DWORD>(blob.size()), const_cast<BYTE*>(nz(blob))};
  DATA_BLOB ent{static_cast<DWORD>(sizeof(kEntropy)), const_cast<BYTE*>(kEntropy)};
  DATA_BLOB out{};
  if (!CryptUnprotectData(&in, nullptr, &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
    throw CryptoError(std::format("Windows DPAPI CryptUnprotectData failed (error {})", GetLastError()));
  SecureBytes r(out.pbData, out.pbData + out.cbData);
  SecureZeroMemory(out.pbData, out.cbData);
  LocalFree(out.pbData);
  return r;
}

Bytes deflate_raw(ByteSpan data) {
  mz_uint flags = tdefl_create_comp_flags_from_zip_params(9, -15, MZ_DEFAULT_STRATEGY);
  size_t out_len = 0;
  void* p = tdefl_compress_mem_to_heap(nz(data), data.size(), &out_len, static_cast<int>(flags));
  if (!p) throw CryptoError("deflate failed");
  Bytes r(static_cast<uint8_t*>(p), static_cast<uint8_t*>(p) + out_len);
  mz_free(p);
  return r;
}

std::optional<Bytes> inflate_raw(ByteSpan data, size_t max_out) {
  Bytes out(max_out + 1);
  size_t n = tinfl_decompress_mem_to_mem(out.data(), out.size(), nz(data), data.size(), 0);
  if (n == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED || n > max_out) return std::nullopt;
  out.resize(n);
  return out;
}

}  // namespace max::crypto
