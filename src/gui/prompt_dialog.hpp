// Modal prompts in Max's style (UI thread only).  Secret prompts use a masked edit control; passphrase prompts have no
// "show" option, block copy and cut, and wipe the edit control as soon as the value is taken.  The ElevenLabs key prompt
// may show the key while typing.  Visible prompts use a normal edit control.
#pragma once
#include <windows.h>

#include <string>

namespace max::gui {

/// Shows the prompt and runs a nested message loop until OK, Cancel or close.  The main window must be disabled by the
/// caller while this runs.  On OK returns true and moves the typed text into `answer` (the caller wipes it); on Cancel or
/// close returns false and `answer` stays empty.  `dpi` scales the layout; `dark` picks the palette.
bool run_prompt_dialog(HINSTANCE hinst, UINT dpi, bool dark, const std::string& prompt, bool secret, std::string& answer);

/// Ask the open prompt dialog (if any) to close as cancelled.  Safe to call when none is open.
void cancel_open_prompt_dialog();

}  // namespace max::gui
