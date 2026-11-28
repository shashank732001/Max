#include "brain/router.hpp"

#include <algorithm>
#include <cctype>
#include <vector>

namespace max::brain {

namespace {

std::string lower(std::string s) {
  for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// Words of the utterance (letters, digits and apostrophes); everything else separates.
std::vector<std::string> words_of(const std::string& low) {
  std::vector<std::string> w;
  std::string cur;
  for (char c : low) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '\'') {
      cur.push_back(c);
    } else if (!cur.empty()) {
      w.push_back(std::move(cur));
      cur.clear();
    }
  }
  if (!cur.empty()) w.push_back(std::move(cur));
  return w;
}

// " a b c " framing makes phrase matches whole-word.
std::string framed(const std::vector<std::string>& w) {
  std::string s = " ";
  for (const auto& x : w) s += x + " ";
  return s;
}

bool has(const std::string& framed_text, const char* phrase) {
  return framed_text.find(std::string(" ") + phrase + " ") != std::string::npos;
}
bool has_any(const std::string& f, std::initializer_list<const char*> phrases) {
  for (const char* p : phrases)
    if (has(f, p)) return true;
  return false;
}

// Drop the app's bracketed notes ("[Earlier fragments ... superseded ...]", "[It is now ...]") before the request.
std::string strip_notes(std::string text) {
  for (;;) {
    size_t a = text.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    text.erase(0, a);
    if (text[0] != '[') return text;
    size_t nl = text.find('\n');
    if (nl == std::string::npos) return text;
    size_t close = text.rfind(']', nl);
    if (close == std::string::npos) return text;
    text.erase(0, nl + 1);
  }
}

// "use opus", "with sonnet", "switch to haiku", "opus for this" ...
bool names_model(const std::string& f, const char* model) {
  static const char* lead[] = {"use", "with", "switch to", "go with", "ask", "try", "using"};
  for (const char* l : lead)
    if (has(f, (std::string(l) + " " + model).c_str())) return true;
  return has(f, (std::string(model) + " for this").c_str()) || has(f, (std::string(model) + " for that").c_str());
}

bool trivial_command(const std::vector<std::string>& w) {
  if (w.empty() || w.size() > 4) return false;
  static const char* first[] = {"stop", "pause", "play", "resume", "next", "previous", "skip", "mute", "unmute", "volume", "louder",
                                "quieter", "thanks", "thank", "ok", "okay", "yes", "yeah", "no", "nope", "cancel", "never", "open",
                                "close", "minimize", "maximize", "hello", "hi", "hey", "good", "cheers", "great", "cool", "nice"};
  for (const char* f : first)
    if (w[0] == f) return true;
  return w[0] == "what" && w.size() >= 2 && w.size() <= 4 && (w[1] == "time" || w[1] == "time's" || w[1] == "day");
}

// A follow-up is plausibly about the same topic when it leans on what was just said: a continuation word, a bare "why?" or
// "tell me more", or a pronoun pointing back ("is that right", "the second one").
bool continues_topic(const std::vector<std::string>& w, const std::string& f) {
  if (w.empty()) return false;
  if (w[0] == "and" || w[0] == "also" || w[0] == "but" || w[0] == "so") return true;
  if (w.size() <= 3 && (w[0] == "why" || w[0] == "how" || w[0] == "more" || w[0] == "really")) return true;
  if (has_any(f, {"tell me more", "go on", "go deeper", "elaborate", "keep going", "what about", "how about", "what do you mean",
                  "can you explain", "give me an example", "for example", "in more detail", "more detail", "say more", "the other one",
                  "the second one", "the first one", "the last one", "the third one"}))
    return true;
  if (w.size() <= 10)
    for (const char* p : {"it", "that", "this", "those", "these", "they", "them", "its", "their", "he", "she", "his", "her"})
      if (has(f, p)) return true;
  return false;
}

// "quick answer", "briefly", "in one sentence": a brevity cue that beats every depth cue.
bool brevity_cue(const std::string& f) {
  return has_any(f, {"quick answer", "quick one", "quickly", "keep it quick", "short answer", "be quick", "briefly", "in brief", "in short",
                     "in one sentence", "in a sentence", "in one line", "in a line", "one sentence", "one liner", "in a few words",
                     "in a word", "in a few sentences", "in two sentences", "in three sentences", "keep it short", "keep it brief", "tldr", "the short version"});
}

constexpr size_t kDeepWords = 45;     // a long multi-part question
constexpr size_t kStandardWords = 14;  // several clauses

}  // namespace

