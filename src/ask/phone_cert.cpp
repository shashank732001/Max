#include "ask/phone_cert.hpp"

#include <winsock2.h>
#include <windows.h>
#include <wincrypt.h>
#include <ncrypt.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <format>
#include <fstream>

#include "ask/lan.hpp"
#include "ask/tls.hpp"

namespace max::ask {

namespace {
constexpr ULONGLONG kDay = 24ull * 3600 * 10'000'000ull;

std::string to_hex(const unsigned char* p, size_t n) {
  static const char* d = "0123456789abcdef";
  std::string s;
  for (size_t i = 0; i < n; ++i) {
    s += d[p[i] >> 4];
    s += d[p[i] & 15];
  }
  return s;
}

std::string read_thumb(const std::filesystem::path& p) {
  std::ifstream f(p, std::ios::binary);
  std::string s;
  if (!f) return {};
  std::getline(f, s);
  while (!s.empty() && (s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
  if (s.size() != 40 || !std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); })) return {};
  return s;
}

bool write_thumb(const std::filesystem::path& p, const std::string& line) {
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

/// By thumbprint file first, then by friendly name.  A new reference or null.
PCCERT_CONTEXT find_cert(HCERTSTORE store, const std::filesystem::path& thumb_file, const std::wstring& friendly) {
  const std::string th = read_thumb(thumb_file);
  if (!th.empty()) {
    BYTE raw[20];
    for (int i = 0; i < 20; ++i) raw[i] = static_cast<BYTE>(std::stoi(th.substr(static_cast<size_t>(i) * 2, 2), nullptr, 16));
    CRYPT_HASH_BLOB blob{20, raw};
    if (PCCERT_CONTEXT c = CertFindCertificateInStore(store, X509_ASN_ENCODING, 0, CERT_FIND_SHA1_HASH, &blob, nullptr)) return c;
  }
  for (PCCERT_CONTEXT c = CertEnumCertificatesInStore(store, nullptr); c; c = CertEnumCertificatesInStore(store, c)) {
    if (friendly_of(c) == friendly) {
      PCCERT_CONTEXT mine = CertDuplicateCertificateContext(c);
      CertFreeCertificateContext(c);
      return mine;
    }
  }
  return nullptr;
}

bool key_opens(PCCERT_CONTEXT c) {
  HCRYPTPROV_OR_NCRYPT_KEY_HANDLE h = 0;
  DWORD spec = 0;
  BOOL must_free = FALSE;
  if (!CryptAcquireCertificatePrivateKey(c, CRYPT_ACQUIRE_ONLY_NCRYPT_KEY_FLAG | CRYPT_ACQUIRE_SILENT_FLAG, nullptr, &h, &spec, &must_free)) return false;
  if (must_free) NCryptFreeObject(h);
  return true;
}

FILETIME now_plus_days(int days) {
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  ULARGE_INTEGER u;
  u.LowPart = ft.dwLowDateTime;
  u.HighPart = ft.dwHighDateTime;
  u.QuadPart = static_cast<ULONGLONG>(static_cast<LONGLONG>(u.QuadPart) + static_cast<LONGLONG>(days) * static_cast<LONGLONG>(kDay));
  ft.dwLowDateTime = u.LowPart;
  ft.dwHighDateTime = u.HighPart;
  return ft;
}

bool valid_for_days(PCCERT_CONTEXT c, int days) {
  const FILETIME now = now_plus_days(0), later = now_plus_days(days);
  return CompareFileTime(&c->pCertInfo->NotBefore, &now) <= 0 && CompareFileTime(&c->pCertInfo->NotAfter, &later) >= 0;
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

std::string narrow(const std::wstring& w) {
  std::string s;
  for (wchar_t c : w) s += c < 128 ? static_cast<char>(c) : '?';
  return s;
}

std::wstring lower(std::wstring w) {
  for (auto& c : w) c = static_cast<wchar_t>(towlower(c));
  return w;
}

void delete_key(const std::wstring& name) {
  NCRYPT_PROV_HANDLE prov = 0;
  if (NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) != ERROR_SUCCESS) return;
  NCRYPT_KEY_HANDLE k = 0;
  if (NCryptOpenKey(prov, &k, name.c_str(), 0, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS) NCryptDeleteKey(k, NCRYPT_SILENT_FLAG);  // frees k
  NCryptFreeObject(prov);
}

struct Key {
  NCRYPT_PROV_HANDLE prov = 0;
  NCRYPT_KEY_HANDLE h = 0;
  Key() = default;
  Key(const Key&) = delete;
  Key& operator=(const Key&) = delete;
  ~Key() {
    if (h) NCryptFreeObject(h);
    if (prov) NCryptFreeObject(prov);
  }
};

bool open_key(Key& k, const std::wstring& name) {
  return NCryptOpenStorageProvider(&k.prov, MS_KEY_STORAGE_PROVIDER, 0) == ERROR_SUCCESS &&
         NCryptOpenKey(k.prov, &k.h, name.c_str(), 0, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS;
}

/// A fresh persisted ECDSA P-256 key, signing only, not exportable.
bool create_key(Key& k, const std::wstring& name) {
  if (NCryptOpenStorageProvider(&k.prov, MS_KEY_STORAGE_PROVIDER, 0) != ERROR_SUCCESS) return false;
  if (NCryptCreatePersistedKey(k.prov, &k.h, BCRYPT_ECDSA_P256_ALGORITHM, name.c_str(), 0, NCRYPT_OVERWRITE_KEY_FLAG) != ERROR_SUCCESS) return false;
  DWORD policy = 0;
  NCryptSetProperty(k.h, NCRYPT_EXPORT_POLICY_PROPERTY, reinterpret_cast<PBYTE>(&policy), sizeof policy, NCRYPT_PERSIST_FLAG);
  if (NCryptFinalizeKey(k.h, NCRYPT_SILENT_FLAG) != ERROR_SUCCESS) {
    NCryptDeleteKey(k.h, NCRYPT_SILENT_FLAG);  // frees the handle
    k.h = 0;
    return false;
  }
  return true;
}

using Bytes = std::vector<BYTE>;

bool encode(LPCSTR type, const void* info, Bytes& out) {
  BYTE* p = nullptr;
  DWORD cb = 0;
  if (!CryptEncodeObjectEx(X509_ASN_ENCODING, type, info, CRYPT_ENCODE_ALLOC_FLAG, nullptr, &p, &cb)) return false;
  out.assign(p, p + cb);
  LocalFree(p);
  return true;
}

bool name_blob(const std::wstring& dn, Bytes& out) {
  DWORD cb = 0;
  if (!CertStrToNameW(X509_ASN_ENCODING, dn.c_str(), CERT_X500_NAME_STR, nullptr, nullptr, &cb, nullptr) || cb == 0) return false;
  out.resize(cb);
  return CertStrToNameW(X509_ASN_ENCODING, dn.c_str(), CERT_X500_NAME_STR, nullptr, out.data(), &cb, nullptr) != 0;
}

struct ExtList {
  std::vector<Bytes> data;
  std::vector<CERT_EXTENSION> ext;
  bool add(LPCSTR oid, bool critical, LPCSTR type, const void* info) {
    Bytes b;
    if (!encode(type, info, b)) return false;
    data.push_back(std::move(b));
    ext.push_back({const_cast<LPSTR>(oid), critical ? TRUE : FALSE, {0, nullptr}});
    return true;
  }
  void finish() {  // the byte vectors no longer move
    for (size_t i = 0; i < ext.size(); ++i) ext[i].Value = {static_cast<DWORD>(data[i].size()), data[i].data()};
  }
};

/// SHA-1 of the public key bits: the subject key identifier.
Bytes key_id(const CERT_PUBLIC_KEY_INFO& pki) {
  Bytes out(20);
  if (BCryptHash(BCRYPT_SHA1_ALG_HANDLE, nullptr, 0, pki.PublicKey.pbData, pki.PublicKey.cbData, out.data(), 20) != 0) out.clear();
  return out;
}

struct Issued {
  PCCERT_CONTEXT stored = nullptr;  // in the store, key provider info and friendly name set
  Bytes ski;
};

/// Build, sign (with `signer`, a key handle: the subject's own key for the CA) and store one certificate.
bool issue(HCERTSTORE store, Key& subject_key, const std::wstring& key_name, const Bytes& subject, const Bytes& issuer, Key& signer, ExtList& exts,
           const Bytes* aki, int not_before_days, int not_after_days, const std::wstring& friendly, Issued& out, std::string& error) {
  DWORD cb = 0;
  if (!CryptExportPublicKeyInfoEx(subject_key.h, CERT_NCRYPT_KEY_SPEC, X509_ASN_ENCODING, nullptr, 0, nullptr, nullptr, &cb)) {
    error = "cannot read the public key";
    return false;
  }
  Bytes pkib(cb);
  auto* pki = reinterpret_cast<CERT_PUBLIC_KEY_INFO*>(pkib.data());
  if (!CryptExportPublicKeyInfoEx(subject_key.h, CERT_NCRYPT_KEY_SPEC, X509_ASN_ENCODING, nullptr, 0, nullptr, pki, &cb)) {
    error = "cannot read the public key";
    return false;
  }
  out.ski = key_id(*pki);
  if (out.ski.empty()) {
    error = "cannot hash the public key";
    return false;
  }
  CRYPT_DATA_BLOB skib{static_cast<DWORD>(out.ski.size()), out.ski.data()};
  if (!exts.add(szOID_SUBJECT_KEY_IDENTIFIER, false, szOID_SUBJECT_KEY_IDENTIFIER, &skib)) {
    error = "cannot encode the key identifier";
    return false;
  }
  if (aki) {
    CERT_AUTHORITY_KEY_ID2_INFO ai{};
    ai.KeyId = {static_cast<DWORD>(aki->size()), const_cast<BYTE*>(aki->data())};
    if (!exts.add(szOID_AUTHORITY_KEY_IDENTIFIER2, false, X509_AUTHORITY_KEY_ID2, &ai)) {
      error = "cannot encode the authority key identifier";
      return false;
    }
  }
  exts.finish();

  BYTE serial[16];
  if (BCryptGenRandom(nullptr, serial, sizeof serial, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
    error = "no random numbers";
    return false;
  }
  serial[15] = static_cast<BYTE>((serial[15] & 0x7F) | 0x40);  // positive, no leading zero (the blob is little endian)
  CRYPT_ALGORITHM_IDENTIFIER alg{};
  alg.pszObjId = const_cast<LPSTR>(szOID_ECDSA_SHA256);
  CERT_INFO ci{};
  ci.dwVersion = CERT_V3;
  ci.SerialNumber = {sizeof serial, serial};
  ci.SignatureAlgorithm = alg;
  ci.Issuer = {static_cast<DWORD>(issuer.size()), const_cast<BYTE*>(issuer.data())};
  ci.NotBefore = now_plus_days(not_before_days);
  ci.NotAfter = now_plus_days(not_after_days);
  ci.Subject = {static_cast<DWORD>(subject.size()), const_cast<BYTE*>(subject.data())};
  ci.SubjectPublicKeyInfo = *pki;
  ci.cExtension = static_cast<DWORD>(exts.ext.size());
  ci.rgExtension = exts.ext.data();

  DWORD n = 0;
  if (!CryptSignAndEncodeCertificate(signer.h, CERT_NCRYPT_KEY_SPEC, X509_ASN_ENCODING, X509_CERT_TO_BE_SIGNED, &ci, &alg, nullptr, nullptr, &n)) {
    error = std::format("cannot sign the certificate (error {})", GetLastError());
    return false;
  }
  Bytes der(n);
  if (!CryptSignAndEncodeCertificate(signer.h, CERT_NCRYPT_KEY_SPEC, X509_ASN_ENCODING, X509_CERT_TO_BE_SIGNED, &ci, &alg, nullptr, der.data(), &n)) {
    error = std::format("cannot sign the certificate (error {})", GetLastError());
    return false;
  }
  PCCERT_CONTEXT c = CertCreateCertificateContext(X509_ASN_ENCODING, der.data(), n);
  if (!c) {
    error = std::format("the new certificate is malformed (error {})", GetLastError());
    return false;
  }
  CRYPT_KEY_PROV_INFO kpi{};
  kpi.pwszContainerName = const_cast<LPWSTR>(key_name.c_str());
  kpi.pwszProvName = const_cast<LPWSTR>(MS_KEY_STORAGE_PROVIDER);
  kpi.dwFlags = NCRYPT_SILENT_FLAG;
  CertSetCertificateContextProperty(c, CERT_KEY_PROV_INFO_PROP_ID, 0, &kpi);
  PCCERT_CONTEXT stored = nullptr;
  const BOOL added = CertAddCertificateContextToStore(store, c, CERT_STORE_ADD_REPLACE_EXISTING, &stored);
  CertFreeCertificateContext(c);
  if (!added || !stored) {
    error = std::format("cannot store the certificate (error {})", GetLastError());
    return false;
  }
  CRYPT_DATA_BLOB fn{static_cast<DWORD>((friendly.size() + 1) * sizeof(wchar_t)), reinterpret_cast<BYTE*>(const_cast<wchar_t*>(friendly.c_str()))};
  CertSetCertificateContextProperty(stored, CERT_FRIENDLY_NAME_PROP_ID, 0, &fn);
  out.stored = stored;
  return true;
}

PCCERT_CONTEXT make_ca(HCERTSTORE store, const PhoneCertOptions& o, const std::wstring& host, std::string& error) {
  Key key;
  if (!create_key(key, o.ca_key_name)) {
    error = "cannot create the CA key";
    return nullptr;
  }
  Bytes name;
  if (!name_blob(L"CN=Max local CA - " + host, name)) {
    error = "cannot build the CA name";
    return nullptr;
  }
  CERT_BASIC_CONSTRAINTS2_INFO bc{};
  bc.fCA = TRUE;
  bc.fPathLenConstraint = TRUE;
  bc.dwPathLenConstraint = 0;
  BYTE bits = CERT_KEY_CERT_SIGN_KEY_USAGE;
  CRYPT_BIT_BLOB ku{1, &bits, 2};
  ExtList ex;
  if (!ex.add(szOID_BASIC_CONSTRAINTS2, true, X509_BASIC_CONSTRAINTS2, &bc) || !ex.add(szOID_KEY_USAGE, true, X509_KEY_USAGE, &ku)) {
    error = "cannot encode the CA extensions";
    delete_key(o.ca_key_name);
    return nullptr;
  }
  Issued is;
  if (!issue(store, key, o.ca_key_name, name, name, key, ex, nullptr, -1, 3651, o.ca_friendly, is, error)) {
    delete_key(o.ca_key_name);
    return nullptr;
  }
  return is.stored;
}

PCCERT_CONTEXT make_leaf(HCERTSTORE store, const PhoneCertOptions& o, PCCERT_CONTEXT ca, const std::wstring& host, const std::vector<uint32_t>& ips,
                         const std::wstring& extra_dns, std::string& error) {
  Key signer;
  if (!open_key(signer, o.ca_key_name)) {
    error = "cannot open the CA key";
    return nullptr;
  }
  Key key;
  if (!create_key(key, o.leaf_key_name)) {
    error = "cannot create the server key";
    return nullptr;
  }
  auto fail = [&](const char* why) -> PCCERT_CONTEXT {
    error = why;
    delete_key(o.leaf_key_name);
    return nullptr;
  };
  Bytes name;
  if (!name_blob(L"CN=Max phone - " + host, name)) return fail("cannot build the server name");
  CERT_BASIC_CONSTRAINTS2_INFO bc{};
  bc.fCA = FALSE;
  BYTE bits = CERT_DIGITAL_SIGNATURE_KEY_USAGE;
  CRYPT_BIT_BLOB ku{1, &bits, 7};
  LPSTR eku_oid = const_cast<LPSTR>(szOID_PKIX_KP_SERVER_AUTH);
  CERT_ENHKEY_USAGE eku{1, &eku_oid};
  const std::wstring dns = lower(host) + L".local";
  std::vector<CERT_ALT_NAME_ENTRY> ents;
  std::vector<std::array<BYTE, 4>> raw(ips.size());
  for (size_t i = 0; i < ips.size(); ++i) {
    raw[i] = {static_cast<BYTE>(ips[i] >> 24), static_cast<BYTE>(ips[i] >> 16), static_cast<BYTE>(ips[i] >> 8), static_cast<BYTE>(ips[i])};
    CERT_ALT_NAME_ENTRY e{};
    e.dwAltNameChoice = CERT_ALT_NAME_IP_ADDRESS;
    e.IPAddress = {4, raw[i].data()};
    ents.push_back(e);
  }
  CERT_ALT_NAME_ENTRY d{};
  d.dwAltNameChoice = CERT_ALT_NAME_DNS_NAME;
  d.pwszDNSName = const_cast<LPWSTR>(dns.c_str());
  ents.push_back(d);
  CERT_ALT_NAME_ENTRY d2{};
  if (!extra_dns.empty()) {
    d2.dwAltNameChoice = CERT_ALT_NAME_DNS_NAME;
    d2.pwszDNSName = const_cast<LPWSTR>(extra_dns.c_str());
    ents.push_back(d2);
  }
  CERT_ALT_NAME_INFO san{static_cast<DWORD>(ents.size()), ents.data()};
  ExtList ex;
  if (!ex.add(szOID_BASIC_CONSTRAINTS2, true, X509_BASIC_CONSTRAINTS2, &bc) || !ex.add(szOID_KEY_USAGE, true, X509_KEY_USAGE, &ku) ||
      !ex.add(szOID_ENHANCED_KEY_USAGE, false, X509_ENHANCED_KEY_USAGE, &eku) || !ex.add(szOID_SUBJECT_ALT_NAME2, false, X509_ALTERNATE_NAME, &san))
    return fail("cannot encode the server certificate extensions");
  // issuer name and key id come from the CA certificate itself
  Bytes issuer(ca->pCertInfo->Subject.pbData, ca->pCertInfo->Subject.pbData + ca->pCertInfo->Subject.cbData);
  Bytes aki;
  if (PCERT_EXTENSION e = CertFindExtension(szOID_SUBJECT_KEY_IDENTIFIER, ca->pCertInfo->cExtension, ca->pCertInfo->rgExtension)) {
    CRYPT_DATA_BLOB* blob = nullptr;
    DWORD cb = 0;
    if (CryptDecodeObjectEx(X509_ASN_ENCODING, szOID_SUBJECT_KEY_IDENTIFIER, e->Value.pbData, e->Value.cbData, CRYPT_DECODE_ALLOC_FLAG, nullptr, &blob, &cb)) {
      aki.assign(blob->pbData, blob->pbData + blob->cbData);
      LocalFree(blob);
    }
  }
  Issued is;
  // validity: exactly 397 days (from yesterday for clock skew)
  if (!issue(store, key, o.leaf_key_name, name, issuer, signer, ex, aki.empty() ? nullptr : &aki, -1, 396, o.leaf_friendly, is, error)) {
    delete_key(o.leaf_key_name);
    return nullptr;
  }
  return is.stored;
}

bool leaf_ok(PCCERT_CONTEXT leaf, PCCERT_CONTEXT ca, const std::vector<uint32_t>& want_ips, const std::vector<std::wstring>& want_dns) {
  if (!valid_for_days(leaf, 30) || !key_opens(leaf)) return false;
  if (!CryptVerifyCertificateSignatureEx(0, X509_ASN_ENCODING, CRYPT_VERIFY_CERT_SIGN_SUBJECT_CERT, const_cast<CERT_CONTEXT*>(leaf),
                                         CRYPT_VERIFY_CERT_SIGN_ISSUER_CERT, const_cast<CERT_CONTEXT*>(ca), 0, nullptr))
    return false;
  std::vector<uint32_t> have;
  std::vector<std::wstring> dns;
  if (!cert_san(leaf, have, dns)) return false;
  for (uint32_t ip : want_ips)
    if (std::find(have.begin(), have.end(), ip) == have.end()) return false;
  for (const auto& w : want_dns)
    if (std::find(dns.begin(), dns.end(), w) == dns.end()) return false;
  return true;
}

/// This PC's MagicDNS name from `tailscale status --json` (Self.DNSName), lower case without the trailing dot.  Empty when the CLI is
/// missing, slow (2 s) or says nothing useful.  Never required.
std::wstring read_magic_dns() {
  const wchar_t* exe = L"C:\\Program Files\\Tailscale\\tailscale.exe";
  if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) return {};
  SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
  HANDLE rd = nullptr, wr = nullptr;
  if (!CreatePipe(&rd, &wr, &sa, 0)) return {};
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
  HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
  STARTUPINFOW si{};
  si.cb = sizeof si;
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = wr;
  si.hStdError = nul;
  si.hStdInput = nul;
  std::wstring cmd = std::wstring(L"\"") + exe + L"\" status --json";
  PROCESS_INFORMATION pi{};
  const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
  CloseHandle(wr);
  if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
  std::string out;
  if (ok) {
    const ULONGLONG deadline = GetTickCount64() + 2000;
    for (;;) {
      DWORD avail = 0;
      if (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail) {
        char buf[4096];
        DWORD n = 0;
        if (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) out.append(buf, n);
        if (out.size() > (1u << 20)) break;
        continue;
      }
      if (WaitForSingleObject(pi.hProcess, 20) == WAIT_OBJECT_0) {  // exited: take what is left
        DWORD n = 0;
        char buf[4096];
        while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail && ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) out.append(buf, n);
        break;
      }
      if (GetTickCount64() > deadline) {
        TerminateProcess(pi.hProcess, 1);  // our own short-lived child
        out.clear();
        break;
      }
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }
  CloseHandle(rd);
  // shortcut: no JSON library here; find "DNSName" after "Self" by hand.  Upgrade if the CLI output ever changes shape.
  const size_t self = out.find("\"Self\"");
  const size_t key = self == std::string::npos ? self : out.find("\"DNSName\"", self);
  if (key == std::string::npos) return {};
  const size_t q1 = out.find('"', out.find(':', key) + 1);
  const size_t q2 = q1 == std::string::npos ? q1 : out.find('"', q1 + 1);
  if (q2 == std::string::npos) return {};
  std::string name = out.substr(q1 + 1, q2 - q1 - 1);
  while (!name.empty() && name.back() == '.') name.pop_back();
  if (name.size() < 8 || name.compare(name.size() - 7, 7, ".ts.net") != 0) return {};
  for (char c : name)
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-') return {};
  for (auto& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return std::wstring(name.begin(), name.end());
}

void remove_cert(HCERTSTORE store, const std::filesystem::path& thumb_file, const std::wstring& friendly) {
  for (;;) {
    PCCERT_CONTEXT c = find_cert(store, thumb_file, friendly);
    if (!c) break;
    if (!CertDeleteCertificateFromStore(c)) break;  // frees c
  }
}
}  // namespace

bool cert_san(const void* cert_context, std::vector<uint32_t>& ips, std::vector<std::wstring>& dns) {
  const auto* c = static_cast<PCCERT_CONTEXT>(cert_context);
  PCERT_EXTENSION e = CertFindExtension(szOID_SUBJECT_ALT_NAME2, c->pCertInfo->cExtension, c->pCertInfo->rgExtension);
  if (!e) return false;
  CERT_ALT_NAME_INFO* info = nullptr;
  DWORD cb = 0;
  if (!CryptDecodeObjectEx(X509_ASN_ENCODING, X509_ALTERNATE_NAME, e->Value.pbData, e->Value.cbData, CRYPT_DECODE_ALLOC_FLAG, nullptr, &info, &cb)) return false;
  for (DWORD i = 0; i < info->cAltEntry; ++i) {
    const CERT_ALT_NAME_ENTRY& a = info->rgAltEntry[i];
    if (a.dwAltNameChoice == CERT_ALT_NAME_IP_ADDRESS && a.IPAddress.cbData == 4) {
      const BYTE* p = a.IPAddress.pbData;
      ips.push_back((uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]);
    } else if (a.dwAltNameChoice == CERT_ALT_NAME_DNS_NAME && a.pwszDNSName) {
      dns.emplace_back(a.pwszDNSName);
    }
  }
  LocalFree(info);
  return true;
}

PhoneCert::~PhoneCert() {
  if (leaf_) CertFreeCertificateContext(static_cast<PCCERT_CONTEXT>(leaf_));
  if (ca_) CertFreeCertificateContext(static_cast<PCCERT_CONTEXT>(ca_));
}

std::vector<std::string> PhoneCert::urls(uint16_t port) const {
  std::vector<std::string> out;
  const char* label = "  (works away from home, Tailscale)";
  if (tailscale_) {
    for (uint32_t ip : ips_)
      if (is_tailscale_ipv4(ip)) out.push_back(std::format("https://{}:{}/{}", format_ipv4(ip), port, label));
    for (const auto& n : ts_dns_) out.push_back(std::format("https://{}:{}/{}", n, port, label));
  }
  for (uint32_t ip : ips_)
    if (!(tailscale_ && is_tailscale_ipv4(ip))) out.push_back(std::format("https://{}:{}/", format_ipv4(ip), port));
  out.push_back(std::format("https://{}:{}/", dns_, port));
  return out;
}

std::shared_ptr<PhoneCert> PhoneCert::load_or_create(const PhoneCertOptions& o, std::string& error) {
  HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER, o.store.c_str());
  if (!store) {
    error = std::format("cannot open the certificate store (error {})", GetLastError());
    return nullptr;
  }
  struct Closer {
    HCERTSTORE s;
    ~Closer() { CertCloseStore(s, 0); }  // contexts keep their own reference
  } closer{store};

  std::vector<uint32_t> ips = o.ips ? *o.ips : local_private_ipv4s();
  if (o.tailscale && !o.ips) {
    const auto ts = local_tailscale_ipv4s();
    ips.insert(ips.end(), ts.begin(), ts.end());
  }
  std::sort(ips.begin(), ips.end());
  ips.erase(std::unique(ips.begin(), ips.end()), ips.end());
  const std::wstring host = o.host.empty() ? computer_name() : o.host;
  const std::wstring dns = lower(host) + L".local";
  std::wstring magic;  // only asked for when a Tailscale address is present (the CLI is slow to start)
  if (o.tailscale && std::any_of(ips.begin(), ips.end(), is_tailscale_ipv4)) magic = o.magic_dns ? lower(*o.magic_dns) : read_magic_dns();
  std::vector<std::wstring> want_dns{dns};
  if (!magic.empty()) want_dns.push_back(magic);
  const auto ca_thumb = o.dir / o.ca_thumb_file, leaf_thumb = o.dir / o.leaf_thumb_file;

  PCCERT_CONTEXT ca = find_cert(store, ca_thumb, o.ca_friendly);
  if (ca && (!valid_for_days(ca, 30) || !key_opens(ca))) {
    CertFreeCertificateContext(ca);
    ca = nullptr;
  }
  if (!ca) {  // a new CA invalidates every leaf it signed
    remove_cert(store, leaf_thumb, o.leaf_friendly);
    delete_key(o.leaf_key_name);
    remove_cert(store, ca_thumb, o.ca_friendly);
    ca = make_ca(store, o, host, error);
    if (!ca) return nullptr;
  }
  PCCERT_CONTEXT leaf = find_cert(store, leaf_thumb, o.leaf_friendly);
  if (leaf && !leaf_ok(leaf, ca, ips, want_dns)) {
    CertDeleteCertificateFromStore(leaf);  // frees it
    leaf = nullptr;
  }
  if (!leaf) {
    leaf = make_leaf(store, o, ca, host, ips, magic, error);
    if (!leaf) {
      CertFreeCertificateContext(ca);
      return nullptr;
    }
  }
  std::shared_ptr<PhoneCert> out(new PhoneCert());
  out->ca_ = ca;
  out->leaf_ = leaf;
  out->ca_der_.assign(ca->pbCertEncoded, ca->pbCertEncoded + ca->cbCertEncoded);
  out->ca_sha_ = sha256_hex(ca->pbCertEncoded, ca->cbCertEncoded);
  out->leaf_sha_ = sha256_hex(leaf->pbCertEncoded, leaf->cbCertEncoded);
  std::vector<std::wstring> names;
  cert_san(leaf, out->ips_, names);
  out->tailscale_ = o.tailscale;
  for (const auto& n : names)
    if (n.size() > 7 && n.compare(n.size() - 7, 7, L".ts.net") == 0) out->ts_dns_.push_back(narrow(n));
  out->dns_ = narrow(dns);
  auto thumb = [](PCCERT_CONTEXT c) {
    BYTE th[20];
    DWORD n = sizeof th;
    return CertGetCertificateContextProperty(c, CERT_HASH_PROP_ID, th, &n) && n == 20 ? to_hex(th, 20) : std::string();
  };
  std::error_code ec;
  std::filesystem::create_directories(o.dir, ec);
  const std::string t_ca = thumb(ca), t_leaf = thumb(leaf);
  if (t_ca.empty() || t_leaf.empty() || !write_thumb(ca_thumb, t_ca) || !write_thumb(leaf_thumb, t_leaf)) {
    error = "cannot write the certificate thumbprint files";
    return nullptr;
  }
  return out;
}

void PhoneCert::destroy(const PhoneCertOptions& o) {
  if (HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER, o.store.c_str())) {
    remove_cert(store, o.dir / o.leaf_thumb_file, o.leaf_friendly);
    remove_cert(store, o.dir / o.ca_thumb_file, o.ca_friendly);
    CertCloseStore(store, 0);
  }
  delete_key(o.leaf_key_name);
  delete_key(o.ca_key_name);
  std::error_code ec;
  std::filesystem::remove(o.dir / o.ca_thumb_file, ec);
  std::filesystem::remove(o.dir / o.leaf_thumb_file, ec);
}

}  // namespace max::ask
