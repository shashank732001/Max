// maxask: certificates for the phone remote (docs/PHONE_PLAN.md).  A local CA ("Max local CA - <computer>", ECDSA P-256,
// CA:true pathlen 0, keyCertSign, 10 years) installed on the iPhone once, and a server leaf signed by it (SAN = this PC's LAN
// IPv4 addresses + <computer>.local, serverAuth, 397 days; iOS refuses longer).  Both keys are NON-EXPORTABLE persisted keys in
// the current user's key storage, both certificates live in CurrentUser\My; only their SHA-1 thumbprints are written to
// <data>\phone_ca.thumb and <data>\phone_leaf.thumb.  No private key is ever on disk.
#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace max::ask {

struct PhoneCertOptions {
  std::filesystem::path dir;  // the data folder
  std::wstring store = L"MY";
  std::wstring ca_key_name = L"Max-Phone-CA";
  std::wstring leaf_key_name = L"Max-Phone-Leaf";
  std::wstring ca_friendly = L"Max phone remote - local CA";
  std::wstring leaf_friendly = L"Max phone remote - server";
  std::wstring ca_thumb_file = L"phone_ca.thumb";
  std::wstring leaf_thumb_file = L"phone_leaf.thumb";
  // Tests only: override what is read from this PC.
  std::optional<std::vector<uint32_t>> ips;  // default: local_private_ipv4s()
  std::wstring host;                         // default: the computer name
  // [phone] tailscale = true: this PC's Tailscale IPv4 (100.64.0.0/10, from the adapters unless `ips` is given) and its MagicDNS name
  // also go into the SAN, and the pairing URLs list the Tailscale address first.
  bool tailscale = false;
  std::optional<std::wstring> magic_dns;     // tests: the MagicDNS name ("" = none); default: read from tailscale.exe (2 s limit) when an address is present
};

class PhoneCert {
 public:
  ~PhoneCert();
  PhoneCert(const PhoneCert&) = delete;
  PhoneCert& operator=(const PhoneCert&) = delete;

  /// Reuse the stored CA and leaf, or (re)create what is missing, expired (30 days margin), not signed by this CA, or lacks one
  /// of this PC's current LAN addresses in its SAN.  A new leaf replaces the old one together with its key, so call this when no
  /// server is using the old leaf (stop the server, call again, start it).  Null and `error` on failure.
  static std::shared_ptr<PhoneCert> load_or_create(const PhoneCertOptions& o, std::string& error);
  /// Remove both certificates, both keys and both thumb files.  Idempotent.
  static void destroy(const PhoneCertOptions& o);

  const void* leaf_context() const { return leaf_; }  // PCCERT_CONTEXT for TlsServerCreds(const void*, ...)
  const void* ca_context() const { return ca_; }
  /// The CA certificate, DER: the body of GET /ca.cer.
  const std::vector<uint8_t>& ca_der() const { return ca_der_; }
  const std::string& ca_sha256() const { return ca_sha_; }
  const std::string& leaf_sha256() const { return leaf_sha_; }
  /// What the leaf's SAN holds (host order IPv4 addresses, and "<computer>.local" lower case).
  const std::vector<uint32_t>& ips() const { return ips_; }
  const std::string& dns_name() const { return dns_; }
  /// "https://<ip>:<port>/" for each address (then https://<computer>.local:<port>/) for the pairing screen.  With Tailscale on, the
  /// Tailscale address(es) and MagicDNS name come first, labelled "(works away from home, Tailscale)".
  std::vector<std::string> urls(uint16_t port) const;

 private:
  PhoneCert() = default;
  const void* leaf_ = nullptr;
  const void* ca_ = nullptr;
  std::vector<uint8_t> ca_der_;
  std::string ca_sha_, leaf_sha_, dns_;
  std::vector<uint32_t> ips_;
  std::vector<std::string> ts_dns_;  // SAN names ending in .ts.net
  bool tailscale_ = false;
};

/// The SAN of a certificate (PCCERT_CONTEXT): IPv4 addresses and DNS names.  False when it has none / cannot be decoded.
bool cert_san(const void* cert_context, std::vector<uint32_t>& ips, std::vector<std::wstring>& dns);

}  // namespace max::ask
