#include "app/local_intents.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <format>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "ears/fragments.hpp"

namespace max::app {

namespace {

std::vector<std::string> split_words(const std::string& s) {
  std::vector<std::string> w;
  std::string cur;
  for (char c : s) {
    if (c == ' ') {
      if (!cur.empty()) w.push_back(std::move(cur));
      cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) w.push_back(std::move(cur));
  return w;
}

std::string join(const std::vector<std::string>& w, size_t from = 0) {
  std::string s;
  for (size_t i = from; i < w.size(); ++i) s += (s.empty() ? "" : " ") + w[i];
  return s;
}

bool starts_with_words(const std::vector<std::string>& w, std::initializer_list<const char*> prefix) {
  if (w.size() < prefix.size()) return false;
  size_t i = 0;
  for (const char* p : prefix)
    if (w[i++] != p) return false;
  return true;
}

// The wake words are already gone (normalise_heard).  Drop polite padding around the request: "max", "please", "can you ...".
std::vector<std::string> strip_padding(std::vector<std::string> w) {
  static const std::vector<std::vector<const char*>> lead = {{"max"}, {"please"}, {"can", "you"}, {"could", "you"}, {"would", "you"},
                                                              {"will", "you"}, {"go", "ahead", "and"}, {"just"}};
  for (bool again = true; again && !w.empty();) {
    again = false;
    for (const auto& l : lead) {
      bool match = w.size() > l.size();
      for (size_t i = 0; match && i < l.size(); ++i) match = w[i] == l[i];
      if (!match) continue;
      w.erase(w.begin(), w.begin() + static_cast<std::ptrdiff_t>(l.size()));
      again = true;
      break;
    }
  }
  for (bool again = true; again && w.size() > 1;) {
    again = false;
    if (w.back() == "please" || w.back() == "max") {
      w.pop_back();
      again = true;
    } else if (w.size() > 2 && w[w.size() - 2] == "for" && w.back() == "me") {
      w.pop_back();
      w.pop_back();
      again = true;
    }
  }
  return w;
}

struct Target {
  const char* shown;   // spoken / noted name
  const char* target;  // what desktop_open_app is given
};

const std::map<std::string, Target>& apps() {
  static const std::map<std::string, Target> m = {
      {"calculator", {"Calculator", "calc"}},
      {"calc", {"Calculator", "calc"}},
      {"notepad", {"Notepad", "notepad"}},
      {"paint", {"Paint", "mspaint"}},
      {"file explorer", {"File Explorer", "explorer"}},
      {"explorer", {"File Explorer", "explorer"}},
      {"task manager", {"Task Manager", "taskmgr"}},
      {"settings", {"Settings", "ms-settings:"}},
      {"windows settings", {"Settings", "ms-settings:"}},
      {"chrome", {"Chrome", "chrome"}},
      {"google chrome", {"Chrome", "chrome"}},
      {"edge", {"Edge", "msedge"}},
      {"microsoft edge", {"Edge", "msedge"}},
      {"firefox", {"Firefox", "firefox"}},
      {"word", {"Word", "winword"}},
      {"microsoft word", {"Word", "winword"}},
      {"excel", {"Excel", "excel"}},
      {"microsoft excel", {"Excel", "excel"}},
      {"powerpoint", {"PowerPoint", "powerpnt"}},
      {"microsoft powerpoint", {"PowerPoint", "powerpnt"}},
      {"outlook", {"Outlook", "outlook"}},
      {"spotify", {"Spotify", "spotify"}},
      {"snipping tool", {"Snipping Tool", "snippingtool"}},
      {"camera", {"Camera", "microsoft.windows.camera:"}},
      {"vs code", {"VS Code", "code"}},
      {"visual studio code", {"VS Code", "code"}},
  };
  return m;
}

const std::map<std::string, Target>& sites() {
  static const std::map<std::string, Target> m = {
      {"youtube", {"YouTube", "https://www.youtube.com"}},
      {"gmail", {"Gmail", "https://mail.google.com"}},
      {"google", {"Google", "https://www.google.com"}},
      {"google maps", {"Google Maps", "https://maps.google.com"}},
      {"google drive", {"Google Drive", "https://drive.google.com"}},
      {"google calendar", {"Google Calendar", "https://calendar.google.com"}},
      {"github", {"GitHub", "https://github.com"}},
      {"reddit", {"Reddit", "https://www.reddit.com"}},
      {"wikipedia", {"Wikipedia", "https://www.wikipedia.org"}},
      {"netflix", {"Netflix", "https://www.netflix.com"}},
      {"amazon", {"Amazon", "https://www.amazon.com"}},
      {"linkedin", {"LinkedIn", "https://www.linkedin.com"}},
      {"facebook", {"Facebook", "https://www.facebook.com"}},
      {"instagram", {"Instagram", "https://www.instagram.com"}},
      {"twitch", {"Twitch", "https://www.twitch.tv"}},
      {"stack overflow", {"Stack Overflow", "https://stackoverflow.com"}},
      {"hacker news", {"Hacker News", "https://news.ycombinator.com"}},
  };
  return m;
}

// Rotating confirmations.  A plain counter (not random) so tests can pin it with seed_local_replies().
std::atomic<unsigned> g_reply_turn{0};

std::string done_line() {
  static const char* v[] = {"Done.", "Sorted.", "Yep, got it.", "All set.", "There you go."};
  return v[g_reply_turn.fetch_add(1) % std::size(v)];
}

std::string opened_line(const std::string& shown) {
  switch (g_reply_turn.fetch_add(1) % 3) {
    case 0: return "Opened " + shown + ".";
    case 1: return shown + " is up.";
    default: return "Here's " + shown + ".";
  }
}

LocalIntent answer(IntentKind k) {
  LocalIntent i;
  i.kind = k;
  return i;
}

LocalIntent open_intent(IntentKind k, const Target& t) {
  LocalIntent i;
  i.kind = k;
  i.tool = "desktop_open_app";
  i.input = {{"target", t.target}};
  i.spoken = opened_line(t.shown);
  i.summary = std::string("opened ") + t.shown;
  return i;
}

LocalIntent key_intent(IntentKind k, const char* keys, const char* summary) {
  LocalIntent i;
  i.kind = k;
  i.tool = "desktop_press_keys";
  i.input = {{"keys", keys}};
  i.spoken = done_line();
  i.summary = summary;
  return i;
}

// Volume up/down: read the volume, then set it 10 points higher or lower (two desktop_set_volume calls, both through the gate).  Not
// key presses: they would be judged against, and sent to, whatever window is in front.
LocalIntent volume_intent(int step, const char* summary) {
  LocalIntent i;
  i.kind = IntentKind::Volume;
  i.tool = "desktop_set_volume";
  i.input = nlohmann::json::object();
  i.volume_step = step;
  i.spoken = done_line();
  i.summary = summary;
  return i;
}

LocalIntent mute_intent(bool mute) {
  LocalIntent i;
  i.kind = IntentKind::Mute;
  i.tool = "desktop_set_volume";
  i.input = {{"mute", mute}};
  i.spoken = done_line();
  i.summary = mute ? "muted the sound" : "unmuted the sound";
  return i;
}

const std::set<std::string> kTime = {"what time is it", "what time is it now", "what time is it right now", "what's the time", "whats the time",
                                     "what is the time", "what's the time now", "what is the time now", "what's the time right now",
                                     "what is the time right now", "what's the current time", "what is the current time", "tell me the time",
                                     "tell me what time it is", "do you know what time it is", "do you have the time", "have you got the time",
                                     "got the time", "current time", "what time is it currently"};
const std::set<std::string> kDate = {"what's the date", "whats the date", "what is the date", "what's today's date", "whats todays date",
                                     "what is today's date", "what is todays date", "what's the date today", "what is the date today",
                                     "what date is it", "what date is it today", "what's todays date", "tell me the date", "tell me today's date",
                                     "what's the current date", "what is the current date", "today's date", "todays date"};
const std::set<std::string> kDay = {"what day is it", "what day is it today", "what day is today", "what's today", "whats today", "what is today",
                                    "what day of the week is it", "what day of the week is it today", "which day is it", "which day is it today",
                                    "what's the day", "what is the day", "what's the day today", "what is the day today", "what day of the week is today"};
const std::set<std::string> kVolumeUp = {"volume up", "turn the volume up", "turn volume up", "turn up the volume", "turn up volume", "louder",
                                         "make it louder", "raise the volume", "raise volume", "increase the volume", "increase volume",
                                         "turn the sound up", "a bit louder", "a little louder", "volume higher"};
const std::set<std::string> kVolumeDown = {"volume down", "turn the volume down", "turn volume down", "turn down the volume", "turn down volume",
                                           "quieter", "make it quieter", "lower the volume", "lower volume", "decrease the volume",
                                           "decrease volume", "turn the sound down", "a bit quieter", "a little quieter", "volume lower"};
const std::set<std::string> kMute = {"mute", "mute the volume", "mute the sound", "mute it", "mute the audio", "mute sound", "mute volume"};
const std::set<std::string> kUnmute = {"unmute", "unmute the volume", "unmute the sound", "unmute it", "unmute the audio", "unmute sound", "unmute volume"};
const std::set<std::string> kPlayPause = {"pause", "pause the music", "pause music", "pause the song", "pause the video", "pause playback",
                                          "pause it", "resume", "resume the music", "resume music", "resume the song", "resume the video",
                                          "resume playback", "unpause", "unpause the music", "unpause it"};
const std::set<std::string> kNext = {"next song", "next track", "skip this song", "skip this track", "skip song", "skip track", "skip the song",
                                     "skip the track", "play the next song", "play the next track", "play next song"};
const std::set<std::string> kPrevious = {"previous song", "previous track", "play the previous song", "play the previous track", "last song",
                                         "last track", "go back a song", "play previous song"};

const std::set<std::string> kUploads = {"open my uploads folder", "open the uploads folder", "open uploads folder", "open my uploads", "open the uploads",
                                        "open max uploads", "open max uploads folder", "open my upload folder", "open the upload folder",
                                        "show my uploads", "show my uploads folder", "show the uploads folder", "show me my uploads",
                                        "open the photos i sent", "open my photos i sent", "show the photos i sent", "show my photos i sent"};

bool any_of_words(const std::vector<std::string>& w, std::initializer_list<const char*> set) {
  for (const auto& x : w)
    for (const char* c : set)
      if (x == c) return true;
  return false;
}

// "share my screen to the TV", "stop sharing", "mute the TV".  Conjunctive: every word must be one of the known ones (so "share my screen
// on zoom" and "share this link" go to the model) and the verb, noun and destination must all be there.
LocalIntent screen_share_intent(const char* action, const char* summary, bool ack) {
  LocalIntent i;
  i.kind = IntentKind::ScreenShare;
  i.tool = "screen_share";
  i.input = {{"action", action}};
  i.spoken = done_line();
  i.summary = summary;
  i.speak_tool_text = true;
  i.speak_failure = true;
  if (ack) i.ack = "Connecting to the TV.";
  return i;
}

LocalIntent match_screen_share(std::vector<std::string> w) {
  // Whisper spellings: "screenshare" / "screen-share", "n 95".
  std::vector<std::string> n;
  for (size_t k = 0; k < w.size(); ++k) {
    if (w[k] == "screenshare" || w[k] == "screensharing") {
      n.push_back("screen");
      n.push_back(w[k] == "screenshare" ? "share" : "sharing");
    } else if (w[k] == "n" && k + 1 < w.size() && w[k + 1] == "95") {
      n.push_back("n95");
      ++k;
    } else {
      n.push_back(w[k]);
    }
  }
  w = std::move(n);
  if (w.empty() || w.size() > 10) return {};
  const std::string phrase = join(w);

  static const std::set<std::string> vocab = {
      "the", "my", "a", "an", "to", "on", "onto", "it", "this", "now", "as", "second", "again", "big", "screen", "laptop", "desktop", "display",
      "monitor", "tv", "television", "triton", "tritan", "n95", "box", "share", "sharing", "mirror", "mirroring", "cast", "casting", "show",
      "put", "send", "project", "throw", "extend", "extending", "extended", "stop", "end", "quit", "cancel", "disconnect", "make", "use", "turn",
      "off", "sound", "audio", "volume", "mute", "unmute"};
  static const std::set<std::string> bare = {"share my screen", "share the screen", "share my screen please", "screen share", "screen sharing",
                                             "mirror my screen", "mirror my laptop", "cast my screen", "cast my laptop"};
  static const std::set<std::string> status = {"am i sharing", "am i sharing my screen", "is my screen shared", "is my screen on the tv",
                                               "is the tv showing my screen"};
  if (status.count(phrase)) return screen_share_intent("status", "checked whether the screen is shared", false);
  if (bare.count(phrase)) return screen_share_intent("share_mirror", "shared the screen to the TV", true);
  for (const auto& x : w)
    if (!vocab.count(x)) return {};

  const bool dest = any_of_words(w, {"tv", "television", "triton", "tritan", "n95"}) || phrase.find("big screen") != std::string::npos;
  const bool noun = any_of_words(w, {"screen", "laptop", "desktop", "display"});
  if (any_of_words({w[0]}, {"stop", "end", "quit", "cancel", "disconnect"})) {
    const std::vector<std::string> rest(w.begin() + 1, w.end());
    const bool ok = w[0] == "disconnect" ? any_of_words(rest, {"tv", "television", "triton", "laptop"})
                                         : any_of_words(rest, {"sharing", "mirroring", "casting", "extending", "share", "mirror", "cast"});
    return ok ? screen_share_intent("stop", "stopped sharing the screen", false) : LocalIntent{};
  }
  if (dest && !noun && any_of_words(w, {"mute", "unmute", "sound", "audio", "volume"})) {
    const bool on = any_of_words(w, {"unmute"}) || (!any_of_words(w, {"mute"}) && !any_of_words(w, {"off"}));
    return screen_share_intent(on ? "sound_on" : "sound_off", on ? "turned the TV sound on" : "turned the TV sound off", false);
  }
  if ((any_of_words(w, {"extend", "extending", "extended"}) && noun) ||
      (any_of_words(w, {"second"}) && any_of_words(w, {"screen", "monitor", "display"}) && dest))
    return screen_share_intent("share_extend", "extended the screen to the TV", true);
  if (any_of_words(w, {"share", "mirror", "cast", "show", "put", "send", "display", "project", "throw"}) && noun && dest)
    return screen_share_intent("share_mirror", "shared the screen to the TV", true);
  return {};
}

}  // namespace

LocalClock local_clock_now() {
  SYSTEMTIME st;
  GetLocalTime(&st);
  LocalClock c;
  c.year = st.wYear;
  c.month = st.wMonth;
  c.day = st.wDay;
  c.weekday = st.wDayOfWeek;
  c.hour = st.wHour;
  c.minute = st.wMinute;
  return c;
}

LocalIntent match_local_intent(std::string_view heard) {
  std::vector<std::string> w = strip_padding(split_words(ears::normalise_heard(heard)));
  if (w.empty() || w.size() > 10) return {};
  const std::string phrase = join(w);

  if (kTime.count(phrase)) return answer(IntentKind::Time);
  if (kDate.count(phrase)) return answer(IntentKind::Date);
  if (kDay.count(phrase)) return answer(IntentKind::Day);
  if (kVolumeUp.count(phrase)) return volume_intent(+10, "turned the volume up");
  if (kVolumeDown.count(phrase)) return volume_intent(-10, "turned the volume down");
  if (kMute.count(phrase)) return mute_intent(true);
  if (kUnmute.count(phrase)) return mute_intent(false);
  if (kPlayPause.count(phrase)) return key_intent(IntentKind::Media, "playpause", "pressed play/pause");
  if (kNext.count(phrase)) return key_intent(IntentKind::Media, "nexttrack", "skipped to the next track");
  if (kPrevious.count(phrase)) return key_intent(IntentKind::Media, "prevtrack", "went back to the previous track");

  if (kUploads.count(phrase)) {
    // The phone remote's photo uploads (docs/PHONE_PLAN.md): the app puts the folder path in "target".
    LocalIntent i = open_intent(IntentKind::OpenUploads, {"the uploads folder", ""});
    i.spoken = "Opened your uploads folder.";
    return i;
  }
  if (auto sh = match_screen_share(w)) return sh;
  if (w.size() > 8) return {};

  // "open the calculator", "launch chrome", "go to youtube dot com", "open the reddit website" ...
  bool open_verb = false, go_verb = false;
  size_t skip = 0;
  if (starts_with_words(w, {"open", "up"})) { open_verb = true; skip = 2; }
  else if (starts_with_words(w, {"open"}) || starts_with_words(w, {"launch"}) || starts_with_words(w, {"start"})) { open_verb = true; skip = 1; }
  else if (starts_with_words(w, {"go", "to"})) { go_verb = true; skip = 2; }
  else if (starts_with_words(w, {"take", "me", "to"})) { go_verb = true; skip = 3; }
  else if (starts_with_words(w, {"pull", "up"}) || starts_with_words(w, {"bring", "up"})) { go_verb = true; skip = 2; }
  if (!open_verb && !go_verb) return {};
  std::vector<std::string> rest(w.begin() + static_cast<std::ptrdiff_t>(skip), w.end());
  if (!rest.empty() && rest.front() == "the") rest.erase(rest.begin());
  // trailing nouns: "the calculator app", "the reddit website", "youtube dot com"
  for (bool again = true; again && rest.size() > 1;) {
    again = false;
    const std::string& last = rest.back();
    if (last == "app" || last == "application" || last == "program" || last == "website" || last == "site" || last == "page" || last == "com") {
      rest.pop_back();
      again = true;
      if (!rest.empty() && rest.back() == "dot") rest.pop_back();
    }
  }
  if (rest.empty()) return {};
  const std::string name = join(rest);
  if (open_verb) {
    if (auto it = apps().find(name); it != apps().end()) return open_intent(IntentKind::OpenApp, it->second);
  }
  if (auto it = sites().find(name); it != sites().end()) return open_intent(IntentKind::OpenSite, it->second);
  return {};
}

void seed_local_replies(unsigned seed) { g_reply_turn = seed; }

// "open chrome and then open youtube": split on and / then / and then; every clause must be a plain local action (no answers, no
// screen share, no uploads), at most 3 clauses; otherwise empty and the caller falls back to the single match / the model.
std::vector<LocalIntent> match_local_compound(std::string_view heard) {
  const std::vector<std::string> w = split_words(ears::normalise_heard(heard));
  if (w.size() > 24) return {};
  std::vector<std::string> clauses(1);
  for (size_t k = 0; k < w.size(); ++k) {
    if (w[k] == "and" || w[k] == "then") {
      while (k + 1 < w.size() && (w[k + 1] == "and" || w[k + 1] == "then")) ++k;
      clauses.emplace_back();
    } else {
      clauses.back() += (clauses.back().empty() ? "" : " ") + w[k];
    }
  }
  if (clauses.size() < 2 || clauses.size() > 3) return {};
  std::vector<LocalIntent> out;
  for (const auto& c : clauses) {
    LocalIntent i = match_local_intent(c);
    const bool ok = i.kind == IntentKind::OpenApp || i.kind == IntentKind::OpenSite || i.kind == IntentKind::Volume ||
                    i.kind == IntentKind::Mute || i.kind == IntentKind::Media;
    if (!ok) return {};
    out.push_back(std::move(i));
  }
  return out;
}

std::string compound_spoken(const std::vector<LocalIntent>& parts) {
  std::vector<std::string> names;
  for (const auto& p : parts) {
    if (p.kind != IntentKind::OpenApp && p.kind != IntentKind::OpenSite) return done_line();
    names.push_back(p.summary.substr(std::min<size_t>(7, p.summary.size())));  // after "opened "
  }
  std::string list;
  for (size_t k = 0; k < names.size(); ++k) list += (k == 0 ? "" : k + 1 == names.size() ? " and " : ", ") + names[k];
  return opened_line(list);
}

std::string local_answer(IntentKind kind, const LocalClock& now) {
  static const char* days[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
  static const char* months[] = {"January", "February", "March",     "April",   "May",      "June",
                                 "July",    "August",   "September", "October", "November", "December"};
  const char* day_name = days[((now.weekday % 7) + 7) % 7];
  switch (kind) {
    case IntentKind::Time: {
      int h12 = now.hour % 12;
      if (h12 == 0) h12 = 12;
      const char* ampm = now.hour < 12 ? "AM" : "PM";
      if (now.minute == 0) return std::format("It's {} {}.", h12, ampm);
      return std::format("It's {}:{:02d} {}.", h12, now.minute, ampm);
    }
    case IntentKind::Date: {
      const int d = now.day;
      const char* suffix = (d % 100 >= 11 && d % 100 <= 13) ? "th" : d % 10 == 1 ? "st" : d % 10 == 2 ? "nd" : d % 10 == 3 ? "rd" : "th";
      const int m = std::min(std::max(now.month, 1), 12);
      return std::format("It's {}, {} {}{}.", day_name, months[m - 1], d, suffix);
    }
    case IntentKind::Day: return std::format("It's {}.", day_name);
    default: return {};
  }
}

}  // namespace max::app
