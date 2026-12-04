// maxapp: local intents.  A tiny, exact set of requests that need no model: the time, the date, the day of the week, opening a
// well-known app or website, the volume, mute and the media keys.  Matching is deliberately conservative: the WHOLE utterance
// (after the wake words and polite padding) must equal one of the known phrasings; anything else, however close, is left to
// the model.  Actions are not run here: the app sends them through the same risk gate and the same tools as a model tool call.
#pragma once
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace max::app {

enum class IntentKind { None, Time, Date, Day, OpenApp, OpenSite, Volume, Mute, Media, ScreenShare, OpenUploads };

/// A wall-clock reading, split up (injectable for tests).
struct LocalClock {
  int year = 1970, month = 1, day = 1;
  int weekday = 4;  // 0 = Sunday
  int hour = 0, minute = 0;
};
LocalClock local_clock_now();

struct LocalIntent {
  IntentKind kind = IntentKind::None;
  std::string tool;           // desktop tool to run (without the "mcp__max__" prefix); empty for an answer
  nlohmann::json input;       // the tool's arguments (OpenUploads: "target" is filled in by the app with the uploads folder)
  std::string spoken;         // a fixed confirmation for actions ("Opened.", "Done.")
  std::string summary;        // what happened, for the conversation note ("opened Calculator")
  bool speak_tool_text = false;  // speak the tool's own sentence instead of `spoken` (screen_share)
  bool speak_failure = false;    // a failed tool run is spoken here (its text) instead of being handed to the model
  std::string ack;               // said before the tool runs, when it takes a while ("Connecting to the TV.")
  int volume_step = 0;        // volume intents: percentage points to add to the current volume (read first, then set); the tool is desktop_set_volume
  explicit operator bool() const { return kind != IntentKind::None; }
  bool is_action() const { return !tool.empty(); }
};

/// The intent for `heard` (a transcript, any case, with punctuation), or kind None when it is not exactly one of the known requests.
LocalIntent match_local_intent(std::string_view heard);

/// Two or three plain actions joined by and / then ("open chrome and then open youtube"), each a local intent; empty when the text is
/// not exactly that.  Run them in order and speak compound_spoken() once.  (The app must call this after match_local_intent fails.)
std::vector<LocalIntent> match_local_compound(std::string_view heard);
std::string compound_spoken(const std::vector<LocalIntent>& parts);

/// Pin the rotation of the varied confirmations ("Done." / "Sorted." ...) for tests.
void seed_local_replies(unsigned seed);

/// "It's 4:07 PM.", "It's Sunday, November 15th.", "It's Sunday." for the three answer kinds.
std::string local_answer(IntentKind kind, const LocalClock& now);

}  // namespace max::app
