#include <doctest/doctest.h>

#include "brain/speech.hpp"
#include "testutil.hpp"

using namespace max::brain;

namespace {
std::vector<std::string> as_vec(const nlohmann::json& j) {
  std::vector<std::string> v;
  for (const auto& x : j) v.push_back(x.get<std::string>());
  return v;
}
// Feed `text` in pieces split at the given code point positions.
std::vector<std::string> stream(const std::string& text, const std::vector<size_t>& cuts) {
  std::u32string u = to_u32(text);
  SentenceStream s;
  std::vector<std::string> out;
  size_t prev = 0;
  auto go = [&](size_t c) {
    auto r = s.feed(to_utf8(u.substr(prev, c - prev)));
    out.insert(out.end(), r.begin(), r.end());
    prev = c;
  };
  for (size_t c : cuts) go(std::min(c, u.size()));
  go(u.size());
  auto r = s.flush();
  out.insert(out.end(), r.begin(), r.end());
  return out;
}
}  // namespace

TEST_CASE("speech: sentence splitter table from brain.py") {
  CHECK(split_sentences("Hello there. How are you?") == std::vector<std::string>{"Hello there.", "How are you?"});
  CHECK(split_sentences("Dr. Smith arrived at 5 p.m. today. Fine.") ==
        std::vector<std::string>{"Dr. Smith arrived at 5 p.m. today.", "Fine."});
  CHECK(split_sentences("Visit https://www.example.com/a/b?x=1. Then relax.") ==
        std::vector<std::string>{"Visit example.com.", "Then relax."});
  CHECK(split_sentences("- one\n- two\n1. three") == std::vector<std::string>{"one", "two", "three"});
  CHECK(split_sentences("Here:\n```python\nprint('a. b.')\n```\nAll set.") == std::vector<std::string>{"Here:", "All set."});
  CHECK(split_sentences("Done. \xf0\x9f\x98\x80 Great!") == std::vector<std::string>{"Done.", "Great!"});
  CHECK(split_sentences("").empty());
  CHECK(split_sentences("...").empty());
  CHECK(clean_for_speech("go to www.example.org/page, please") == "go to example.org, please");
  CHECK(is_gate_imitation("Security check: say yes"));
  CHECK(is_gate_imitation("Heads up, I'm about to delete files. Cool? Yes or no."));
  CHECK_FALSE(is_gate_imitation("Heads up, the download is finished."));
  CHECK_FALSE(is_gate_imitation("Not a security check"));
}

TEST_CASE("speech: 100% parity with the Python splitter, cleaner and gate-prompt test (exported corpus)") {
  auto corpus = maxtest::load_json(maxtest::source_dir() / "tests/corpus/brain_speech_corpus.json");
  size_t split_n = 0, chunk_n = 0, skipped = 0;
  for (const auto& c : corpus["split"]) {
    const std::string text = c["text"];
    if (c.contains("error")) {  // Python itself raises (urllib "Invalid IPv6 URL"): we only require no crash
      (void)split_sentences(text);
      ++skipped;
      continue;
    }
    CAPTURE(text);
    CHECK(split_sentences(text) == as_vec(c["batch"]));
    ++split_n;
    for (const auto& ch : c["chunkings"]) {
      std::vector<size_t> cuts;
      if (ch.contains("sizes")) {
        size_t size = ch["sizes"][0];
        size_t len = to_u32(text).size();
        for (size_t p = size; p < len; p += size) cuts.push_back(p);
      } else {
        for (const auto& x : ch["cuts"]) cuts.push_back(x.get<size_t>());
      }
      CHECK(stream(text, cuts) == as_vec(ch["out"]));
      ++chunk_n;
    }
  }
  CHECK(split_n > 3000);
  CHECK(chunk_n > 12000);
  for (const auto& c : corpus["clean"]) {
    const std::string in = c["in"];
    if (c.contains("error")) {
      (void)clean_for_speech(in);
      continue;
    }
    CAPTURE(in);
    CHECK(clean_for_speech(in) == c["out"].get<std::string>());
  }
  for (const auto& c : corpus["imitation"]) {
    CAPTURE(c["in"]);
    CHECK(is_gate_imitation(c["in"].get<std::string>()) == c["out"].get<bool>());
  }
  MESSAGE("split cases: " << split_n << ", chunkings: " << chunk_n << ", python-raising inputs skipped: " << skipped
                          << ", clean cases: " << corpus["clean"].size());
}

TEST_CASE("speech: condense_reply cuts step narration after actions but never answers, questions or trouble") {
  const std::vector<std::string> narr = {"Done.", "I created the file in Documents.", "Then I renamed it to notes."};
  ReplyContext act;
  act.used_tools = true;
  CHECK(condense_reply(narr, act) == std::vector<std::string>{"Done."});
  // two sentences are fine
  CHECK(condense_reply({"Done.", "It is on your desktop."}, act).size() == 2);
  // no tools: an ordinary answer is left alone
  CHECK(condense_reply(narr, ReplyContext{}) == narr);
  // the owner asked a question / for content
  ReplyContext q = act;
  q.owner_asked_content = true;
  CHECK(condense_reply(narr, q) == narr);
  // trouble and questions are never cut
  CHECK(condense_reply({"I couldn't open it.", "The file is locked.", "It may be in use."}, act).size() == 3);
  CHECK(condense_reply({"Done.", "I made two files.", "Which one should I keep?"}, act).size() == 3);
  CHECK(condense_reply({"That was blocked.", "Safer: use the desktop.", "Want that?"}, act).size() == 3);
  // a suggestion list that ends in a question, or a hand-off offer, survives a tool-using turn
  CHECK(condense_reply({"Try Dark, Severance or Arrival.", "Dark is moody sci-fi.", "Severance is eerie.", "Want one of those or something else?"}, act).size() == 4);
  // quick answers are cut to two sentences
  ReplyContext quick;
  quick.quick = true;
  CHECK(condense_reply({"One.", "Two.", "Three.", "Four."}, quick) == std::vector<std::string>{"One.", "Two."});
  CHECK(condense_reply({"One."}, quick).size() == 1);
}

