// maxbrain: turning streamed model text into speakable sentences (port of the speech section of brain.py).
// The behaviour follows the Python regex pipeline exactly (hand-written matchers, code point semantics) and is
// checked against a corpus exported from the Python implementation.
#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace max::brain {

/// Strip markdown, code markers, URLs, emoji and bullets so `text` can be spoken.  "" when nothing speakable
/// (no letter or digit) remains.
std::string clean_for_speech(std::string_view text);

/// True for model speech that begins "security check" (it could pass for a real gate prompt).
bool is_gate_imitation(std::string_view sentence);

/// Incremental splitter: feed streamed text, get complete speakable sentences.  Fenced code blocks are dropped;
/// abbreviations, decimals, URLs and markdown are handled.  Never returns empty strings.
class SentenceStream {
 public:
  std::vector<std::string> feed(std::string_view text);
  std::vector<std::string> flush();

 private:
  std::vector<std::string> drain(bool final_);
  std::u32string buf_;
  bool in_fence_ = false;
};

/// Convenience: split a complete text into speakable sentences.
std::vector<std::string> split_sentences(std::string_view text);

/// What the last message of a turn is judged against by condense_reply().
struct ReplyContext {
  bool used_tools = false;          // the turn ran at least one tool call
  bool owner_asked_content = false; // the owner asked a question / for information: the answer is the content
  bool quick = false;               // the owner asked for a quick/brief answer
  bool deep = false;                // the owner asked for depth / research: a longer summary is allowed (owner_wants_depth)
  bool long_content = false;        // the owner asked for something that is long by nature: a list, a story, a poem, dictation
};

/// Deterministic guard for the final spoken message of a turn.  A quick answer is cut to two sentences; the reply to an
/// action turn (tools used, no question asked) that runs past two sentences is cut to its first one; any other answer is cut
/// to its first three sentences plus "Want more?" (at most eight plus "Want me to go deeper?" when the owner asked for depth),
/// unless the owner asked for content that is long by nature (a list, a story, a poem, dictation).  A reply that reports
/// trouble (could not, blocked, failed ...) or ends in a question is never cut.
std::vector<std::string> condense_reply(std::vector<std::string> sentences, const ReplyContext& ctx);

/// "research", "in depth", "thoroughly", "in detail" ...: the owner wants more than the default few sentences.
bool owner_wants_depth(std::string_view owner_text);
/// A list, a story, a poem, a speech, dictation, "read it to me": content whose length is the point.
bool owner_wants_long_content(std::string_view owner_text);

/// True when the utterance starts like a question or a request for information ("what", "how", "list", "show", "tell"...).
bool owner_asks_for_content(std::string_view owner_text);

// UTF-8 <-> code point helpers (invalid bytes become U+FFFD).
std::u32string to_u32(std::string_view utf8);
std::string to_utf8(std::u32string_view s);

}  // namespace max::brain
