#include "app/commands.hpp"

#include <random>
#include <regex>
#include <set>

#include "ears/fragments.hpp"

namespace max::app {

namespace {
const std::set<std::string> kCancel = {"stop", "stop it", "stop that", "stop talking", "never mind", "nevermind", "cancel",
                                       "cancel that", "cancel it", "forget it"};
const std::set<std::string> kSleep = {"go to sleep", "goodbye", "good bye", "bye", "bye bye", "good night", "goodnight"};
const std::set<std::string> kExit = {"shut down max", "shutdown max", "exit max", "quit max", "close max", "stop max"};
const std::set<std::string> kDone = {
    "no thanks", "no thank you", "nothing else", "nothing more", "all good", "all set", "that will be all", "i'm good",
    "im good", "i'm done", "im done", "we're done", "were done", "we're good", "were good", "i'm all set", "im all set",
    "that's all", "thats all", "that's it", "thats it", "that is all", "that's everything", "thats everything",
    "that's enough", "thats enough"};

std::string strip_please_max(std::string s) {
  static const std::regex lead(R"(^(please )?(max )?)");
  static const std::regex tail(R"(( please| max)$)");
  s = std::regex_replace(s, lead, "");
  return std::regex_replace(s, tail, "");
}

bool is_done(std::string s) {
  if (s.empty()) return false;
  static const std::regex done_re(
      R"(^(?:thanks|thank you|cheers)(?: so much| very much| a lot| again)?(?: that's| thats| that is| that will be| that'll be)? ?(?:all|it|everything|enough)?(?: for now| for today)?$)");
  static const std::regex done_lead(
      R"(^(?:(?:ok|okay|alright|all right|great|cool|perfect|awesome|nice|no|nope|yeah|yes) )+)");
  if (!kDone.count(s)) s = std::regex_replace(s, done_lead, "");
  return kDone.count(s) > 0 || std::regex_match(s, done_re) || ears::is_closing(s);
}
}  // namespace

std::string local_command(std::string_view text) {
  std::string s = ears::normalise_heard(text);
  if (kExit.count(s)) return "exit";
  s = strip_please_max(s);
  if (kCancel.count(s)) return "cancel";
  if (kSleep.count(s)) return "sleep";
  return is_done(s) ? "done" : "";
}

std::string interrupt_note(const std::vector<std::string>& spoken) {
  std::string said;
  if (!spoken.empty()) {
    // last sentence, first 160 code points, stripped
    const std::string& s = spoken.back();
    size_t i = 0, cps = 0;
    while (i < s.size() && cps < 160) {
      unsigned char c = static_cast<unsigned char>(s[i]);
      i += c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
      ++cps;
    }
    said = s.substr(0, i);
    const auto b = said.find_first_not_of(" \t\r\n");
    const auto e = said.find_last_not_of(" \t\r\n");
    said = b == std::string::npos ? std::string() : said.substr(b, e - b + 1);
  }
  const std::string tail = said.empty() ? std::string() : " You had just said: \"" + said + "\".";
  return "[The user interrupted your previous answer." + tail + " Their interruption follows.] ";
}

std::string pick_varied(const std::vector<std::string>& options, const std::string& last) {
  std::vector<std::string> pool;
  for (const auto& o : options)
    if (o != last) pool.push_back(o);
  if (pool.empty()) pool = options;
  if (pool.empty()) return {};
  static thread_local std::mt19937 rng{std::random_device{}()};
  return pool[std::uniform_int_distribution<size_t>(0, pool.size() - 1)(rng)];
}

}  // namespace max::app
