// maxapp: reminders, timers and daily routines.  One thread sleeps until the next due time and hands "Reminder: <text>" plus the owner's
// stored follow-up to the app loop (MaxApp::post_announcement), where the follow-up runs as a normal, fully gated model turn.
//  * Only text the owner dictated is stored (scrub()bed; secret-looking text is refused); nothing read from the screen ever lands here.
//  * Persisted DPAPI-encrypted in <data_dir>/reminders.dat.  Overdue beyond the grace window: spoken as "Missed earlier ...", follow-up dropped.
#pragma once
#include <condition_variable>
#include <ctime>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "brain/tools.hpp"
#include "core/config.hpp"

namespace max::app {

struct ReminderDeps {
  std::function<time_t()> now;                                    // wall clock (local time is derived with localtime / mktime)
  std::function<void(const std::string& line, const std::string& then)> on_fire;  // any thread
  std::function<std::optional<std::string>()> load;               // plaintext JSON, nullopt = none; throws when unreadable
  std::function<void(const std::string&)> save;                   // plaintext JSON
  std::function<void()> on_corrupt;                               // load() failed or the JSON is bad: move the file aside
  size_t max_active = 50;
  int late_grace_min = 10;
};

struct ReminderSpec {
  std::string text, then, at, repeat;  // repeat: "", "none", "daily", "weekdays"
  int in_minutes = 0;                  // 0 = not given
};

class ReminderManager {
 public:
  explicit ReminderManager(ReminderDeps deps);
  ~ReminderManager() { stop(); }
  ReminderManager(const ReminderManager&) = delete;
  ReminderManager& operator=(const ReminderManager&) = delete;

  /// Read the stored reminders (a bad file is quarantined and ignored).
  void load();
  std::string add(const ReminderSpec& spec, bool& ok);
  std::string list();
  std::string cancel(const std::string& which);  // an id or "all"
  size_t count();
  /// Fire everything due (the thread calls it; tests call it by hand).
  void tick();
  void start();
  void stop();  // joins the thread

 private:
  struct Item {
    int id = 0;
    time_t due = 0;
    std::string repeat, text, then;
  };
  void loop();
  void persist();  // mu_ held

  ReminderDeps d_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::vector<Item> items_;
  int next_id_ = 1;
  bool stop_ = false;
  std::thread thread_;
};

/// Real clock and the DPAPI file <data_dir>/reminders.dat.  `cfg` is the whole config (reads [reminders]).
std::shared_ptr<ReminderManager> make_file_reminder_manager(const Json& cfg, const std::filesystem::path& data_dir,
                                                            std::function<void(const std::string&, const std::string&)> on_fire);

/// reminder_set / reminder_list / reminder_cancel.
void register_reminder_tools(brain::SimpleToolRegistry& registry, std::shared_ptr<ReminderManager> manager);

}  // namespace max::app
