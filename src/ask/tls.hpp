// maxask: TLS for the Wi-Fi ask listener, on Windows Schannel (SSPI) only.
//  - LanCert: the self-signed server certificate.  ECDSA P-256, CN=Max-<computer name>, valid 10 years.  The key is a
//    NON-EXPORTABLE persisted key in the CURRENT USER "Microsoft Software Key Storage Provider"; the certificate sits in
//    the CurrentUser\My store and is found again after a restart by the thumbprint in <data>\ask_lan.thumb (or by its
//    friendly name).  Its SHA-256 fingerprint (of the DER bytes) goes to <data>\ask_cert.sha256 for pinning.
//  - TlsServerCreds / TlsStream: AcquireCredentialsHandle / AcceptSecurityContext / EncryptMessage / DecryptMessage over a
//    connected socket, TLS 1.2 and 1.3 only.  TlsStream also has the client role (InitializeSecurityContext with the
//    server certificate pinned by fingerprint), used by the tests.
#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace max::ask {

struct LanCertOptions {
  std::filesystem::path dir;                     // the data folder: ask_lan.thumb and ask_cert.sha256 live here
  std::wstring friendly_name = L"Max ask (Wi-Fi)";  // certificate friendly name in the My store
  std::wstring key_name = L"Max-Ask-LAN";        // persisted key container name
  std::wstring store = L"MY";                    // CurrentUser store
};

class LanCert {
 public:
  ~LanCert();
  LanCert(const LanCert&) = delete;
  LanCert& operator=(const LanCert&) = delete;

  /// Reuse the stored certificate (valid, private key present) or create it, then write ask_cert.sha256.  Null and
  /// `error` filled on failure.
  static std::shared_ptr<LanCert> load_or_create(const LanCertOptions& o, std::string& error);
  /// Remove the certificate, its key and ask_lan.thumb / ask_cert.sha256 (tests, or the owner resetting).  Idempotent.
  static void destroy(const LanCertOptions& o);

  const void* context() const { return ctx_; }  // PCCERT_CONTEXT
  const std::string& sha256() const { return sha256_; }  // lower-case hex of the DER bytes, 64 chars
  const std::string& thumbprint() const { return thumb_; }  // SHA-1, 40 chars (the key of ask_lan.thumb)
  /// The container name of the private key (for tests that check it cannot be exported).
  const std::wstring& key_name() const { return key_name_; }

 private:
  LanCert() = default;
  const void* ctx_ = nullptr;
  std::string sha256_, thumb_;
  std::wstring key_name_;
};

/// SHA-256 of `data`, lower-case hex.
std::string sha256_hex(const void* data, size_t len);
/// The fingerprint file name: <dir>\ask_cert.sha256 (one line, 64 hex).
inline const wchar_t* cert_fingerprint_file() { return L"ask_cert.sha256"; }
inline const wchar_t* cert_thumb_file() { return L"ask_lan.thumb"; }
/// Read the fingerprint file (empty when missing or malformed).  Never creates anything.
std::string read_cert_fingerprint(const std::filesystem::path& dir);

/// Schannel server credentials for one certificate; share across connections.
class TlsServerCreds {
 public:
  explicit TlsServerCreds(const LanCert& cert, std::string& error);
  /// Any certificate context (PCCERT_CONTEXT) with a usable private key, e.g. the phone leaf.
  TlsServerCreds(const void* cert_context, std::string& error);
  ~TlsServerCreds();
  TlsServerCreds(const TlsServerCreds&) = delete;
  TlsServerCreds& operator=(const TlsServerCreds&) = delete;
  bool ok() const { return ok_; }
  void* handle() { return &cred_[0]; }

 private:
  alignas(8) unsigned char cred_[16] = {};  // CredHandle (two ULONG_PTR)
  bool ok_ = false;
};

/// One TLS connection over a connected socket (the socket stays owned by the caller).
class TlsStream {
 public:
  /// `cancel`: when it turns true every wait ends (server shutdown).  May be null.
  explicit TlsStream(uintptr_t socket, const std::atomic<bool>* cancel = nullptr);
  ~TlsStream();
  TlsStream(const TlsStream&) = delete;
  TlsStream& operator=(const TlsStream&) = delete;

  /// Server handshake, finished within `timeout_s` in total.  False and `error` (no secrets) on any failure.
  bool accept(TlsServerCreds& creds, double timeout_s, std::string& error);
  /// Client handshake with the server certificate pinned to `pinned_sha256` (hex).  For tests.
  bool connect(const std::string& pinned_sha256, double timeout_s, std::string& error, bool tls12_only = false);

  /// Up to `cap` decrypted bytes into `buf`: >0 bytes, 0 = the peer closed cleanly, -1 = error, -2 = timed out
  /// (`timeout_s` without any byte), -3 = cancelled.
  int read(char* buf, int cap, double timeout_s);
  bool write(std::string_view data);
  /// Send close_notify (best effort) and free the security context.  The socket is not closed.
  void shutdown();
  /// Free the security context without sending anything (a handshake that failed).
  void abandon();
  /// 0x0303 (TLS 1.2) / 0x0304 (TLS 1.3) after a handshake, else 0.
  int protocol_version() const { return protocol_; }
  /// The last SSPI status that ended a read (for logs and tests).
  unsigned last_status() const { return last_status_; }

 private:
  bool pump_handshake(bool server, void* cred, const std::string& pinned, double timeout_s, std::string& error, bool resume = false);
  bool recv_more(double deadline_s, int& why);

  uintptr_t sock_;
  const std::atomic<bool>* cancel_;
  alignas(8) unsigned char ctx_[16] = {};    // CtxtHandle
  alignas(8) unsigned char ccred_[16] = {};  // client role: this connection's CredHandle
  bool have_ccred_ = false;
  void* cred_ = nullptr;                     // the credentials the context was made with
  bool have_ctx_ = false;
  bool server_ = false;
  unsigned long hdr_ = 0, trl_ = 0, max_msg_ = 0;
  int protocol_ = 0;
  unsigned last_status_ = 0;
  std::string pinned_;       // client role: the pinned fingerprint
  std::vector<char> enc_;    // received, not yet decrypted
  std::string plain_;        // decrypted, not yet read
  bool closed_ = false;      // close_notify received
};

}  // namespace max::ask
