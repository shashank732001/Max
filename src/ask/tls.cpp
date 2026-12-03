#include "ask/tls.hpp"

#include <winsock2.h>
#include <windows.h>

#include <winternl.h>  // UNICODE_STRING, needed by schannel.h with SCHANNEL_USE_BLACKLISTS (SCH_CREDENTIALS)

#define SECURITY_WIN32
#define SCHANNEL_USE_BLACKLISTS
#include <sspi.h>
#include <schannel.h>
#include <wincrypt.h>
#include <ncrypt.h>
#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <fstream>

namespace max::ask {

namespace {
using Clock = std::chrono::steady_clock;
double now_s() { return std::chrono::duration<double>(Clock::now().time_since_epoch()).count(); }

std::string to_hex(const unsigned char* p, size_t n) {
  static const char* d = "0123456789abcdef";
  std::string s;
  for (size_t i = 0; i < n; ++i) {
    s += d[p[i] >> 4];
    s += d[p[i] & 15];
  }
  return s;
}

bool is_hex(const std::string& s, size_t n) {
  return s.size() == n && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

std::string read_line_file(const std::filesystem::path& p) {
  std::ifstream f(p, std::ios::binary);
  std::string s;
  if (!f) return {};
  std::getline(f, s);
  while (!s.empty() && (s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
  std::transform(s.begin(), s.end(), s.begin(), [](char c) { return static_cast<char>(c >= 'A' && c <= 'F' ? c + 32 : c); });
  return s;
}

bool write_line_file(const std::filesystem::path& p, const std::string& line) {
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  if (!f) return false;
  f << line << "\n";
  return static_cast<bool>(f);
}

std::wstring friendly_of(PCCERT_CONTEXT c) {
  DWORD cb = 0;
  if (!CertGetCertificateContextProperty(c, CERT_FRIENDLY_NAME_PROP_ID, nullptr, &cb) || cb < 2) return {};
  std::wstring w(cb / sizeof(wchar_t), L'\0');
  if (!CertGetCertificateContextProperty(c, CERT_FRIENDLY_NAME_PROP_ID, w.data(), &cb)) return {};
  w.resize(wcslen(w.c_str()));
  return w;
}

HCERTSTORE open_store(const LanCertOptions& o) {
  return CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER, o.store.c_str());
}

/// The stored certificate: by the thumbprint file first, then by friendly name.  A new reference or null.
PCCERT_CONTEXT find_cert(HCERTSTORE store, const LanCertOptions& o) {
  const std::string th = read_line_file(o.dir / cert_thumb_file());
  if (is_hex(th, 40)) {
    BYTE raw[20];
    for (int i = 0; i < 20; ++i) raw[i] = static_cast<BYTE>(std::stoi(th.substr(static_cast<size_t>(i) * 2, 2), nullptr, 16));
    CRYPT_HASH_BLOB blob{20, raw};
    if (PCCERT_CONTEXT c = CertFindCertificateInStore(store, X509_ASN_ENCODING, 0, CERT_FIND_SHA1_HASH, &blob, nullptr)) return c;
  }
  for (PCCERT_CONTEXT c = CertEnumCertificatesInStore(store, nullptr); c; c = CertEnumCertificatesInStore(store, c)) {
    if (friendly_of(c) == o.friendly_name) {
      PCCERT_CONTEXT mine = CertDuplicateCertificateContext(c);
      CertFreeCertificateContext(c);  // the enumeration's own reference
      return mine;
    }
  }
  return nullptr;
}

/// Not expired (with a month to spare) and its private key opens without a prompt.
bool cert_usable(PCCERT_CONTEXT c) {
  FILETIME soon;
  GetSystemTimeAsFileTime(&soon);
  ULARGE_INTEGER u;
  u.LowPart = soon.dwLowDateTime;
  u.HighPart = soon.dwHighDateTime;
  u.QuadPart += 30ull * 24 * 3600 * 10'000'000ull;
  soon.dwLowDateTime = u.LowPart;
  soon.dwHighDateTime = u.HighPart;
  if (CompareFileTime(&c->pCertInfo->NotBefore, &soon) > 0 || CompareFileTime(&c->pCertInfo->NotAfter, &soon) < 0) return false;
  HCRYPTPROV_OR_NCRYPT_KEY_HANDLE h = 0;
  DWORD spec = 0;
  BOOL must_free = FALSE;
  if (!CryptAcquireCertificatePrivateKey(c, CRYPT_ACQUIRE_ONLY_NCRYPT_KEY_FLAG | CRYPT_ACQUIRE_SILENT_FLAG, nullptr, &h, &spec, &must_free)) return false;
  if (must_free) NCryptFreeObject(h);
  return true;
}

std::wstring computer_name() {
  wchar_t buf[MAX_COMPUTERNAME_LENGTH + 1] = {};
  DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
  std::wstring out;
  if (GetComputerNameW(buf, &n)) {
    for (DWORD i = 0; i < n; ++i) {
      const wchar_t c = buf[i];
      if ((c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || c == L'-') out += c;
    }
  }
  return out.empty() ? L"PC" : out;
}

struct LocalFreed {
  BYTE* p = nullptr;
  ~LocalFreed() {
    if (p) LocalFree(p);
  }
};

bool encode(LPCSTR type, const void* info, LocalFreed& out, DWORD& cb) {
  return CryptEncodeObjectEx(X509_ASN_ENCODING, type, info, CRYPT_ENCODE_ALLOC_FLAG, nullptr, &out.p, &cb) != 0;
}

void delete_key(const std::wstring& name) {
  NCRYPT_PROV_HANDLE prov = 0;
  if (NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) != ERROR_SUCCESS) return;
  NCRYPT_KEY_HANDLE k = 0;
  if (NCryptOpenKey(prov, &k, name.c_str(), 0, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS) NCryptDeleteKey(k, NCRYPT_SILENT_FLAG);  // frees k
  NCryptFreeObject(prov);
}

/// New key + self-signed certificate; the certificate goes into the store.  Returns the stored context or null.
PCCERT_CONTEXT create_cert(HCERTSTORE store, const LanCertOptions& o, std::string& error) {
  NCRYPT_PROV_HANDLE prov = 0;
  NCRYPT_KEY_HANDLE key = 0;
  PCCERT_CONTEXT self = nullptr, stored = nullptr;
  auto cleanup = [&] {
    if (self) CertFreeCertificateContext(self);
    if (key) NCryptFreeObject(key);
    if (prov) NCryptFreeObject(prov);
  };
  if (NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) != ERROR_SUCCESS) {
    error = "cannot open the key storage provider";
    cleanup();
    return nullptr;
  }
  // The key: ECDSA P-256 in the current user's key storage, signing only, NOT exportable (the default policy is "none"; set
  // explicitly so it can never be copied out of this account).
  if (NCryptCreatePersistedKey(prov, &key, BCRYPT_ECDSA_P256_ALGORITHM, o.key_name.c_str(), 0, NCRYPT_OVERWRITE_KEY_FLAG) != ERROR_SUCCESS) {
    error = "cannot create the certificate key";
    cleanup();
    return nullptr;
  }
  DWORD policy = 0;
  NCryptSetProperty(key, NCRYPT_EXPORT_POLICY_PROPERTY, reinterpret_cast<PBYTE>(&policy), sizeof policy, NCRYPT_PERSIST_FLAG);
  if (NCryptFinalizeKey(key, NCRYPT_SILENT_FLAG) != ERROR_SUCCESS) {
    error = "cannot finalize the certificate key";
    delete_key(o.key_name);
    NCryptFreeObject(key);
    key = 0;
    cleanup();
    return nullptr;
  }
  // subject
  const std::wstring dn = L"CN=Max-" + computer_name();
  DWORD cb_name = 0;
  std::vector<BYTE> name;
  if (!CertStrToNameW(X509_ASN_ENCODING, dn.c_str(), CERT_X500_NAME_STR, nullptr, nullptr, &cb_name, nullptr)) cb_name = 0;
  name.resize(cb_name);
  if (cb_name == 0 || !CertStrToNameW(X509_ASN_ENCODING, dn.c_str(), CERT_X500_NAME_STR, nullptr, name.data(), &cb_name, nullptr)) {
    error = "cannot build the certificate name";
    delete_key(o.key_name);
    cleanup();
    return nullptr;
  }
  CERT_NAME_BLOB subject{cb_name, name.data()};
  // extensions: not a CA, digital signature, server authentication
  CERT_BASIC_CONSTRAINTS2_INFO bc{};
  bc.fCA = FALSE;
  CRYPT_BIT_BLOB ku{};
  BYTE ku_bits = CERT_DIGITAL_SIGNATURE_KEY_USAGE;
  ku.cbData = 1;
  ku.pbData = &ku_bits;
  ku.cUnusedBits = 7;
  LPSTR eku_oid = const_cast<LPSTR>(szOID_PKIX_KP_SERVER_AUTH);
  CERT_ENHKEY_USAGE eku{1, &eku_oid};
  LocalFreed e_bc, e_ku, e_eku;
  DWORD n_bc = 0, n_ku = 0, n_eku = 0;
  if (!encode(X509_BASIC_CONSTRAINTS2, &bc, e_bc, n_bc) || !encode(X509_KEY_USAGE, &ku, e_ku, n_ku) || !encode(X509_ENHANCED_KEY_USAGE, &eku, e_eku, n_eku)) {
    error = "cannot encode the certificate extensions";
    delete_key(o.key_name);
    cleanup();
    return nullptr;
  }
  CERT_EXTENSION ext[3] = {{const_cast<LPSTR>(szOID_BASIC_CONSTRAINTS2), TRUE, {n_bc, e_bc.p}},
                           {const_cast<LPSTR>(szOID_KEY_USAGE), TRUE, {n_ku, e_ku.p}},
                           {const_cast<LPSTR>(szOID_ENHANCED_KEY_USAGE), FALSE, {n_eku, e_eku.p}}};
  CERT_EXTENSIONS exts{3, ext};
  // validity: from yesterday (clock skew) for ten years
  SYSTEMTIME st_now;
  GetSystemTime(&st_now);
  FILETIME ft;
  SystemTimeToFileTime(&st_now, &ft);
  ULARGE_INTEGER u;
  u.LowPart = ft.dwLowDateTime;
  u.HighPart = ft.dwHighDateTime;
  const ULONGLONG day = 24ull * 3600 * 10'000'000ull;
  SYSTEMTIME st_start, st_end;
  ULARGE_INTEGER a = u, b = u;
  a.QuadPart -= day;
  b.QuadPart += 3652ull * day;
  ft.dwLowDateTime = a.LowPart;
  ft.dwHighDateTime = a.HighPart;
  FileTimeToSystemTime(&ft, &st_start);
  ft.dwLowDateTime = b.LowPart;
  ft.dwHighDateTime = b.HighPart;
  FileTimeToSystemTime(&ft, &st_end);

  CRYPT_KEY_PROV_INFO kpi{};
  kpi.pwszContainerName = const_cast<LPWSTR>(o.key_name.c_str());
  kpi.pwszProvName = const_cast<LPWSTR>(MS_KEY_STORAGE_PROVIDER);
  kpi.dwProvType = 0;
  kpi.dwFlags = NCRYPT_SILENT_FLAG;
  kpi.dwKeySpec = 0;
  CRYPT_ALGORITHM_IDENTIFIER alg{};
  alg.pszObjId = const_cast<LPSTR>(szOID_ECDSA_SHA256);
  self = CertCreateSelfSignCertificate(key, &subject, 0, &kpi, &alg, &st_start, &st_end, &exts);
  if (!self) {
    error = std::format("cannot create the certificate (error {})", GetLastError());
    delete_key(o.key_name);
    cleanup();
    return nullptr;
  }
  if (!CertAddCertificateContextToStore(store, self, CERT_STORE_ADD_REPLACE_EXISTING, &stored) || !stored) {
    error = std::format("cannot store the certificate (error {})", GetLastError());
    delete_key(o.key_name);
    cleanup();
    return nullptr;
  }
  CRYPT_DATA_BLOB fn{static_cast<DWORD>((o.friendly_name.size() + 1) * sizeof(wchar_t)), reinterpret_cast<BYTE*>(const_cast<wchar_t*>(o.friendly_name.c_str()))};
  CertSetCertificateContextProperty(stored, CERT_FRIENDLY_NAME_PROP_ID, 0, &fn);
  cleanup();
  return stored;
}
}  // namespace

std::string sha256_hex(const void* data, size_t len) {
  unsigned char out[32] = {};
  if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, static_cast<PUCHAR>(const_cast<void*>(data)), static_cast<ULONG>(len), out, sizeof out) != 0) return {};
  return to_hex(out, sizeof out);
}

std::string read_cert_fingerprint(const std::filesystem::path& dir) {
  const std::string s = read_line_file(dir / cert_fingerprint_file());
  return is_hex(s, 64) ? s : std::string();
}

LanCert::~LanCert() {
  if (ctx_) CertFreeCertificateContext(static_cast<PCCERT_CONTEXT>(ctx_));
}

std::shared_ptr<LanCert> LanCert::load_or_create(const LanCertOptions& o, std::string& error) {
  HCERTSTORE store = open_store(o);
  if (!store) {
    error = std::format("cannot open the certificate store (error {})", GetLastError());
    return nullptr;
  }
  PCCERT_CONTEXT c = find_cert(store, o);
  if (c && !cert_usable(c)) {
    CertFreeCertificateContext(c);
    c = nullptr;
  }
  if (!c) {
    c = create_cert(store, o, error);
    if (!c) {
      CertCloseStore(store, 0);
      return nullptr;
    }
  }
  std::shared_ptr<LanCert> out(new LanCert());
  out->ctx_ = c;
  out->key_name_ = o.key_name;
  out->sha256_ = sha256_hex(c->pbCertEncoded, c->cbCertEncoded);
  BYTE th[20];
  DWORD n = sizeof th;
  if (CertGetCertificateContextProperty(c, CERT_HASH_PROP_ID, th, &n) && n == 20) out->thumb_ = to_hex(th, 20);
  CertCloseStore(store, 0);  // the context keeps its own reference
  std::error_code ec;
  std::filesystem::create_directories(o.dir, ec);
  if (out->sha256_.empty() || out->thumb_.empty() || !write_line_file(o.dir / cert_thumb_file(), out->thumb_) ||
      !write_line_file(o.dir / cert_fingerprint_file(), out->sha256_)) {
    error = "cannot write the certificate fingerprint files";
    return nullptr;
  }
  return out;
}

void LanCert::destroy(const LanCertOptions& o) {
  if (HCERTSTORE store = open_store(o)) {
    for (;;) {
      PCCERT_CONTEXT c = find_cert(store, o);
      if (!c) break;
      if (!CertDeleteCertificateFromStore(c)) break;  // frees c
    }
    CertCloseStore(store, 0);
  }
  delete_key(o.key_name);
  std::error_code ec;
  std::filesystem::remove(o.dir / cert_thumb_file(), ec);
  std::filesystem::remove(o.dir / cert_fingerprint_file(), ec);
}

// ------------------------------------------------------------------------------------------------ Schannel
namespace {
static_assert(sizeof(CredHandle) <= 16 && sizeof(CtxtHandle) <= 16);
CredHandle* as_cred(void* p) { return static_cast<CredHandle*>(p); }
CtxtHandle* as_ctx(unsigned char* p) { return reinterpret_cast<CtxtHandle*>(p); }

constexpr DWORD kOldProtocols = SP_PROT_SSL2 | SP_PROT_SSL3 | SP_PROT_TLS1_0 | SP_PROT_TLS1_1;

SECURITY_STATUS acquire(bool server, PCCERT_CONTEXT cert, CredHandle* out, bool tls12_only = false) {
  TLS_PARAMETERS tp{};
  tp.grbitDisabledProtocols = kOldProtocols | (tls12_only ? SP_PROT_TLS1_3 : 0);  // TLS 1.2 and 1.3 only
  SCH_CREDENTIALS sc{};
  sc.dwVersion = SCH_CREDENTIALS_VERSION;
  sc.pTlsParameters = &tp;
  sc.cTlsParameters = 1;
  sc.dwFlags = SCH_USE_STRONG_CRYPTO;
  if (server) {
    sc.dwFlags |= SCH_CRED_NO_SYSTEM_MAPPER;
    sc.cCreds = 1;
    sc.paCred = &cert;
  } else {
    sc.dwFlags |= SCH_CRED_NO_DEFAULT_CREDS | SCH_CRED_MANUAL_CRED_VALIDATION;
  }
  TimeStamp ts;
  return AcquireCredentialsHandleW(nullptr, const_cast<LPWSTR>(UNISP_NAME_W), server ? SECPKG_CRED_INBOUND : SECPKG_CRED_OUTBOUND, nullptr, &sc, nullptr,
                                   nullptr, out, &ts);
}

constexpr size_t kMaxPending = 80 * 1024;  // bound on buffered, not yet decrypted bytes
}  // namespace

TlsServerCreds::TlsServerCreds(const LanCert& cert, std::string& error) {
  const SECURITY_STATUS st = acquire(true, static_cast<PCCERT_CONTEXT>(cert.context()), as_cred(cred_));
  ok_ = st == SEC_E_OK;
  if (!ok_) error = std::format("Schannel server credentials failed (0x{:08X})", static_cast<unsigned>(st));
}

TlsServerCreds::TlsServerCreds(const void* cert_context, std::string& error) {
  const SECURITY_STATUS st = acquire(true, static_cast<PCCERT_CONTEXT>(cert_context), as_cred(cred_));
  ok_ = st == SEC_E_OK;
  if (!ok_) error = std::format("Schannel server credentials failed (0x{:08X})", static_cast<unsigned>(st));
}

TlsServerCreds::~TlsServerCreds() {
  if (ok_) FreeCredentialsHandle(as_cred(cred_));
}

TlsStream::TlsStream(uintptr_t socket, const std::atomic<bool>* cancel) : sock_(socket), cancel_(cancel) {}

TlsStream::~TlsStream() {
  shutdown();
  if (have_ccred_) FreeCredentialsHandle(as_cred(ccred_));
}

bool TlsStream::recv_more(double deadline_s, int& why) {
  const SOCKET s = static_cast<SOCKET>(sock_);
  for (;;) {
    if (cancel_ && cancel_->load()) {
      why = -3;
      return false;
    }
    const double left = deadline_s - now_s();
    if (left <= 0) {
      why = -2;
      return false;
    }
    const double slice = std::min(left, 0.2);
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(s, &fds);
    timeval tv;
    tv.tv_sec = static_cast<long>(slice);
    tv.tv_usec = static_cast<long>((slice - static_cast<long>(slice)) * 1e6);
    const int r = select(0, &fds, nullptr, nullptr, &tv);
    if (r < 0) {
      why = -1;
      return false;
    }
    if (r == 0) continue;
    char chunk[8192];
    const int n = recv(s, chunk, sizeof chunk, 0);
    if (n == 0) {
      why = 0;
      return false;
    }
    if (n < 0) {
      why = -1;
      return false;
    }
    enc_.insert(enc_.end(), chunk, chunk + n);
    return true;
  }
}

namespace {
bool send_bytes(uintptr_t sock, const char* p, size_t n) {
  size_t off = 0;
  while (off < n) {
    const int k = send(static_cast<SOCKET>(sock), p + off, static_cast<int>(n - off), 0);
    if (k <= 0) return false;
    off += static_cast<size_t>(k);
  }
  return true;
}
}  // namespace

bool TlsStream::pump_handshake(bool server, void* cred, const std::string& pinned, double timeout_s, std::string& error, bool resume) {
  const double deadline = now_s() + timeout_s;
  server_ = server;
  cred_ = cred;
  bool first = !resume;
  bool need_read = resume ? enc_.empty() : server;  // the server waits for the ClientHello
  for (;;) {
    if (need_read) {
      int why = 0;
      if (!recv_more(deadline, why)) {
        error = why == -2 ? "handshake timed out" : why == 0 ? "peer closed during the handshake" : why == -3 ? "cancelled" : "socket error during the handshake";
        return false;
      }
    }
    if (enc_.size() > kMaxPending) {
      error = "handshake data too large";
      return false;
    }
    SecBuffer in[2] = {{static_cast<ULONG>(enc_.size()), SECBUFFER_TOKEN, enc_.data()}, {0, SECBUFFER_EMPTY, nullptr}};
    SecBufferDesc ind{SECBUFFER_VERSION, 2, in};
    SecBuffer out{0, SECBUFFER_TOKEN, nullptr};
    SecBufferDesc outd{SECBUFFER_VERSION, 1, &out};
    ULONG attrs = 0;
    TimeStamp ts;
    SECURITY_STATUS st;
    if (server) {
      const ULONG flags = ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT | ASC_REQ_CONFIDENTIALITY | ASC_REQ_EXTENDED_ERROR | ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM;
      st = AcceptSecurityContext(as_cred(cred), have_ctx_ ? as_ctx(ctx_) : nullptr, &ind, flags, 0, as_ctx(ctx_), &outd, &attrs, &ts);
    } else {
      const ULONG flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM |
                          ISC_REQ_MANUAL_CRED_VALIDATION | ISC_REQ_EXTENDED_ERROR;
      if (first) st = InitializeSecurityContextW(as_cred(cred), nullptr, nullptr, flags, 0, 0, nullptr, 0, as_ctx(ctx_), &outd, &attrs, &ts);
      else st = InitializeSecurityContextW(as_cred(cred), as_ctx(ctx_), nullptr, flags, 0, 0, &ind, 0, as_ctx(ctx_), &outd, &attrs, &ts);
    }
    first = false;
    have_ctx_ = as_ctx(ctx_)->dwLower != 0 || as_ctx(ctx_)->dwUpper != 0;
    bool sent = true;
    if (out.cbBuffer > 0 && out.pvBuffer) {
      sent = send_bytes(sock_, static_cast<const char*>(out.pvBuffer), out.cbBuffer);
      FreeContextBuffer(out.pvBuffer);
    }
    if (st == SEC_E_INCOMPLETE_MESSAGE) {
      need_read = true;
      continue;
    }
    if (st != SEC_E_OK && st != SEC_I_CONTINUE_NEEDED) {
      error = std::format("TLS handshake failed (0x{:08X})", static_cast<unsigned>(st));
      return false;
    }
    if (!sent) {
      error = "socket error during the handshake";
      return false;
    }
    const size_t extra = in[1].BufferType == SECBUFFER_EXTRA ? in[1].cbBuffer : 0;
    if (extra > 0 && extra <= enc_.size()) enc_.erase(enc_.begin(), enc_.end() - static_cast<std::ptrdiff_t>(extra));
    else enc_.clear();
    if (st == SEC_E_OK) break;
    need_read = enc_.empty();
  }
  // negotiated protocol (must be TLS 1.2 or newer) and record sizes
  SecPkgContext_ConnectionInfo ci{};
  if (QueryContextAttributesW(as_ctx(ctx_), SECPKG_ATTR_CONNECTION_INFO, &ci) != SEC_E_OK) {
    error = "cannot read the TLS connection info";
    return false;
  }
  if (ci.dwProtocol & (SP_PROT_TLS1_3_SERVER | SP_PROT_TLS1_3_CLIENT)) protocol_ = 0x0304;
  else if (ci.dwProtocol & (SP_PROT_TLS1_2_SERVER | SP_PROT_TLS1_2_CLIENT)) protocol_ = 0x0303;
  else {
    error = "protocol older than TLS 1.2";
    return false;
  }
  SecPkgContext_StreamSizes sz{};
  if (QueryContextAttributesW(as_ctx(ctx_), SECPKG_ATTR_STREAM_SIZES, &sz) != SEC_E_OK) {
    error = "cannot read the TLS record sizes";
    return false;
  }
  hdr_ = sz.cbHeader;
  trl_ = sz.cbTrailer;
  max_msg_ = std::min<unsigned long>(sz.cbMaximumMessage, 16 * 1024);
  if (!server) {
    PCCERT_CONTEXT remote = nullptr;
    if (QueryContextAttributesW(as_ctx(ctx_), SECPKG_ATTR_REMOTE_CERT_CONTEXT, &remote) != SEC_E_OK || !remote) {
      error = "the server sent no certificate";
      return false;
    }
    const std::string fp = sha256_hex(remote->pbCertEncoded, remote->cbCertEncoded);
    CertFreeCertificateContext(remote);
    if (fp != pinned) {
      error = "the server certificate does not match the pinned fingerprint";
      return false;
    }
  }
  return true;
}

bool TlsStream::accept(TlsServerCreds& creds, double timeout_s, std::string& error) {
  if (!creds.ok()) {
    error = "no TLS credentials";
    return false;
  }
  return pump_handshake(true, creds.handle(), {}, timeout_s, error);
}

bool TlsStream::connect(const std::string& pinned_sha256, double timeout_s, std::string& error, bool tls12_only) {
  const SECURITY_STATUS st = acquire(false, nullptr, as_cred(ccred_), tls12_only);
  if (st != SEC_E_OK) {
    error = std::format("Schannel client credentials failed (0x{:08X})", static_cast<unsigned>(st));
    return false;
  }
  have_ccred_ = true;
  pinned_ = pinned_sha256;
  return pump_handshake(false, ccred_, pinned_sha256, timeout_s, error);
}

int TlsStream::read(char* buf, int cap, double timeout_s) {
  if (!have_ctx_ || cap <= 0) return -1;
  const double deadline = now_s() + timeout_s;
  for (;;) {
    if (!plain_.empty()) {
      const size_t n = std::min(plain_.size(), static_cast<size_t>(cap));
      std::memcpy(buf, plain_.data(), n);
      plain_.erase(0, n);
      return static_cast<int>(n);
    }
    if (closed_) return 0;
    if (!enc_.empty()) {
      SecBuffer b[4] = {{static_cast<ULONG>(enc_.size()), SECBUFFER_DATA, enc_.data()}, {0, SECBUFFER_EMPTY, nullptr}, {0, SECBUFFER_EMPTY, nullptr}, {0, SECBUFFER_EMPTY, nullptr}};
      SecBufferDesc d{SECBUFFER_VERSION, 4, b};
      const SECURITY_STATUS st = DecryptMessage(as_ctx(ctx_), &d, 0, nullptr);
      if (st == SEC_E_OK) {
        size_t extra = 0;
        for (auto& x : b) {
          if (x.BufferType == SECBUFFER_DATA && x.pvBuffer) plain_.append(static_cast<const char*>(x.pvBuffer), x.cbBuffer);
          else if (x.BufferType == SECBUFFER_EXTRA) extra = x.cbBuffer;
        }
        if (extra > 0 && extra <= enc_.size()) enc_.erase(enc_.begin(), enc_.end() - static_cast<std::ptrdiff_t>(extra));
        else enc_.clear();
        continue;
      }
      if (st == SEC_I_CONTEXT_EXPIRED) {
        closed_ = true;
        enc_.clear();
        continue;
      }
      if (st == SEC_I_RENEGOTIATE && !server_) {
        // TLS 1.3 post-handshake message (a session ticket): the record is still in enc_; let the handshake code consume it.
        std::string e;
        if (!pump_handshake(false, cred_, pinned_, std::max(deadline - now_s(), 1.0), e, true)) {
          last_status_ = static_cast<unsigned>(st);
          return -1;
        }
        continue;
      }
      if (st != SEC_E_INCOMPLETE_MESSAGE) {
        last_status_ = static_cast<unsigned>(st);
        return -1;
      }  // includes SEC_I_RENEGOTIATE: renegotiation is not supported
      if (enc_.size() > kMaxPending) return -1;
    }
    int why = 0;
    if (!recv_more(deadline, why)) return why;
  }
}

bool TlsStream::write(std::string_view data) {
  if (!have_ctx_) return false;
  size_t off = 0;
  while (off < data.size()) {
    const size_t chunk = std::min<size_t>(max_msg_, data.size() - off);
    std::vector<char> msg(hdr_ + chunk + trl_);
    std::memcpy(msg.data() + hdr_, data.data() + off, chunk);
    SecBuffer b[4] = {{hdr_, SECBUFFER_STREAM_HEADER, msg.data()},
                      {static_cast<ULONG>(chunk), SECBUFFER_DATA, msg.data() + hdr_},
                      {trl_, SECBUFFER_STREAM_TRAILER, msg.data() + hdr_ + chunk},
                      {0, SECBUFFER_EMPTY, nullptr}};
    SecBufferDesc d{SECBUFFER_VERSION, 4, b};
    if (EncryptMessage(as_ctx(ctx_), 0, &d, 0) != SEC_E_OK) return false;
    if (!send_bytes(sock_, msg.data(), static_cast<size_t>(b[0].cbBuffer) + b[1].cbBuffer + b[2].cbBuffer)) return false;
    off += chunk;
  }
  return true;
}

void TlsStream::abandon() {
  if (!have_ctx_) return;
  DeleteSecurityContext(as_ctx(ctx_));
  std::memset(ctx_, 0, sizeof ctx_);
  have_ctx_ = false;
}

void TlsStream::shutdown() {
  if (!have_ctx_) return;
  DWORD type = SCHANNEL_SHUTDOWN;
  SecBuffer cb{sizeof type, SECBUFFER_TOKEN, &type};
  SecBufferDesc cd{SECBUFFER_VERSION, 1, &cb};
  if (ApplyControlToken(as_ctx(ctx_), &cd) == SEC_E_OK && cred_) {
    SecBuffer out{0, SECBUFFER_TOKEN, nullptr};
    SecBufferDesc outd{SECBUFFER_VERSION, 1, &out};
    ULONG attrs = 0;
    TimeStamp ts;
    SECURITY_STATUS st;
    if (server_) {
      const ULONG flags = ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT | ASC_REQ_CONFIDENTIALITY | ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_STREAM;
      st = AcceptSecurityContext(as_cred(cred_), as_ctx(ctx_), nullptr, flags, 0, as_ctx(ctx_), &outd, &attrs, &ts);
    } else {
      const ULONG flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM | ISC_REQ_MANUAL_CRED_VALIDATION;
      st = InitializeSecurityContextW(as_cred(cred_), as_ctx(ctx_), nullptr, flags, 0, 0, nullptr, 0, as_ctx(ctx_), &outd, &attrs, &ts);
    }
    if (out.pvBuffer) {
      if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED) send_bytes(sock_, static_cast<const char*>(out.pvBuffer), out.cbBuffer);
      FreeContextBuffer(out.pvBuffer);
    }
  }
  DeleteSecurityContext(as_ctx(ctx_));
  std::memset(ctx_, 0, sizeof ctx_);
  have_ctx_ = false;
}

}  // namespace max::ask
