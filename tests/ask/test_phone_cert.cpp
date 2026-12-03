// The phone certificates: local CA + leaf.  Uses its own key names, friendly names and folder (never the real Max ones);
// everything is removed at exit.
#include <doctest/doctest.h>

#include <windows.h>
#include <wincrypt.h>
#include <ncrypt.h>

#include <algorithm>
#include <filesystem>

#include "ask/lan.hpp"
#include "ask/phone_cert.hpp"
#include "ask/tls.hpp"

using namespace max::ask;
namespace fs = std::filesystem;

PhoneCertOptions phone_test_cert_options(const std::wstring& tag) {
  PhoneCertOptions o;
  const std::wstring pid = std::to_wstring(GetCurrentProcessId());
  o.dir = fs::temp_directory_path() / (L"max_phone_cert_test_" + tag + L"_" + pid);
  o.ca_key_name = L"Max-Phone-CA-TEST-" + tag + L"-" + pid;
  o.leaf_key_name = L"Max-Phone-Leaf-TEST-" + tag + L"-" + pid;
  o.ca_friendly = L"Max phone TEST CA (safe to delete) " + tag + pid;
  o.leaf_friendly = L"Max phone TEST leaf (safe to delete) " + tag + pid;
  o.ips = std::vector<uint32_t>{0xC0A80107u};  // 192.168.1.7
  o.host = L"MAXTEST";
  return o;
}

namespace {
struct CertFixture {
  PhoneCertOptions o = phone_test_cert_options(L"c");
  ~CertFixture() {
    PhoneCert::destroy(o);
    std::error_code ec;
    fs::remove_all(o.dir, ec);
  }
};

bool has_ext_flag(PCCERT_CONTEXT c, bool& ca, bool& path0) {
  PCERT_EXTENSION e = CertFindExtension(szOID_BASIC_CONSTRAINTS2, c->pCertInfo->cExtension, c->pCertInfo->rgExtension);
  if (!e) return false;
  CERT_BASIC_CONSTRAINTS2_INFO* bc = nullptr;
  DWORD cb = 0;
  if (!CryptDecodeObjectEx(X509_ASN_ENCODING, X509_BASIC_CONSTRAINTS2, e->Value.pbData, e->Value.cbData, CRYPT_DECODE_ALLOC_FLAG, nullptr, &bc, &cb)) return false;
  ca = bc->fCA != 0;
  path0 = bc->fPathLenConstraint && bc->dwPathLenConstraint == 0;
  LocalFree(bc);
  return true;
}

double days(const FILETIME& a, const FILETIME& b) {
  ULARGE_INTEGER x{}, y{};
  x.LowPart = a.dwLowDateTime;
  x.HighPart = a.dwHighDateTime;
  y.LowPart = b.dwLowDateTime;
  y.HighPart = b.dwHighDateTime;
  return static_cast<double>(y.QuadPart - x.QuadPart) / (24.0 * 3600 * 1e7);
}
}  // namespace