const char* tier_name(Tier t) {
  switch (t) {
    case Tier::Light: return "light";
    case Tier::Standard: return "standard";
    case Tier::Deep: return "deep";
  }
  return "light";
}

std::optional<Tier> parse_tier(std::string_view name) {
  const std::string n = lower(std::string(name));
  if (n == "light" || n == "haiku") return Tier::Light;
  if (n == "standard" || n == "sonnet") return Tier::Standard;
  if (n == "deep" || n == "opus") return Tier::Deep;
  return std::nullopt;
}

RouteDecision route_tier(const std::string& text_in, Tier prev, bool followup) {
  const std::string text = strip_notes(text_in);
  const std::vector<std::string> w = words_of(lower(text));
  const std::string f = framed(w);

  // c. The owner says it.
  if (names_model(f, "opus")) return {Tier::Deep, "owner asked for Opus"};
  if (names_model(f, "sonnet")) return {Tier::Standard, "owner asked for Sonnet"};
  if (names_model(f, "haiku")) return {Tier::Light, "owner asked for Haiku"};
  if (brevity_cue(f)) return {Tier::Light, "owner asked for a quick answer", true};
  if (has_any(f, {"think harder", "think hard", "think more", "think deeply", "think carefully", "think about it harder"})) {
    const Tier up = prev == Tier::Light ? Tier::Standard : Tier::Deep;
    return {up, "owner asked to think harder"};
  }

  // a. Depth cues.
  if (has_any(f, {"research", "researching", "deep dive", "in depth", "in-depth", "thorough", "thoroughly", "investigate",
                  "investigation", "comprehensive", "root cause", "detailed analysis", "detailed report", "in detail",
                  "analyse thoroughly", "analyze thoroughly"}))
    return {Tier::Deep, "depth cue"};
  if (w.size() >= kDeepWords) return {Tier::Deep, "long request"};

  Tier tier = Tier::Light;
  std::string reason = "short command or chat";
  size_t ands = 0;
  for (const auto& x : w) ands += (x == "and" || x == "then" || x == "also");
  for (char c : text) ands += (c == ',' || c == ';');  // each clause of a list counts as a step
  if (has_any(f, {"write", "draft", "compose", "code", "script", "program", "debug", "fix", "refactor", "implement", "summarize",
                  "summarise", "summary", "translate", "rewrite", "organize", "organise", "download", "install", "build", "generate",
                  "plan", "explain", "why", "how does", "how do", "how come", "want to know", "wonder", "curious", "analyse", "analyze", "compare", "look up", "search for", "find out", "email", "essay", "report",
                  "spreadsheet", "calculate", "convert", "edit", "merge", "sort"})) {
    tier = Tier::Standard;
    reason = "writing, coding or multi-step work";
  } else if ((has_any(f, {"and then", "after that", "afterwards", "followed by", "first"}) || ands >= 2) && (w.size() >= 8 || ands >= 3)) {  // a short "open X then close it" stays light
    tier = Tier::Standard;
    reason = "several steps";
  } else if (w.size() >= kStandardWords) {
    tier = Tier::Standard;
    reason = "longer request";
  }

  // Sticky inside one exchange, but only for a follow-up that is plausibly about the same topic; anything else is routed from
  // scratch (a trivial question after a deep answer goes back to light).
  if (followup && prev > tier && !trivial_command(w) && continues_topic(w, f)) return {prev, "follow-up keeps the tier"};
  return {tier, reason};
}

}  // namespace max::brain
