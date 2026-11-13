// max_gui_tests: Start with Windows.  The shortcut code is only ever run against a temporary folder (never the real
// Startup folder); the .lnk is read back and its target, arguments, working folder and icon are checked.
#include <doctest/doctest.h>

#include <windows.h>

#include <filesystem>
#include <stdexcept>
#include <string>

#include "gui/autostart.hpp"

using namespace max::gui;
namespace fs = std::filesystem;

namespace {

/// A new empty folder under the temp directory, removed when the test ends.
struct TempFolder {
  fs::path path;
  TempFolder() {
    path = fs::temp_directory_path() / (L"max_gui_tests_" + std::to_wstring(GetTickCount64()) + L"_" + std::to_wstring(GetCurrentProcessId()));
    fs::create_directories(path);
  }
  ~TempFolder() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

}  // namespace

TEST_CASE("autostart: the shortcut for MaxApp.exe points at the exe with --minimized") {
  const fs::path exe = L"C:\\Programs\\Max Assistant\\MaxApp.exe";
  const ShortcutSpec spec = max_shortcut_spec(exe);
  CHECK(spec.target == exe.wstring());
  CHECK(spec.arguments == L"--minimized");
  CHECK(spec.working_dir == L"C:\\Programs\\Max Assistant");
  CHECK(spec.icon_path == exe.wstring());
  CHECK(spec.icon_index == 0);
}

TEST_CASE("autostart: create, read back, remove (temp folder only)") {
  TempFolder tmp;
  const fs::path exe = tmp.path / L"app" / L"MaxApp.exe";  // the exe need not exist for a shortcut
  const fs::path startup = tmp.path / L"Startup";

  CHECK_FALSE(startup_enabled(startup));
  startup_enable(startup, exe);
  REQUIRE(startup_enabled(startup));
  REQUIRE(fs::is_regular_file(startup / kShortcutName));

  const ShortcutSpec back = read_shortcut(startup / kShortcutName);
  CHECK(back.target == exe.wstring());
  CHECK(back.arguments == L"--minimized");
  CHECK(back.working_dir == exe.parent_path().wstring());
  CHECK(back.icon_path == exe.wstring());
  CHECK(back.icon_index == 0);
  CHECK(back.description == L"Max voice assistant");

  CHECK(startup_disable(startup));
  CHECK_FALSE(startup_enabled(startup));
  CHECK_FALSE(startup_disable(startup));  // nothing left to remove
}

TEST_CASE("autostart: enabling twice keeps one shortcut") {
  TempFolder tmp;
  const fs::path startup = tmp.path / L"Startup";
  startup_enable(startup, tmp.path / L"MaxApp.exe");
  startup_enable(startup, tmp.path / L"MaxApp.exe");
  CHECK(startup_enabled(startup));
  CHECK(startup_disable(startup));
  CHECK_FALSE(startup_enabled(startup));
}

TEST_CASE("autostart: a custom spec is written as given") {
  TempFolder tmp;
  ShortcutSpec spec;
  spec.target = L"C:\\x\\target.exe";
  spec.arguments = L"--flag \"a b\"";
  spec.working_dir = L"C:\\x";
  spec.description = L"custom";
  spec.icon_path = L"C:\\x\\icon.ico";
  spec.icon_index = 2;
  const fs::path lnk = tmp.path / L"custom.lnk";
  write_shortcut(lnk, spec);
  const ShortcutSpec back = read_shortcut(lnk);
  CHECK(back.target == spec.target);
  CHECK(back.arguments == spec.arguments);
  CHECK(back.working_dir == spec.working_dir);
  CHECK(back.description == spec.description);
  CHECK(back.icon_path == spec.icon_path);
  CHECK(back.icon_index == 2);
}

TEST_CASE("autostart: reading a missing shortcut throws") {
  TempFolder tmp;
  CHECK_THROWS_AS(read_shortcut(tmp.path / L"missing.lnk"), std::runtime_error);
}

TEST_CASE("autostart: the default Startup folder is the user's, and nothing is created there") {
  const fs::path dir = default_startup_dir();
  CHECK(dir.wstring().find(L"Microsoft\\Windows\\Start Menu\\Programs\\Startup") != std::wstring::npos);
}
