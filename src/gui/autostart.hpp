// Start with Windows: a Max.lnk shortcut in the current user's Startup folder (IShellLink + IPersistFile).
// No registry, no scheduled task, no admin rights.  The folder is a parameter so tests use a temp folder.
#pragma once
#include <filesystem>
#include <string>

namespace max::gui {

inline constexpr wchar_t kShortcutName[] = L"Max.lnk";

struct ShortcutSpec {
  std::wstring target;
  std::wstring arguments;
  std::wstring working_dir;
  std::wstring description;
  std::wstring icon_path;
  int icon_index = 0;
};

/// %APPDATA%\Microsoft\Windows\Start Menu\Programs\Startup.  Throws std::runtime_error when APPDATA is missing.
std::filesystem::path default_startup_dir();
/// The shortcut for MaxApp.exe: target = the exe, arguments "--minimized", working folder = the exe's folder, icon = the exe.
ShortcutSpec max_shortcut_spec(const std::filesystem::path& exe);

/// Write a .lnk file (creating its folder).  Throws std::runtime_error on failure.
void write_shortcut(const std::filesystem::path& lnk, const ShortcutSpec& spec);
/// Read a .lnk file back.  Throws std::runtime_error on failure.
ShortcutSpec read_shortcut(const std::filesystem::path& lnk);

bool startup_enabled(const std::filesystem::path& startup_dir);
/// Creates <startup_dir>\Max.lnk for `exe`.  Throws std::runtime_error.
void startup_enable(const std::filesystem::path& startup_dir, const std::filesystem::path& exe);
/// Removes <startup_dir>\Max.lnk.  Returns true when a file was removed.  Throws std::runtime_error.
bool startup_disable(const std::filesystem::path& startup_dir);

}  // namespace max::gui