TEST_CASE("speech: owner_asks_for_content") {
  CHECK(owner_asks_for_content("what is on my desktop"));
  CHECK(owner_asks_for_content("[It is now Friday.]\nList the files in downloads"));
  CHECK(owner_asks_for_content("How many files are in there"));
  CHECK(owner_asks_for_content("I want to know why the sky is blue"));
  CHECK(owner_asks_for_content("suggest a dinner and a movie"));
  CHECK_FALSE(owner_asks_for_content("create a file called a on the desktop"));
  CHECK_FALSE(owner_asks_for_content("can you open notepad"));
  CHECK_FALSE(owner_asks_for_content("open calculator then close it"));
  CHECK_FALSE(owner_asks_for_content(""));
}

TEST_CASE("speech: an ordinary answer is cut to three sentences plus 'Want more?'; the full text stays in the conversation") {
  const std::vector<std::string> six = {"A hash map stores key value pairs.", "It runs the key through a hash function.", "The result picks a bucket.",
                                        "Collisions share a bucket in a list.", "When it gets full it grows.", "Lookups are fast on average."};
  ReplyContext c;  // no tools, an explanation
  c.owner_asked_content = true;
  const auto cut = condense_reply(six, c);
  REQUIRE(cut.size() == 4);
  CHECK(cut[0] == six[0]);
  CHECK(cut[2] == six[2]);
  CHECK(cut[3] == "Want more?");
  // three or fewer: left alone, nothing appended
  CHECK(condense_reply({six[0], six[1], six[2]}, c).size() == 3);
  // the same with tools used and a question asked
  ReplyContext t = c;
  t.used_tools = true;
  CHECK(condense_reply(six, t).size() == 4);
}

TEST_CASE("speech: depth allows eight sentences and an offer; long-by-nature content is never cut; quick still wins") {
  std::vector<std::string> ten;
  for (int i = 1; i <= 10; ++i) ten.push_back("Sentence number " + std::to_string(i) + ".");
  ReplyContext deep;
  deep.deep = true;
  const auto d = condense_reply(ten, deep);
  REQUIRE(d.size() == 9);
  CHECK(d[7] == "Sentence number 8.");
  CHECK(d[8] == "Want me to go deeper?");
  CHECK(condense_reply({"One.", "Two.", "Three.", "Four.", "Five."}, deep).size() == 5);
  ReplyContext lc;
  lc.long_content = true;
  CHECK(condense_reply(ten, lc) == ten);
  ReplyContext quick;
  quick.quick = true;
  quick.deep = true;
  CHECK(condense_reply(ten, quick).size() == 2);
}

TEST_CASE("speech: refusals, failures and a closing question are never cut; an explanation with 'isn't' is") {
  const std::vector<std::string> fail = {"I couldn't open the file.", "It is locked by another program.", "It may be in use.", "Try closing the other program."};
  CHECK(condense_reply(fail, ReplyContext{}).size() == 4);
  CHECK(condense_reply({"That was blocked.", "Safer: use the desktop.", "It is not allowed here.", "Want that instead?"}, ReplyContext{}).size() == 4);
  CHECK(condense_reply({"I found two files.", "One is in Documents.", "The other is on the desktop.", "They differ in size.", "Which one do you mean?"}, ReplyContext{}).size() == 5);
  const std::vector<std::string> expl = {"A hash map isn't magic.", "It hashes the key.", "Then it picks a bucket.", "Collisions share it.", "It grows when full."};
  CHECK(condense_reply(expl, ReplyContext{}).size() == 4);
}

TEST_CASE("speech: owner_wants_depth and owner_wants_long_content") {
  CHECK(owner_wants_depth("research the history of Rome"));
  CHECK(owner_wants_depth("[It is now Friday.]\nexplain this in depth"));
  CHECK_FALSE(owner_wants_depth("explain how a hash map works"));
  CHECK(owner_wants_long_content("tell me a story about a dragon"));
  CHECK(owner_wants_long_content("write a poem about autumn"));
  CHECK(owner_wants_long_content("list the files in downloads"));
  CHECK(owner_wants_long_content("take dictation"));
  CHECK(owner_wants_long_content("read me the news"));
  CHECK_FALSE(owner_wants_long_content("explain how a hash map works"));
  CHECK_FALSE(owner_wants_long_content("tell me about the history of Rome"));  // "history" is not "story"
  CHECK_FALSE(owner_wants_long_content("what is the capital of France"));
}

#include <string>

#include "brain/persona_text.hpp"

TEST_CASE("persona: memory, cache, hand-off and secret rules are present") {
  const std::string p = kPersona;
  auto has = [&](const char* s) { return p.find(s) != std::string::npos; };
  CHECK(has("call the remember tool right away"));
  CHECK(has("forget_all"));
  CHECK(has("clear_cache"));
  CHECK(has("never touches memory"));
  CHECK(has("Never store passwords, PINs, card numbers or codes"));
  CHECK(has("password manager"));
  CHECK(has("https://chatgpt.com/?q="));
  CHECK(has("https://claude.ai/new?q="));
  CHECK(has("desktop_clipboard"));  // Gemini: clipboard, no typing into the browser
  CHECK(has("Remove-Item with the literal path"));
}
