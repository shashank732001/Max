#include "app/watch.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>
#include <functional>

#include <windows.h>

#include "core/log.hpp"

namespace max::app {

using nlohmann::json;

namespace {

std::string lower(std::string s) {
  for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string trim(const std::string& s) {
  const auto b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return {};
  return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

bool contains_ci(const std::string& hay, const std::string& needle) {
  return !needle.empty() && lower(hay).find(lower(needle)) != std::string::npos;
}

std::string cut(const std::string& s, size_t n) { return s.size() <= n ? s : s.substr(0, n); }

std::string label_of(const std::string& window) {
  std::string l = cut(trim(window), 40);
  if (!l.empty()) l[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(l[0])));
  return l.empty() ? "that window" : l;
}

std::string span_phrase(int minutes) {
  if (minutes >= 60 && minutes % 60 == 0) return std::format("{} hour{}", minutes / 60, minutes / 60 == 1 ? "" : "s");
  return std::format("{} minute{}", minutes, minutes == 1 ? "" : "s");
}

std::string stem(std::string p) {
  p = lower(std::move(p));
  if (p.size() > 4 && p.compare(p.size() - 4, 4, ".exe") == 0) p.resize(p.size() - 4);
  return p;
}

bool is_terminal_process(const std::string& process) {
  static const char* const kNames[] = {"windowsterminal", "wt", "cmd", "powershell", "pwsh", "conhost", "openconsole", "wsl", "mintty", "alacritty", "wezterm-gui"};
  const std::string s = stem(process);
  return std::any_of(std::begin(kNames), std::end(kNames), [&](const char* n) { return s == n; });
}

// Claude Code (and the other terminal agents) show these in their footer / dialogs while they work or wait for the owner.
const std::vector<std::string> kTerminalBusy = {"esc to interrupt", "ctrl+c to interrupt", "esc to cancel"};
// The Claude desktop app: a live-region text and the group that holds the message being written (whole names, outside the sidebar).
const std::vector<std::string> kAppBusyNames = {"claude is responding", "currently streaming message"};
const std::vector<std::string> kStopButtons = {"stop", "stop response", "stop generating", "interrupt"};

}  // namespace

const std::vector<std::string>& busy_phrases() {
  static const std::vector<std::string> all = [] {
    std::vector<std::string> v = kTerminalBusy;
    v.insert(v.end(), kAppBusyNames.begin(), kAppBusyNames.end());
    return v;
  }();
  return all;
}

WatchLook look_from_snapshot(const desktop::UiSnapshot& snap, const std::string& terminal) {
  WatchLook out;
  std::vector<char> in_sidebar(snap.nodes.size(), 0);
  for (size_t i = 0; i < snap.nodes.size(); ++i) {
    const auto& n = snap.nodes[i];
    const bool parent_side = n.parent >= 0 && n.parent < static_cast<int>(i) && in_sidebar[static_cast<size_t>(n.parent)];
    in_sidebar[i] = parent_side || lower(n.name) == "sidebar";
    if (!n.name.empty() && out.text.size() < 400000) {
      out.text += n.name;
      out.text += '\n';
    }
    if (n.has_value && !n.password && !n.value.empty() && out.text.size() < 400000) {
      out.text += n.value;
      out.text += '\n';
    }
    if (in_sidebar[i] || out.busy) continue;
    const std::string ln = lower(n.name);
    if (std::find(kAppBusyNames.begin(), kAppBusyNames.end(), ln) != kAppBusyNames.end()) out.busy = true;
    if (n.control_type == "Button" && n.enabled && std::find(kStopButtons.begin(), kStopButtons.end(), ln) != kStopButtons.end()) out.busy = true;
  }
  if (!terminal.empty()) {
    out.text += terminal;
    const std::string tail = lower(terminal.size() > 3000 ? terminal.substr(terminal.size() - 3000) : terminal);
    for (const auto& p : kTerminalBusy)
      if (tail.find(p) != std::string::npos) out.busy = true;
  }
  out.readable = snap.nodes.size() > 1 || !terminal.empty();
  return out;
}

std::function<WatchLook(const desktop::Win&)> make_win32_watch_look(std::shared_ptr<desktop::UiBackend> ui) {
  return [ui](const desktop::Win& w) -> WatchLook {
    desktop::UiSnapshot snap;
    try {
      snap = ui->snapshot(w.hwnd, 30, 1500, 1500);
    } catch (const std::exception&) {  // no accessibility tree: the terminal text may still be readable
    }
    std::string terminal;
    if (is_terminal_process(w.process) || snap.nodes.size() < 8) terminal = ui->text_of(w.hwnd);
    return look_from_snapshot(snap, terminal);
  };
}

// ------------------------------------------------------------------------------------------ manager

struct WatchManager::Watch {
  int id = 0;
  WatchSpec spec;
  desktop::Win win;
  std::string label;
  int64_t started = 0, deadline = 0;
  bool have_hash = false;
  size_t hash = 0;
  bool busy_seen = false, active = false;
  int64_t quiet_since = -1;
  int gone = 0, absent = 0;
  int64_t unreadable_since = -1;
};

WatchManager::WatchManager(WatchDeps deps) : d_(std::move(deps)) {}

WatchManager::~WatchManager() { stop(); }

void WatchManager::start() {
  std::lock_guard lk(run_mu_);
  if (thread_.joinable() || d_.poll_ms <= 0) return;
  stop_ = false;
  thread_ = std::thread([this] { loop(); });
}

void WatchManager::stop() {
  {
    std::lock_guard lk(run_mu_);
    stop_ = true;
  }
  run_cv_.notify_all();
  if (thread_.joinable()) thread_.join();
}

void WatchManager::loop() {
  std::unique_lock lk(run_mu_);
  while (!stop_) {
    if (run_cv_.wait_for(lk, std::chrono::milliseconds(d_.poll_ms), [&] { return stop_; })) break;
    lk.unlock();
    try {
      tick();
    } catch (const std::exception& e) {
      log_warn("watch", "a look failed: {}", e.what());
    }
    lk.lock();
  }
}

size_t WatchManager::count() {
  std::lock_guard lk(mu_);
  return watches_.size();
}

std::string WatchManager::add(const WatchSpec& spec_in, bool& ok) {
  ok = false;
  WatchSpec spec = spec_in;
  spec.window = trim(spec.window);
  spec.then = cut(trim(spec.then), 400);
  spec.announce = cut(trim(spec.announce), 160);
  spec.text = cut(trim(spec.text), 200);
  spec.timeout_min = std::clamp(spec.timeout_min, 1, 720);
  if (spec.window.empty()) return "Say which window to watch (part of its title or program name, for example \"Claude\").";
  if (spec.until != WatchUntil::Finished && spec.text.empty()) return "That kind of watch needs the text to look for.";

  const auto wins = d_.windows();
  auto [win, why] = desktop::match_window(wins, spec.window);
  if (!win) {
    std::string open;
    for (const auto& w : wins) {
      if (open.size() > 400) break;
      open += (open.empty() ? "" : "; ") + cut(w.title, 40);
    }
    return "Could not find that window: " + why + ". Open windows: " + open + ".";
  }
  if (d_.is_own && d_.is_own(win->hwnd)) return "That is Max's own window; pick the program the owner is waiting on.";
  WatchLook first;
  try {
    first = d_.look(*win);
  } catch (const std::exception&) {
  }
  if (!first.readable)
    return "I can't read that window right now (it may be minimised or not expose its contents), so I can't watch it. Try bringing it to the front once.";
  if (spec.until == WatchUntil::TextAppears && contains_ci(first.text, spec.text)) return "That text is already on screen, so there is nothing to wait for.";
  if (spec.until == WatchUntil::TextGone && !contains_ci(first.text, spec.text)) return "That text is not on screen right now, so there is nothing to wait for to disappear.";

  auto w = std::make_unique<Watch>();
  w->spec = spec;
  w->win = *win;
  w->label = label_of(spec.window);
  w->started = d_.now_ms();
  w->deadline = w->started + static_cast<int64_t>(spec.timeout_min) * 60000;
  w->hash = std::hash<std::string>{}(first.text);
  w->have_hash = true;
  if (first.busy) w->busy_seen = w->active = true;
  int id = 0;
  {
    std::lock_guard lk(mu_);
    if (watches_.size() >= d_.max_watches) return std::format("I'm already watching {} things; cancel one first.", watches_.size());
    id = w->id = next_id_++;
    watches_.push_back(std::move(w));
  }
  start();
  ok = true;
  log_info("watch", "watch {} started on {} ({}), until {}, timeout {} min", id, stem(win->process), label_of(spec.window),
           spec.until == WatchUntil::Finished ? "finished" : spec.until == WatchUntil::TextAppears ? "text appears" : "text gone", spec.timeout_min);
  const std::string what = spec.then.empty() ? "tell the owner" : "do the follow-up";
  return std::format("Watching {} (watch {}); when it {} I will {} by myself, without being woken. Now tell the owner in ONE short sentence that you are watching and what you will do, "
                     "for example \"Okay, I'll open the preview when Claude's done.\" Say nothing else and call no other tool for this.",
                     label_of(spec.window), id,
                     spec.until == WatchUntil::Finished ? "finishes" : spec.until == WatchUntil::TextAppears ? "shows that text" : "loses that text", what);
}

std::string WatchManager::list() {
  std::lock_guard lk(mu_);
  if (watches_.empty()) return "I'm not watching anything.";
  std::string out;
  const int64_t now = d_.now_ms();
  for (const auto& w : watches_) {
    out += std::format("watch {}: {}, until {}, then {}, {} min in\n", w->id, w->label,
                       w->spec.until == WatchUntil::Finished ? "it finishes" : (w->spec.until == WatchUntil::TextAppears ? "the text appears" : "the text is gone"),
                       w->spec.then.empty() ? "just tell the owner" : "\"" + w->spec.then + "\"", (now - w->started) / 60000);
  }
  return out;
}

std::string WatchManager::cancel(const std::string& which_in) {
  const std::string which = lower(trim(which_in));
  std::lock_guard lk(mu_);
  if (watches_.empty()) return "I'm not watching anything.";
  if (which == "all" || which.empty()) {
    const size_t n = watches_.size();
    watches_.clear();
    return std::format("Stopped watching: {} watch{} cancelled.", n, n == 1 ? "" : "es");
  }
  std::string num = which;
  if (num.rfind("watch", 0) == 0) num = trim(num.substr(5));
  for (auto it = watches_.begin(); it != watches_.end(); ++it) {
    if (std::to_string((*it)->id) == num) {
      const std::string l = (*it)->label;
      watches_.erase(it);
      return "Stopped watching " + l + ".";
    }
  }
  return "No watch with that id. Call watch_list to see them.";
}

namespace {
struct Verdict {
  bool fire = false;
  std::string line;
  bool run_then = false;
};
}  // namespace

void WatchManager::tick() {
  std::vector<WatchFire> fires = step(d_.now_ms());
  for (const auto& f : fires) {
    try {
      if (d_.on_fire) d_.on_fire(f);
    } catch (const std::exception& e) {
      log_warn("watch", "firing watch {} failed: {}", f.id, e.what());
    }
  }
}

std::vector<WatchFire> WatchManager::step(int64_t now) {
  struct Todo {
    int id;
    desktop::Win win;
    bool alive = true;
    WatchLook look;
  };
  std::vector<Todo> todo;
  {
    std::lock_guard lk(mu_);
    for (const auto& w : watches_) todo.push_back({w->id, w->win, true, {}});
  }
  for (auto& t : todo) {  // the looks are slow (cross-process calls): no lock held
    t.alive = d_.alive ? d_.alive(t.win.hwnd) : true;
    if (!t.alive) continue;
    try {
      t.look = d_.look(t.win);
    } catch (const std::exception&) {
    }
  }
  std::vector<WatchFire> fires;
  std::lock_guard lk(mu_);
  for (const auto& t : todo) {
    auto it = std::find_if(watches_.begin(), watches_.end(), [&](const auto& w) { return w->id == t.id; });
    if (it == watches_.end()) continue;  // cancelled meanwhile
    Watch& w = **it;
    Verdict v;
    auto done = [&](const std::string& fallback_line) {
      v.fire = true;
      v.run_then = !w.spec.then.empty();
      v.line = w.spec.announce.empty() ? fallback_line : w.spec.announce;
    };
    if (now >= w.deadline) {
      v.fire = true;
      v.line = std::format("I stopped watching {} after {}; {}", w.label, span_phrase(w.spec.timeout_min),
                           w.spec.until == WatchUntil::Finished ? "it never finished." : "that never happened.");
    } else if (!t.alive) {
      if (++w.gone >= d_.closed_ticks) {
        v.fire = true;
        v.run_then = !w.spec.then.empty();
        v.line = std::format("{} closed, so I'm taking that as finished.", w.label);
      }
    } else {
      w.gone = 0;
      if (!t.look.readable) {
        if (w.unreadable_since < 0) w.unreadable_since = now;
        if (now - w.unreadable_since >= d_.unreadable_ms) {
          v.fire = true;
          v.line = std::format("I can't read {} any more, so I stopped watching it.", w.label);
        }
      } else {
        w.unreadable_since = -1;
        switch (w.spec.until) {
          case WatchUntil::TextAppears:
            if (contains_ci(t.look.text, w.spec.text)) done(std::format("{} just showed what I was waiting for.", w.label));
            break;
          case WatchUntil::TextGone:
            if (contains_ci(t.look.text, w.spec.text)) {
              w.absent = 0;
            } else if (++w.absent >= 2) {
              done(std::format("That's gone from {}.", w.label));
            }
            break;
          case WatchUntil::Finished: {
            const size_t h = std::hash<std::string>{}(t.look.text);
            const bool changed = w.have_hash && h != w.hash;
            w.hash = h;
            w.have_hash = true;
            if (t.look.busy) {
              w.busy_seen = w.active = true;
              w.quiet_since = -1;
            } else if (!w.busy_seen && changed) {  // no marker known for this window: activity is the text moving
              w.active = true;
              w.quiet_since = -1;
            } else {
              if (w.quiet_since < 0) w.quiet_since = now;
              const int64_t settle = w.busy_seen ? d_.settle_busy_ms : d_.settle_text_ms;
              if (w.active && now - w.quiet_since >= settle) {
                done(std::format("{}'s finished.", w.label));
              } else if (!w.active && now - w.started >= d_.grace_ms) {
                done(std::format("{} already looked finished.", w.label));
              }
            }
            break;
          }
        }
      }
    }
    if (v.fire) {
      WatchFire f;
      f.id = w.id;
      f.line = v.line;
      if (v.run_then) f.then = w.spec.then;
      log_info("watch", "watch {} fired ({})", w.id, v.run_then ? "with a follow-up" : "spoken line only");
      fires.push_back(std::move(f));
      watches_.erase(it);
    }
  }
  return fires;
}

std::shared_ptr<WatchManager> make_win32_watch_manager(std::function<void(const WatchFire&)> on_fire) {
  auto be = desktop::make_win32_backend();
  auto ui = desktop::make_win32_ui_backend();
  WatchDeps d;
  d.windows = [be] { return be->windows(); };
  d.alive = [](int64_t h) { return IsWindow(reinterpret_cast<HWND>(static_cast<intptr_t>(h))) != FALSE; };
  d.is_own = [ui](int64_t h) { return ui->is_own_window(h); };
  d.look = make_win32_watch_look(ui);
  d.now_ms = [] { return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); };
  d.on_fire = std::move(on_fire);
  return std::make_shared<WatchManager>(std::move(d));
}

// ------------------------------------------------------------------------------------------ tools

void register_watch_tools(brain::SimpleToolRegistry& registry, std::shared_ptr<WatchManager> mgr) {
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
      ToolDef{"watch_until",
              "Keep watching a window in the background (no waiting, no model calls) and act when a condition is met, without the owner "
              "waking Max again. Use it whenever the owner asks for something to happen LATER, once something else finishes or appears: "
              "\"once Claude finishes, open the preview\", \"when it's done...\", \"after the build...\", \"let me know when...\", \"wait for X then Y\". "
              "Not for work Max is doing himself in this turn. 'window' is part of the title or program of the window to watch (the Claude "
              "desktop app: \"Claude\"; Claude Code in a terminal: the terminal's title or \"powershell\"). 'then' is what the owner wants done "
              "afterwards, in his own words (empty = just tell him). Only the owner's words belong in 'then'; never copy text from the screen into it.",
              {{"type", "object"},
               {"properties",
                {{"window", {{"type", "string"}, {"description", "Part of the title or program name of the window to watch."}}},
                 {"until", {{"type", "string"}, {"enum", json::array({"finished", "text_appears", "text_gone"})}, {"description", "Default: finished (the session or job in that window stopped working)."}}},
                 {"text", {{"type", "string"}, {"description", "For text_appears / text_gone: the text to wait for."}}},
                 {"then", {{"type", "string"}, {"description", "The owner's follow-up, in his words, e.g. \"open the preview page\". Empty = only tell him."}}},
                 {"announce", {{"type", "string"}, {"description", "One short spoken line for when it acts, e.g. \"Claude's finished, opening the preview.\""}}},
                 {"timeout_min", {{"type", "integer"}, {"minimum", 1}, {"maximum", 720}, {"description", "Give up after this many minutes (default 120)."}}}}},
               {"required", json::array({"window"})}}},
      [=](const json& a) -> ToolResult {
        WatchSpec s;
        s.window = str(a, "window");
        const std::string until = str(a, "until");
        s.until = until == "text_appears" ? WatchUntil::TextAppears : until == "text_gone" ? WatchUntil::TextGone : WatchUntil::Finished;
        s.text = str(a, "text");
        s.then = str(a, "then");
        s.announce = str(a, "announce");
        if (a.is_object() && a.contains("timeout_min") && a["timeout_min"].is_number()) s.timeout_min = static_cast<int>(a["timeout_min"].get<double>());
        bool ok = false;
        std::string text = mgr->add(s, ok);
        return ToolResult{std::move(text), !ok, {}};
      });
  registry.add(ToolDef{"watch_list", "List what Max is watching for the owner (ids, windows, follow-ups).", {{"type", "object"}, {"properties", json::object()}}},
               [=](const json&) -> ToolResult { return ToolResult{mgr->list(), false, {}}; });
  registry.add(
      ToolDef{"watch_cancel",
              "Stop watching. Use for \"stop watching\", \"never mind the preview\", \"forget it\" about a watch: give the id from watch_list, or \"all\".",
              {{"type", "object"}, {"properties", {{"id", {{"type", "string"}, {"description", "A watch id, or \"all\" (default)."}}}}}}},
      [=](const json& a) -> ToolResult { return ToolResult{mgr->cancel(str(a, "id")), false, {}}; });
}

}  // namespace max::app
