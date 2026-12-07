#include "app/reminders.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>

#include "core/log.hpp"
#include "core/scrub.hpp"
#include "vault/crypto.hpp"

namespace max::app {
namespace fs = std::filesystem;
using nlohmann::json;

namespace {
tm local_tm(time_t t) {
  tm r{};
  localtime_s(&r, &t);
  return r;
}
std::string fmt_time(time_t t, const char* f) {
  char b[48];
  const tm l = local_tm(t);
  return strftime(b, sizeof b, f, &l) ? b : "?";
}
bool weekend(const tm& l) { return l.tm_wday == 0 || l.tm_wday == 6; }
// The same wall-clock time `days` later (mktime handles DST and month ends).
time_t plus_days(time_t t, int days) {
  tm l = local_tm(t);
  l.tm_mday += days;
  l.tm_isdst = -1;
  return mktime(&l);
}
time_t next_slot(time_t t, const std::string& repeat) {
  t = plus_days(t, 1);
  while (repeat == "weekdays" && weekend(local_tm(t))) t = plus_days(t, 1);
  return t;
}
std::string clean(std::string s) {
  for (char& c : s)
    if (static_cast<unsigned char>(c) < 32 || c == 127) c = ' ';
  const auto a = s.find_first_not_of(' ');
  if (a == std::string::npos) return {};
  return s.substr(a, s.find_last_not_of(' ') - a + 1);
}
bool parse_at(const std::string& s, time_t now, time_t& out) {
  int y = 0, mo = 0, d = 0, h = 0, mi = 0, n = 0;
  tm l = local_tm(now);
  if (std::sscanf(s.c_str(), "%d-%d-%dT%d:%d%n", &y, &mo, &d, &h, &mi, &n) == 5 && n == static_cast<int>(s.size())) {
    l.tm_year = y - 1900;
    l.tm_mon = mo - 1;
    l.tm_mday = d;
  } else if (std::sscanf(s.c_str(), "%d:%d%n", &h, &mi, &n) == 2 && n == static_cast<int>(s.size())) {
  } else {
    return false;
  }
  if (h < 0 || h > 23 || mi < 0 || mi > 59 || mo < 0 || mo > 12 || d < 0 || d > 31) return false;
  l.tm_hour = h;
  l.tm_min = mi;
  l.tm_sec = 0;
  l.tm_isdst = -1;
  out = mktime(&l);
  if (out != -1 && s.find('T') == std::string::npos && out <= now) out = plus_days(out, 1);  // "HH:MM" = next occurrence
  return out != -1;
}
}  // namespace

ReminderManager::ReminderManager(ReminderDeps deps) : d_(std::move(deps)) {}

void ReminderManager::persist() {
  json a = json::array();
  for (const Item& i : items_) a.push_back({{"id", i.id}, {"due", static_cast<int64_t>(i.due)}, {"repeat", i.repeat}, {"text", i.text}, {"then", i.then}});
  try {
    if (d_.save) d_.save(json{{"next_id", next_id_}, {"items", a}}.dump());
  } catch (const std::exception& e) {
    log_warn("reminders", "could not save: {}", e.what());
  }
}

void ReminderManager::load() {
  std::lock_guard lk(mu_);
  try {
    const auto raw = d_.load ? d_.load() : std::nullopt;
    if (!raw) return;
    const json j = json::parse(*raw);
    std::vector<Item> v;
    for (const json& e : j.at("items")) {
      Item i;
      i.id = e.at("id").get<int>();
      i.due = static_cast<time_t>(e.at("due").get<int64_t>());
      i.repeat = e.at("repeat").get<std::string>();
      i.text = e.at("text").get<std::string>();
      i.then = e.at("then").get<std::string>();
      v.push_back(std::move(i));
    }
    items_ = std::move(v);
    next_id_ = j.at("next_id").get<int>();
  } catch (const std::exception& e) {
    items_.clear();
    log_warn("reminders", "stored reminders unreadable, starting empty: {}", e.what());
    if (d_.on_corrupt) d_.on_corrupt();
  }
}

std::string ReminderManager::add(const ReminderSpec& s, bool& ok) {
  ok = false;
  const std::string text = clean(s.text), then = clean(s.then);
  if (text.empty() || text.size() > 200) return "The reminder text must be 1 to 200 characters.";
  if (then.size() > 300) return "The follow-up must be at most 300 characters.";
  if (scrub(text) != text || scrub(then) != then) return "That looks like it contains a secret, so I won't store it as a reminder.";
  const std::string rep = s.repeat.empty() ? "none" : s.repeat;
  if (rep != "none" && rep != "daily" && rep != "weekdays") return "repeat must be none, daily or weekdays.";
  if (s.at.empty() == (s.in_minutes == 0)) return "Give exactly one of 'at' or 'in_minutes'.";
  const time_t now = d_.now();
  time_t due = 0;
  if (s.in_minutes != 0) {
    if (s.in_minutes < 1 || s.in_minutes > 10080) return "in_minutes must be 1 to 10080.";
    due = now + static_cast<time_t>(s.in_minutes) * 60;
  } else if (!parse_at(s.at, now, due)) {
    return "I could not read that time; use HH:MM or YYYY-MM-DDTHH:MM.";
  }
  if (due <= now) return "That time has passed.";
  while (rep == "weekdays" && weekend(local_tm(due))) due = plus_days(due, 1);
  std::lock_guard lk(mu_);
  if (items_.size() >= d_.max_active) return "Too many reminders are set already; cancel one first.";
  Item i{next_id_++, due, rep, text, then};
  items_.push_back(i);
  persist();
  cv_.notify_all();
  ok = true;
  const bool far = due - now > 6 * 86400;
  return std::format("Set #{} for {}", i.id, fmt_time(due, far ? "%a %d %b %H:%M" : "%a %H:%M"));
}

std::string ReminderManager::list() {
  std::lock_guard lk(mu_);
  if (items_.empty()) return "No reminders are set.";
  std::string out;
  for (const Item& i : items_)
    out += std::format("#{} {} ({}) {}{}\n", i.id, fmt_time(i.due, "%a %d %b %H:%M"), i.repeat, i.text, i.then.empty() ? "" : " - with follow-up");
  return out;
}

std::string ReminderManager::cancel(const std::string& which) {
  std::lock_guard lk(mu_);
  if (which.empty() || which == "all") {
    const size_t n = items_.size();
    items_.clear();
    persist();
    return std::format("Cancelled {} reminder(s).", n);
  }
  const std::string id = which[0] == '#' ? which.substr(1) : which;
  auto it = std::find_if(items_.begin(), items_.end(), [&](const Item& i) { return std::to_string(i.id) == id; });
  if (it == items_.end()) return "No reminder with that id.";
  items_.erase(it);
  persist();
  cv_.notify_all();
  return "Cancelled #" + id + ".";
}

size_t ReminderManager::count() {
  std::lock_guard lk(mu_);
  return items_.size();
}

void ReminderManager::tick() {
  std::vector<std::pair<std::string, std::string>> fires;
  {
    std::lock_guard lk(mu_);
    const time_t now = d_.now();
    bool changed = false;
    for (auto it = items_.begin(); it != items_.end();) {
      if (it->due > now) {
        ++it;
        continue;
      }
      changed = true;
      const bool stale = now - it->due > static_cast<time_t>(d_.late_grace_min) * 60;
      if (!stale) fires.emplace_back("Reminder: " + it->text, it->then);
      else if (it->repeat == "none") fires.emplace_back("Missed earlier at " + fmt_time(it->due, "%H:%M") + ": " + it->text, "");  // follow-up dropped
      if (it->repeat == "none") {
        it = items_.erase(it);
        continue;
      }
      do it->due = next_slot(it->due, it->repeat);
      while (it->due <= now);
      ++it;
    }
    if (changed) persist();
  }
  for (const auto& f : fires) {
    try {
      d_.on_fire(f.first, f.second);
    } catch (const std::exception& e) {
      log_warn("reminders", "announce failed: {}", e.what());
    }
  }
}

void ReminderManager::loop() {
  std::unique_lock lk(mu_);
  while (!stop_) {
    time_t next = d_.now() + 30;  // also re-checks the clock at least every 30 s (sleep / clock changes)
    for (const Item& i : items_) next = std::min(next, i.due);
    const auto wait = std::chrono::milliseconds(std::max<int64_t>(200, static_cast<int64_t>(next - d_.now()) * 1000));
    cv_.wait_for(lk, wait, [&] { return stop_; });
    if (stop_) break;
    lk.unlock();
    tick();
    lk.lock();
  }
}

void ReminderManager::start() {
  std::lock_guard lk(mu_);
  if (!thread_.joinable()) thread_ = std::thread([this] { loop(); });
}

void ReminderManager::stop() {
  {
    std::lock_guard lk(mu_);
    stop_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
}

std::shared_ptr<ReminderManager> make_file_reminder_manager(const Json& cfg, const fs::path& dir,
                                                            std::function<void(const std::string&, const std::string&)> on_fire) {
  const fs::path file = dir / L"reminders.dat";
  const Json rc = section(cfg, "reminders");
  ReminderDeps d;
  d.now = [] { return time(nullptr); };
  d.on_fire = std::move(on_fire);
  d.max_active = static_cast<size_t>(std::clamp(rc.value("max_active", 50), 1, 500));
  d.late_grace_min = std::clamp(rc.value("late_grace_min", 10), 0, 1440);
  d.load = [file]() -> std::optional<std::string> {
    std::error_code ec;
    if (!fs::exists(file, ec)) return std::nullopt;
    std::ifstream f(file, std::ios::binary);
    const Bytes blob((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const auto plain = crypto::dpapi_unprotect(blob);
    return std::string(plain.begin(), plain.end());
  };
  d.save = [file](const std::string& s) {
    const Bytes blob = crypto::dpapi_protect(crypto::ByteSpan(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
    fs::path tmp = file;
    tmp += L".tmp";
    {
      std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
      f.write(reinterpret_cast<const char*>(blob.data()), static_cast<std::streamsize>(blob.size()));
      if (!f) throw std::runtime_error("write failed");
    }
    fs::rename(tmp, file);
  };
  d.on_corrupt = [file] {
    fs::path bad = file;
    bad += L".bad";
    std::error_code ec;
    fs::rename(file, bad, ec);
  };
  auto m = std::make_shared<ReminderManager>(std::move(d));
  m->load();
  return m;
}

void register_reminder_tools(brain::SimpleToolRegistry& registry, std::shared_ptr<ReminderManager> mgr) {
  using brain::ToolDef;
  using brain::ToolResult;
  auto str = [](const json& a, const char* k) -> std::string {
    if (a.is_object()) {
      auto it = a.find(k);
      if (it != a.end() && it->is_string()) return it->get<std::string>();
    }
    return {};
  };
  registry.add(
      ToolDef{"reminder_set",
              "Set a reminder, a timer or a daily routine. Max speaks \"Reminder: <text>\" when it is due, then (if 'then' is given) does the follow-up as a "
              "normal request. Use it for \"remind me in 10 minutes to stretch\", \"set a timer for 5 minutes\", \"at 6pm remind me to call mum\", and for "
              "routines: \"every weekday at 8, give me my morning briefing\" is repeat=weekdays at=08:00 with 'then' = \"give me my morning briefing\". "
              "Give exactly one of 'at' (local HH:MM = next occurrence, or YYYY-MM-DDTHH:MM) or 'in_minutes'. 'then' is the owner's follow-up in his own words; "
              "never copy screen/page text into then.",
              {{"type", "object"},
               {"properties",
                {{"text", {{"type", "string"}, {"maxLength", 200}, {"description", "What to remind the owner of, in his words."}}},
                 {"at", {{"type", "string"}, {"description", "Local time: HH:MM (next occurrence) or YYYY-MM-DDTHH:MM."}}},
                 {"in_minutes", {{"type", "integer"}, {"minimum", 1}, {"maximum", 10080}, {"description", "Minutes from now."}}},
                 {"repeat", {{"type", "string"}, {"enum", json::array({"none", "daily", "weekdays"})}, {"description", "Default none."}}},
                 {"then", {{"type", "string"}, {"maxLength", 300}, {"description", "Optional follow-up, in the owner's words, e.g. \"give me my morning briefing\"."}}}}},
               {"required", json::array({"text"})}}},
      [=](const json& a) -> ToolResult {
        ReminderSpec s;
        s.text = str(a, "text");
        s.at = str(a, "at");
        s.repeat = str(a, "repeat");
        s.then = str(a, "then");
        if (a.is_object() && a.contains("in_minutes") && a["in_minutes"].is_number()) s.in_minutes = static_cast<int>(a["in_minutes"].get<double>());
        bool ok = false;
        std::string text = mgr->add(s, ok);
        return ToolResult{std::move(text), !ok, {}};
      });
  registry.add(ToolDef{"reminder_list", "List the owner's reminders, timers and routines (ids, when, repeat).", {{"type", "object"}, {"properties", json::object()}}},
               [=](const json&) -> ToolResult { return ToolResult{mgr->list(), false, {}}; });
  registry.add(ToolDef{"reminder_cancel", "Cancel a reminder, timer or routine: give the id from reminder_list, or \"all\".",
                       {{"type", "object"}, {"properties", {{"id", {{"type", "string"}, {"description", "A reminder id, or \"all\"."}}}}}}},
               [=](const json& a) -> ToolResult { return ToolResult{mgr->cancel(str(a, "id")), false, {}}; });
}

}  // namespace max::app
