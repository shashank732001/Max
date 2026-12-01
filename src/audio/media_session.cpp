#include "audio/media_session.hpp"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>

#include "core/log.hpp"
#include "core/util.hpp"

namespace max::audio {

namespace {
int64_t unix_now() { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
const MediaSession* find_session(const std::vector<MediaSession>& v, const std::string& id) {
  for (const auto& s : v)
    if (s.id == id) return &s;
  return nullptr;
}
}  // namespace

OnWake parse_on_wake(const Json& cfg) {
  const Json a = section(cfg, "audio");
  if (a.contains("on_wake") && a["on_wake"].is_string()) {
    std::string v = a["on_wake"].get<std::string>();
    std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (v == "pause") return OnWake::Pause;
  }
  return OnWake::Duck;
}

// ------------------------------------------------------------------------------------------------ engine

PauseEngine::PauseEngine(IMediaBackend& backend, PauseSettings s, std::function<int64_t()> wall_clock)
    : b_(backend), s_(s), wall_(wall_clock ? std::move(wall_clock) : unix_now) {}

void PauseEngine::duck(double now_ms) {
  deadline_ms_ = now_ms + s_.cap_s * 1000.0;
  if (depth_++ > 0) return;
  // Only sessions that are Playing right now and accept a pause; a session that starts later (the owner pressed play) is not ours.
  for (const auto& s : b_.list()) {
    if (!s.playing || !s.can_pause) continue;
    if (b_.pause(s.id)) rows_.push_back({s.id, wall_(), s.track, s.plays});
  }
  ++version_;
}

void PauseEngine::restore(double) {
  if (depth_ > 0 && --depth_ == 0) resume();
}

void PauseEngine::extend(double now_ms) {
  if (depth_ > 0) deadline_ms_ = now_ms + s_.cap_s * 1000.0;
}

void PauseEngine::restore_all() {
  depth_ = 0;
  resume();
}

void PauseEngine::tick(double now_ms) {
  if (depth_ > 0 && now_ms >= deadline_ms_) restore_all();
}

// Resumes a session only if it is exactly as we left it: still Paused, same track, never went to Playing since.  Rows are dropped either way.
void PauseEngine::resume() {
  if (rows_.empty()) return;
  const auto cur = b_.list();
  for (const auto& r : rows_) {
    const MediaSession* s = find_session(cur, r.id);
    if (s && s->paused && s->track == r.track && s->plays == r.plays) b_.play(r.id);
  }
  rows_.clear();
  ++version_;
}

int PauseEngine::recover(IMediaBackend& backend, const std::vector<PauseRow>& rows, int64_t now_unix, double recent_s) {
  if (rows.empty()) return 0;
  const auto cur = backend.list();
  int n = 0;
  for (const auto& r : rows) {
    const double age = static_cast<double>(now_unix - r.paused_at);
    if (age < 0 || age > recent_s) continue;  // too old: the owner may have left it paused on purpose
    const MediaSession* s = find_session(cur, r.id);
    if (s && s->paused && backend.play(r.id)) ++n;
  }
  return n;
}

// ------------------------------------------------------------------------------------------------ ledger

std::vector<PauseRow> read_pause_ledger(const std::filesystem::path& p) {
  std::vector<PauseRow> rows;
  std::ifstream in(p);
  std::string line;
  while (std::getline(in, line)) {
    const auto tab = line.find('\t');
    if (tab == std::string::npos || tab == 0) continue;
    rows.push_back({line.substr(0, tab), std::atoll(line.c_str() + tab + 1), {}, 0});
  }
  return rows;
}

void write_pause_ledger(const std::filesystem::path& p, const std::vector<PauseRow>& rows) {
  std::error_code ec;
  if (rows.empty()) {
    std::filesystem::remove(p, ec);
    return;
  }
  const auto tmp = std::filesystem::path(p).concat(".tmp");
  {
    std::ofstream out(tmp, std::ios::trunc);
    for (const auto& r : rows) out << r.id << '\t' << r.paused_at << '\n';
  }
  std::filesystem::rename(tmp, p, ec);
}

// ------------------------------------------------------------------------------------------------ GSMTC backend

namespace {
using namespace winrt::Windows::Media::Control;

class GsmtcBackend final : public IMediaBackend {
 public:
  GsmtcBackend() : mgr_(GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get()) {}
  ~GsmtcBackend() override {
    for (auto& [id, sl] : slots_) detach(sl);
  }

