// maxears: text classification of what was heard (port of the helpers in app.py): stop words (said while Max talks)
// and the conversation-mode fragment filter (speech in the follow-up window that is probably not meant for Max).
#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace max::ears {

/// Lowercase, keep a-z 0-9 ' and spaces, collapse spaces, drop a leading "hey max " / "okay max " / "ok max ".
std::string normalise_heard(std::string_view text);
/// "stop", "wait", "hold on", "Max stop", ... (only the stop word, with optional please / Max around it).
bool is_stop_word(std::string_view text);
/// Noises ("hmm") and one- or two-word fragments that are not a plausible short reply or command and do not say "Max".
bool is_side_talk(std::string_view text);
/// Nothing but filler sounds ("hmm", "uh") or no words at all: a transcript that carries no request or continuation.
bool is_filler_only(std::string_view text);
/// Just the name ("Max", "Hey Max.", "ok max"): a call with no request in it.  `names` are the spellings that call him.
bool is_bare_name(std::string_view text, const std::vector<std::string>& names);
/// A short yes to Max's own offer ("yes", "yeah do that", "sure go ahead", "yes please", "do it"): at most 5 words, starting with an affirmative.
bool is_short_affirmative(std::string_view text);
/// A closing utterance with no request in it ("thanks", "that's all", "cheers mate, see you later"): the conversation is over.
bool is_closing(std::string_view text);

}  // namespace max::ears
