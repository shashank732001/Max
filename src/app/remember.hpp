// maxapp: remember the memory passphrase on this Windows account (DPAPI, current user only) so Max can unlock by itself
// after a Windows start.  The file is data\unlock.dpapi: one binary DPAPI blob, nothing else.  The plaintext is only in
// memory while it is used and is wiped afterwards.  Nothing here logs the passphrase.
#pragma once
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace max::app {

/// Encrypt and store the passphrase in data_dir\unlock.dpapi (temp file + rename).  False on any failure.
bool save_passphrase(const std::filesystem::path& data_dir, std::string_view passphrase);
/// The remembered passphrase, or nullopt when the file is missing, unreadable or DPAPI refuses it.
std::optional<std::string> load_passphrase(const std::filesystem::path& data_dir);
/// Delete the remembered passphrase file if there is one.
void forget_passphrase(const std::filesystem::path& data_dir);

/// Try the remembered passphrase through `try_unlock` (true = unlocked).  If there is none, return false.  If it is
/// there but `try_unlock` says no (wrong: stale or the vault changed), forget it and return false so the caller prompts.
/// If `try_unlock` throws, the file is kept and the exception propagates.
bool unlock_with_remembered(const std::filesystem::path& data_dir, const std::function<bool(const std::string&)>& try_unlock);

}  // namespace max::app
