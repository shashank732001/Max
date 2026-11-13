// maxears: text classification of what was heard (port of the helpers in app.py): stop words (said while Max talks)
// and the conversation-mode fragment filter (speech in the follow-up window that is probably not meant for Max).
#pragma once
#include <string>
#include <string_view>

namespace max::ears {

/// Lowercase, keep a-z 0-9 ' and spaces, collapse spaces, drop a leading "hey max " / "okay max " / "ok max ".
std::string normalise_heard(std::string_view text);
/// "stop", "wait", "hold on", "Max stop", ... (only the stop word, with optional please / Max around it).
bool is_stop_word(std::string_view text);
/// Noises ("hmm") and one- or two-word fragments that are not a plausible short reply or command and do not say "Max".
bool is_side_talk(std::string_view text);

}  // namespace max::ears
