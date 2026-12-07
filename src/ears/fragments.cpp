#include "ears/fragments.hpp"

#include <algorithm>
#include <regex>
#include <set>
#include <sstream>
#include <vector>

namespace max::ears {

namespace {
const std::set<std::string>& stop_words() {
  static const std::set<std::string> s = {"stop", "wait", "hold on", "hang on", "hold up", "one second", "one sec",
                                          "stop talking", "be quiet", "quiet", "enough", "pause", "shush"};
  return s;
}
const std::set<std::string>& short_reply_ok() {
  static const std::set<std::string> s = [] {
    std::set<std::string> r;
    std::istringstream in(
        "yes no yeah yep yup nope ok okay sure stop wait please thanks thank more again next back continue go louder "
        "quieter why how what who when where really right correct exactly cancel repeat skip pause resume play open "
        "close help show tell read call send search find start turn set and also now then so but");
    for (std::string w; in >> w;) r.insert(w);
    return r;
  }();
  return s;
}
const std::set<std::string>& filler_sounds() {
  static const std::set<std::string> s = {"uh", "um", "er", "eh", "hm", "hmm", "mm", "mhm", "oh", "ah", "huh"};
  return s;
}

std::vector<std::string> split_words(const std::string& s) {
  std::vector<std::string> out;
  std::istringstream in(s);
  for (std::string w; in >> w;) out.push_back(w);
  return out;
}
}  // namespace

std::string normalise_heard(std::string_view text) {
  std::string t(text);
  // U+2019 (right single quote) -> '
  for (size_t p = 0; (p = t.find("\xE2\x80\x99", p)) != std::string::npos;) t.replace(p, 3, "'");
  std::string s;
  for (unsigned char c : t) {
    if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
    const bool keep = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '\'';
    s.push_back(keep ? static_cast<char>(c) : ' ');
  }
  std::string out;
  bool space = true;
  for (char c : s) {
    if (c == ' ') {
      if (!space) out.push_back(' ');
      space = true;
    } else {
      out.push_back(c);
      space = false;
    }
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  for (const char* prefix : {"hey max ", "okay max ", "ok max "}) {
    const std::string p(prefix);
    if (out.compare(0, p.size(), p) == 0) out = out.substr(p.size());  // in turn, like the Python loop
  }
  return out;
}

bool is_stop_word(std::string_view text) {
  std::string s = normalise_heard(text);
  static const std::regex lead(R"(^(please )?(max )?)");
  static const std::regex tail(R"(( please| max)$)");
  s = std::regex_replace(s, lead, "");
  s = std::regex_replace(s, tail, "");
  return stop_words().count(s) > 0;
}

bool is_filler_only(std::string_view text) {
  const auto words = split_words(normalise_heard(text));
  for (const auto& w : words)
    if (filler_sounds().count(w) == 0) return false;
  return true;
}

bool is_bare_name(std::string_view text, const std::vector<std::string>& names) {
  static const std::set<std::string> greetings = {"hey", "hay", "hi", "ok", "okay", "yo", "hello"};
  const auto words = split_words(normalise_heard(text));
  if (words.empty() || words.size() > 2) return false;
  bool name = false;
  for (const auto& w : words) {
    if (greetings.count(w) != 0) continue;
    bool is_name = false;
    for (const auto& n : names) is_name = is_name || normalise_heard(n) == w;
    if (!is_name) return false;
    name = true;
  }
  return name;
}

bool is_side_talk(std::string_view text) {
  const auto words = split_words(normalise_heard(text));
  if (words.empty()) return true;
  for (const auto& w : words)
    if (w == "max") return false;
  bool all_filler = true;
  for (const auto& w : words) all_filler = all_filler && filler_sounds().count(w) > 0;
  if (all_filler) return true;
  if (words.size() > 2) return false;
  for (const auto& w : words)
    if (short_reply_ok().count(w)) return false;
  return true;
}

bool is_short_affirmative(std::string_view text) {
  static const std::set<std::string> lead = {"yes", "yeah", "yep", "yup", "sure", "ok", "okay", "please", "do", "go", "absolutely", "definitely"};
  const auto words = split_words(normalise_heard(text));
  return !words.empty() && words.size() <= 5 && lead.count(words[0]) > 0;
}

bool is_closing(std::string_view text) {
  // Closing phrases and harmless filler; anything left over is a real request ("thanks, now open Spotify").
  static const std::vector<std::vector<std::string>> closers = [] {
    std::vector<std::vector<std::string>> r;
    for (const char* p : {"thanks", "thank you", "thankyou", "cheers", "that's all", "thats all", "that is all", "that'll be all", "thatll be all",
                          "that will be all", "that's it", "thats it", "that is it", "that's everything", "thats everything", "that's enough",
                          "thats enough", "nothing else", "nothing more", "i'm good", "im good", "all good", "all set", "never mind", "nevermind",
                          "bye", "goodbye", "good bye", "bye bye", "good night", "goodnight", "see you", "see ya"})
      r.push_back(split_words(p));
    return r;
  }();
  static const std::vector<std::vector<std::string>> fillers = [] {
    std::vector<std::vector<std::string>> r;
    for (const char* p : {"ok", "okay", "alright", "all right", "great", "perfect", "cool", "awesome", "nice", "no", "nope", "yeah", "yes", "yep",
                          "sure", "so much", "very much", "a lot", "again", "for now", "for today", "mate", "man", "max", "please", "and", "later",
                          "soon", "tomorrow"})
      r.push_back(split_words(p));
    return r;
  }();
  const auto words = split_words(normalise_heard(text));
  bool closed = false;
  for (size_t i = 0; i < words.size();) {
    size_t used = 0;
    for (const auto* list : {&closers, &fillers}) {
      for (const auto& ph : *list) {
        if (ph.size() > used && i + ph.size() <= words.size() && std::equal(ph.begin(), ph.end(), words.begin() + i)) {
          used = ph.size();
          closed = closed || list == &closers;
        }
      }
    }
    if (used == 0) return false;
    i += used;
  }
  return closed;
}

}  // namespace max::ears
