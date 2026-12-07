// The on-screen banner shown on the PC while a phone controls it (docs/PHONE_PLAN.md "Remote screen").  UI thread only.
#pragma once
#include <windows.h>

#include <string>

namespace max::gui {

class RemoteBanner {
 public:
  ~RemoteBanner() { hide(); }
  /// Top centre of the primary monitor: click-through, topmost, never focused, left out of screen captures.
  void show(HINSTANCE hinst, const std::string& text);
  void hide();
  bool visible() const { return hwnd_ != nullptr; }

 private:
  HWND hwnd_ = nullptr;
};

}  // namespace max::gui