  std::vector<MediaSession> list() override {
    std::vector<MediaSession> out;
    std::map<std::string, int> dup;
    std::map<std::string, bool> seen;
    for (auto s : mgr_.GetSessions()) {
      try {
        std::string id = winrt::to_string(s.SourceAppUserModelId());
        if (const int n = dup[id]++; n > 0) id += "|" + std::to_string(n);
        seen[id] = true;
        const auto info = s.GetPlaybackInfo();
        const auto status = info.PlaybackStatus();
        Slot& sl = slots_[id];
        if (!sl.s || sl.s != s) {  // new session: count its future transitions to Playing
          detach(sl);
          sl.s = s;
          sl.st = std::make_shared<State>();
          sl.st->last = static_cast<int>(status);
          sl.tok = s.PlaybackInfoChanged([st = sl.st](auto const& ss, auto const&) {
            try {
              const int cur = static_cast<int>(ss.GetPlaybackInfo().PlaybackStatus());
              const int prev = st->last.exchange(cur);
              if (cur == static_cast<int>(GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing) && prev != cur) ++st->plays;
            } catch (...) {
            }
          });
        }
        MediaSession m;
        m.id = id;
        m.playing = status == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
        m.paused = status == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Paused;
        m.can_pause = info.Controls().IsPauseEnabled();
        m.plays = sl.st->plays;
        try {
          const auto props = s.TryGetMediaPropertiesAsync().get();
          m.track = winrt::to_string(props.Title()) + "\x1f" + winrt::to_string(props.Artist());
        } catch (...) {
        }
        out.push_back(std::move(m));
      } catch (...) {  // a session that vanished mid-scan
      }
    }
    for (auto it = slots_.begin(); it != slots_.end();) {
      if (seen.count(it->first)) ++it;
      else {
        detach(it->second);
        it = slots_.erase(it);
      }
    }
    return out;
  }
  bool pause(const std::string& id) override {
    try {
      auto it = slots_.find(id);
      return it != slots_.end() && it->second.s.TryPauseAsync().get();
    } catch (...) {
      return false;
    }
  }
  bool play(const std::string& id) override {
    try {
      auto it = slots_.find(id);
      return it != slots_.end() && it->second.s.TryPlayAsync().get();
    } catch (...) {
      return false;
    }
  }

 private:
  struct State {
    std::atomic<uint32_t> plays{0};
    std::atomic<int> last{-1};
  };
  struct Slot {
    GlobalSystemMediaTransportControlsSession s{nullptr};
    winrt::event_token tok{};
    std::shared_ptr<State> st;
  };
  static void detach(Slot& sl) {
    if (!sl.s || !sl.tok.value) return;
    try {
      sl.s.PlaybackInfoChanged(sl.tok);
    } catch (...) {
    }
    sl.tok = {};
  }
  GlobalSystemMediaTransportControlsSessionManager mgr_{nullptr};
  std::map<std::string, Slot> slots_;
};

std::atomic<MediaPauser*> g_active{nullptr};
}  // namespace

// ------------------------------------------------------------------------------------------------ MediaPauser

MediaPauser::MediaPauser(PauseSettings s, std::filesystem::path ledger) : s_(s), ledger_(std::move(ledger)) {
  thread_ = std::thread([this] { run(); });
  g_active = this;
}

MediaPauser::~MediaPauser() {
  MediaPauser* self = this;
  g_active.compare_exchange_strong(self, nullptr);
  {
    std::lock_guard lk(mu_);
    quit_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
}

void MediaPauser::post(Cmd c) {
  {
    std::lock_guard lk(mu_);
    cmds_.push_back(c);
  }
  cv_.notify_all();
}

void MediaPauser::restore_now() {
  std::unique_lock lk(mu_);
  const uint64_t ticket = ++posted_all_;
  cmds_.push_back(Cmd::RestoreAll);
  cv_.notify_all();
  cv_.wait_for(lk, std::chrono::milliseconds(1500), [&] { return done_all_ >= ticket || quit_; });
}

void MediaPauser::restore_all_registered() {
  if (MediaPauser* p = g_active.load()) p->restore_now();
}

void MediaPauser::run() {
  try {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
  } catch (...) {
  }
  std::unique_ptr<IMediaBackend> backend;
  std::unique_ptr<PauseEngine> eng;
  uint64_t seen = 0;
  try {
    backend = std::make_unique<GsmtcBackend>();
    eng = std::make_unique<PauseEngine>(*backend, s_);
    if (!ledger_.empty()) {
      const int n = PauseEngine::recover(*backend, read_pause_ledger(ledger_), unix_now(), s_.recent_s);
      if (n > 0) log_info("audio", "media pause: resumed {} session(s) an earlier run left paused", n);
      std::error_code ec;
      std::filesystem::remove(ledger_, ec);
    }
    seen = eng->version();
  } catch (const std::exception& e) {
    log_warn("audio", "media pause unavailable (ducking only): {}", e.what());
    eng.reset();
  } catch (...) {
    log_warn("audio", "media pause unavailable (ducking only)");
    eng.reset();
  }
  for (;;) {
    std::vector<Cmd> cmds;
    bool quit;
    uint64_t want_all;
    {
      std::lock_guard lk(mu_);
      cmds.swap(cmds_);
      quit = quit_;
      want_all = posted_all_;
    }
    double wait_ms = -1;
    if (eng) {
      try {
        const double now = duck_now_ms();
        for (Cmd c : cmds) {
          switch (c) {
            case Cmd::Duck: eng->duck(now); break;
            case Cmd::Restore: eng->restore(now); break;
            case Cmd::Extend: eng->extend(now); break;
            case Cmd::RestoreAll: eng->restore_all(); break;
          }
        }
        if (quit) eng->restore_all();
        else eng->tick(now);
        if (!ledger_.empty() && eng->version() != seen) {
          seen = eng->version();
          write_pause_ledger(ledger_, eng->rows());
        }
        wait_ms = eng->next_tick_ms();
      } catch (const std::exception& e) {
        log_warn("audio", "media pause step failed: {}", e.what());
        wait_ms = 250;
      } catch (...) {
        wait_ms = 250;
      }
    }
    std::unique_lock lk(mu_);
    done_all_ = want_all;
    cv_.notify_all();
    if (quit) break;
    auto ready = [&] { return quit_ || !cmds_.empty(); };
    if (ready()) continue;
    if (wait_ms < 0) cv_.wait(lk, ready);
    else cv_.wait_for(lk, std::chrono::duration<double, std::milli>(wait_ms), ready);
  }
  eng.reset();
  backend.reset();
}

}  // namespace max::audio