TEST_CASE("phone cert: CA and leaf as specified, leaf chains to the CA") {
  CertFixture f;
  std::string err;
  auto pc = PhoneCert::load_or_create(f.o, err);
  REQUIRE_MESSAGE(pc, err);
  const auto* ca = static_cast<PCCERT_CONTEXT>(pc->ca_context());
  const auto* leaf = static_cast<PCCERT_CONTEXT>(pc->leaf_context());

  bool is_ca = false, p0 = false;
  REQUIRE(has_ext_flag(ca, is_ca, p0));
  CHECK(is_ca);
  CHECK(p0);
  REQUIRE(has_ext_flag(leaf, is_ca, p0));
  CHECK(!is_ca);
  wchar_t name[128] = {};
  CertGetNameStringW(ca, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, 128);
  CHECK(std::wstring(name) == L"Max local CA - MAXTEST");
  CHECK(days(ca->pCertInfo->NotBefore, ca->pCertInfo->NotAfter) > 3600);  // ~10 years

  // key usage: CA signs certificates, leaf signs handshakes; EKU serverAuth only on the leaf
  BYTE ku[2] = {};
  CHECK(CertGetIntendedKeyUsage(X509_ASN_ENCODING, ca->pCertInfo, ku, 1));
  CHECK((ku[0] & CERT_KEY_CERT_SIGN_KEY_USAGE) != 0);
  CHECK(CertGetIntendedKeyUsage(X509_ASN_ENCODING, leaf->pCertInfo, ku, 1));
  CHECK((ku[0] & CERT_DIGITAL_SIGNATURE_KEY_USAGE) != 0);
  CHECK((ku[0] & CERT_KEY_CERT_SIGN_KEY_USAGE) == 0);
  PCERT_EXTENSION eku = CertFindExtension(szOID_ENHANCED_KEY_USAGE, leaf->pCertInfo->cExtension, leaf->pCertInfo->rgExtension);
  REQUIRE(eku);
  CERT_ENHKEY_USAGE* ek = nullptr;
  DWORD cb = 0;
  REQUIRE(CryptDecodeObjectEx(X509_ASN_ENCODING, X509_ENHANCED_KEY_USAGE, eku->Value.pbData, eku->Value.cbData, CRYPT_DECODE_ALLOC_FLAG, nullptr, &ek, &cb));
  REQUIRE(ek->cUsageIdentifier == 1);
  CHECK(std::string(ek->rgpszUsageIdentifier[0]) == szOID_PKIX_KP_SERVER_AUTH);
  LocalFree(ek);

  // leaf signed by the CA, not self-signed, issuer = CA subject
  CHECK(CertCompareCertificateName(X509_ASN_ENCODING, &leaf->pCertInfo->Issuer, &ca->pCertInfo->Subject));
  CHECK(!CertCompareCertificateName(X509_ASN_ENCODING, &leaf->pCertInfo->Issuer, &leaf->pCertInfo->Subject));
  CHECK(CryptVerifyCertificateSignatureEx(0, X509_ASN_ENCODING, CRYPT_VERIFY_CERT_SIGN_SUBJECT_CERT, const_cast<CERT_CONTEXT*>(leaf),
                                          CRYPT_VERIFY_CERT_SIGN_ISSUER_CERT, const_cast<CERT_CONTEXT*>(ca), 0, nullptr));
  CHECK(CryptVerifyCertificateSignatureEx(0, X509_ASN_ENCODING, CRYPT_VERIFY_CERT_SIGN_SUBJECT_CERT, const_cast<CERT_CONTEXT*>(ca),
                                          CRYPT_VERIFY_CERT_SIGN_ISSUER_CERT, const_cast<CERT_CONTEXT*>(ca), 0, nullptr));  // self-signed root
  CHECK(!CryptVerifyCertificateSignatureEx(0, X509_ASN_ENCODING, CRYPT_VERIFY_CERT_SIGN_SUBJECT_CERT, const_cast<CERT_CONTEXT*>(ca),
                                           CRYPT_VERIFY_CERT_SIGN_ISSUER_CERT, const_cast<CERT_CONTEXT*>(leaf), 0, nullptr));  // not the other way

  // validity: iOS limit
  const double span = days(leaf->pCertInfo->NotBefore, leaf->pCertInfo->NotAfter);
  CHECK(span <= 397.0);
  CHECK(span > 390.0);

  // SAN
  std::vector<uint32_t> ips;
  std::vector<std::wstring> dns;
  REQUIRE(cert_san(leaf, ips, dns));
  REQUIRE(ips.size() == 1);
  CHECK(ips[0] == 0xC0A80107u);
  REQUIRE(dns.size() == 1);
  CHECK(dns[0] == L"maxtest.local");
  CHECK(pc->urls(8780) == std::vector<std::string>{"https://192.168.1.7:8780/", "https://maxtest.local:8780/"});

  // CA DER = what GET /ca.cer sends
  CHECK(pc->ca_der().size() == ca->cbCertEncoded);
  CHECK(sha256_hex(pc->ca_der().data(), pc->ca_der().size()) == pc->ca_sha256());
  PCCERT_CONTEXT again = CertCreateCertificateContext(X509_ASN_ENCODING, pc->ca_der().data(), static_cast<DWORD>(pc->ca_der().size()));
  CHECK(again);
  if (again) CertFreeCertificateContext(again);

  // keys are not exportable
  for (const auto& kn : {f.o.ca_key_name, f.o.leaf_key_name}) {
    NCRYPT_PROV_HANDLE prov = 0;
    NCRYPT_KEY_HANDLE key = 0;
    REQUIRE(NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) == ERROR_SUCCESS);
    REQUIRE(NCryptOpenKey(prov, &key, kn.c_str(), 0, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS);
    DWORD policy = 0xFFFF, got = 0;
    CHECK(NCryptGetProperty(key, NCRYPT_EXPORT_POLICY_PROPERTY, reinterpret_cast<PBYTE>(&policy), sizeof policy, &got, 0) == ERROR_SUCCESS);
    CHECK(policy == 0);
    DWORD n = 0;
    CHECK(NCryptExportKey(key, 0, BCRYPT_PRIVATE_KEY_BLOB, nullptr, nullptr, 0, &n, 0) != ERROR_SUCCESS);
    NCryptFreeObject(key);
    NCryptFreeObject(prov);
  }
}

