// "Pair a phone" (UI thread only): a modal sheet in the style of the prompt dialog.  It shows the https address(es) of this PC and a
// 6-digit code with a countdown; "New code" asks for another one.  The code comes from the running Max (AppRunner::phone_pair).
#pragma once
#include <windows.h>

#include <functional>

#include "app/phone_info.hpp"
#include "gui/gui_logic.hpp"

namespace max::gui {

/// Fetches a fresh code (and the addresses).  Called once on opening and on every "New code".
using PairFetch = std::function<app::PhonePairInfo()>;

/// Shows the sheet and runs a nested message loop until Done or close.  The main window must be disabled by the caller meanwhile.
void run_pair_dialog(HINSTANCE hinst, UINT dpi, bool dark, const PairFetch& fetch);

/// Ask the open sheet (if any) to close.  Safe to call when none is open.
void cancel_open_pair_dialog();

}  // namespace max::gui
