// maxcore: secret redaction (port of vault.py scrub / register_secret, SECURITY_DESIGN A9).
// Shared by the log, the audit trail and memory.  No secret is ever logged.
#pragma once
#include <string>
#include <string_view>

namespace max {

/// Make scrub() redact `value` (case-insensitive) everywhere; values shorter than 8 bytes are ignored.
void register_secret(std::string_view value);
void clear_registered_secrets();
/// Redact registered secrets and secret-looking patterns (API keys, bearer tokens, "password is ...", ...).
std::string scrub(std::string_view text);
/// Only the registered-secret pass of scrub() (longest value first, case-insensitive); used by the gate port, which
/// applies the pattern rules itself with the PCRE2 engine (no chunking limit).
std::string scrub_registered(std::string_view text);

}  // namespace max