TEST_CASE("phone cert: reused when nothing changed, leaf re-issued (CA kept) when an IP is new") {
  CertFixture f;
  std::string err;
  auto a = PhoneCert::load_or_create(f.o, err);
  REQUIRE_MESSAGE(a, err);
  CHECK(fs::exists(f.o.dir / f.o.ca_thumb_file));
  CHECK(fs::exists(f.o.dir / f.o.leaf_thumb_file));
  const std::string ca_fp = a->ca_sha256(), leaf_fp = a->leaf_sha256();
  auto b = PhoneCert::load_or_create(f.o, err);
  REQUIRE_MESSAGE(b, err);
  CHECK(b->ca_sha256() == ca_fp);
  CHECK(b->leaf_sha256() == leaf_fp);
  b.reset();
  a.reset();  // nothing holds the leaf's key now

  f.o.ips = std::vector<uint32_t>{0xC0A80107u, 0x0A000005u};  // the PC got a second address
  auto c = PhoneCert::load_or_create(f.o, err);
  REQUIRE_MESSAGE(c, err);
  CHECK(c->ca_sha256() == ca_fp);        // the phone keeps trusting the same CA
  CHECK(c->leaf_sha256() != leaf_fp);    // new leaf
  CHECK(c->ips().size() == 2);
  // fewer addresses than the SAN holds is fine (no churn when Wi-Fi drops)
  const std::string leaf2 = c->leaf_sha256();
  c.reset();
  f.o.ips = std::vector<uint32_t>{0x0A000005u};
  auto d = PhoneCert::load_or_create(f.o, err);
  REQUIRE_MESSAGE(d, err);
  CHECK(d->leaf_sha256() == leaf2);
}

TEST_CASE("phone cert: the Tailscale address and MagicDNS name go into the SAN; the leaf is re-issued when they appear; URLs list them first") {
  CertFixture f;
  std::string err;
  const uint32_t ts = 0x64640102u;  // 100.100.1.2
  f.o.magic_dns = L"";
  auto a = PhoneCert::load_or_create(f.o, err);  // before Tailscale existed
  REQUIRE_MESSAGE(a, err);
  const std::string ca_fp = a->ca_sha256(), leaf_fp = a->leaf_sha256();
  a.reset();

  f.o.tailscale = true;
  f.o.ips = std::vector<uint32_t>{0xC0A80107u, ts};
  f.o.magic_dns = L"MaxTest.tail-1.ts.net";
  auto b = PhoneCert::load_or_create(f.o, err);
  REQUIRE_MESSAGE(b, err);
  CHECK(b->ca_sha256() == ca_fp);
  CHECK(b->leaf_sha256() != leaf_fp);
  CHECK(std::count(b->ips().begin(), b->ips().end(), ts) == 1);
  std::vector<uint32_t> ips;
  std::vector<std::wstring> dns;
  REQUIRE(cert_san(static_cast<PCCERT_CONTEXT>(b->leaf_context()), ips, dns));
  CHECK(std::find(ips.begin(), ips.end(), ts) != ips.end());
  CHECK(std::find(dns.begin(), dns.end(), L"maxtest.tail-1.ts.net") != dns.end());
  CHECK(b->urls(8780) == std::vector<std::string>{"https://100.100.1.2:8780/  (works away from home, Tailscale)",
                                                  "https://maxtest.tail-1.ts.net:8780/  (works away from home, Tailscale)", "https://192.168.1.7:8780/",
                                                  "https://maxtest.local:8780/"});
  const std::string leaf2 = b->leaf_sha256();
  b.reset();
  auto c = PhoneCert::load_or_create(f.o, err);  // unchanged: reused
  REQUIRE_MESSAGE(c, err);
  CHECK(c->leaf_sha256() == leaf2);
  c.reset();

  f.o.tailscale = false;  // flag off: the plain list, no Tailscale entries
  auto d = PhoneCert::load_or_create(f.o, err);
  REQUIRE_MESSAGE(d, err);
  CHECK(d->urls(8780) == std::vector<std::string>{"https://100.100.1.2:8780/", "https://192.168.1.7:8780/", "https://maxtest.local:8780/"});
}

TEST_CASE("phone cert: destroy removes certificates, keys and thumb files") {
  CertFixture f;
  std::string err;
  { REQUIRE_MESSAGE(PhoneCert::load_or_create(f.o, err), err); }
  PhoneCert::destroy(f.o);
  CHECK(!fs::exists(f.o.dir / f.o.ca_thumb_file));
  CHECK(!fs::exists(f.o.dir / f.o.leaf_thumb_file));
  NCRYPT_PROV_HANDLE prov = 0;
  NCRYPT_KEY_HANDLE key = 0;
  REQUIRE(NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) == ERROR_SUCCESS);
  CHECK(NCryptOpenKey(prov, &key, f.o.ca_key_name.c_str(), 0, NCRYPT_SILENT_FLAG) != ERROR_SUCCESS);
  CHECK(NCryptOpenKey(prov, &key, f.o.leaf_key_name.c_str(), 0, NCRYPT_SILENT_FLAG) != ERROR_SUCCESS);
  NCryptFreeObject(prov);
  PhoneCert::destroy(f.o);  // idempotent
}
