#include "gui/autostart.hpp"

#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <system_error>

namespace max::gui {

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

namespace {

/// COM for the calling thread; uninitialised again only when this guard did the initialising.
class ComApartment {
 public:
  ComApartment() : hr_(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {}
  ~ComApartment() {
    if (SUCCEEDED(hr_)) CoUninitialize();
  }
  ComApartment(const ComApartment&) = delete;
  ComApartment& operator=(const ComApartment&) = delete;
  bool ok() const { return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE; }
  HRESULT hr() const { return hr_; }

 private:
  HRESULT hr_;
};

[[noreturn]] void fail(const char* what, HRESULT hr) {
  char buf[64];
  std::snprintf(buf, sizeof buf, " (0x%08lX)", static_cast<unsigned long>(hr));
  throw std::runtime_error(std::string(what) + buf);
}

}  // namespace

fs::path default_startup_dir() {
  const wchar_t* appdata = _wgetenv(L"APPDATA");
  if (!appdata || !*appdata) throw std::runtime_error("APPDATA is not set; cannot find the Startup folder");
  return fs::path(appdata) / L"Microsoft" / L"Windows" / L"Start Menu" / L"Programs" / L"Startup";
}

ShortcutSpec max_shortcut_spec(const fs::path& exe) {
  ShortcutSpec s;
  s.target = exe.wstring();
  s.arguments = L"--minimized";
  s.working_dir = exe.parent_path().wstring();
  s.description = L"Max voice assistant";
  s.icon_path = exe.wstring();
  s.icon_index = 0;
  return s;
}

void write_shortcut(const fs::path& lnk, const ShortcutSpec& spec) {
  ComApartment com;
  if (!com.ok()) fail("COM could not start", com.hr());
  std::error_code ec;
  fs::create_directories(lnk.parent_path(), ec);
  if (ec) throw std::runtime_error("cannot create " + lnk.parent_path().string() + ": " + ec.message());

  ComPtr<IShellLinkW> link;
  HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
  if (FAILED(hr)) fail("cannot create the shortcut object", hr);
  if (FAILED(hr = link->SetPath(spec.target.c_str()))) fail("SetPath", hr);
  if (FAILED(hr = link->SetArguments(spec.arguments.c_str()))) fail("SetArguments", hr);
  if (FAILED(hr = link->SetWorkingDirectory(spec.working_dir.c_str()))) fail("SetWorkingDirectory", hr);
  if (FAILED(hr = link->SetDescription(spec.description.c_str()))) fail("SetDescription", hr);
  if (!spec.icon_path.empty() && FAILED(hr = link->SetIconLocation(spec.icon_path.c_str(), spec.icon_index)))
    fail("SetIconLocation", hr);
  ComPtr<IPersistFile> file;
  if (FAILED(hr = link.As(&file))) fail("IPersistFile", hr);
  if (FAILED(hr = file->Save(lnk.c_str(), TRUE))) fail("saving the shortcut", hr);
}

ShortcutSpec read_shortcut(const fs::path& lnk) {
  ComApartment com;
  if (!com.ok()) fail("COM could not start", com.hr());
  ComPtr<IShellLinkW> link;
  HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
  if (FAILED(hr)) fail("cannot create the shortcut object", hr);
  ComPtr<IPersistFile> file;
  if (FAILED(hr = link.As(&file))) fail("IPersistFile", hr);
  if (FAILED(hr = file->Load(lnk.c_str(), STGM_READ))) fail("loading the shortcut", hr);

  ShortcutSpec s;
  wchar_t buf[2048] = {};
  if (FAILED(hr = link->GetPath(buf, 2048, nullptr, SLGP_RAWPATH))) fail("GetPath", hr);
  s.target = buf;
  buf[0] = L'\0';
  if (FAILED(hr = link->GetArguments(buf, 2048))) fail("GetArguments", hr);
  s.arguments = buf;
  buf[0] = L'\0';
  if (FAILED(hr = link->GetWorkingDirectory(buf, 2048))) fail("GetWorkingDirectory", hr);
  s.working_dir = buf;
  buf[0] = L'\0';
  if (FAILED(hr = link->GetDescription(buf, 2048))) fail("GetDescription", hr);
  s.description = buf;
  buf[0] = L'\0';
  int idx = 0;
  if (FAILED(hr = link->GetIconLocation(buf, 2048, &idx))) fail("GetIconLocation", hr);
  s.icon_path = buf;
  s.icon_index = idx;
  return s;
}

bool startup_enabled(const fs::path& startup_dir) {
  std::error_code ec;
  return fs::is_regular_file(startup_dir / kShortcutName, ec);
}

void startup_enable(const fs::path& startup_dir, const fs::path& exe) {
  write_shortcut(startup_dir / kShortcutName, max_shortcut_spec(exe));
}

bool startup_disable(const fs::path& startup_dir) {
  std::error_code ec;
  const bool removed = fs::remove(startup_dir / kShortcutName, ec);
  if (ec) throw std::runtime_error("cannot remove the Start-with-Windows shortcut: " + ec.message());
  return removed;
}

}  // namespace max::gui
