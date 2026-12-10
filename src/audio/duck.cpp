#include "audio/duck.hpp"

#include <audiopolicy.h>
#include <endpointvolume.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>
#include <fstream>
#include <sstream>
#include <stdexcept>

#include "audio/media_session.hpp"
#include "audio/wasapi.hpp"
#include "core/log.hpp"
#include "core/util.hpp"

namespace max::audio {

namespace {
constexpr float kEps = 0.01f;               // a session volume this far from what we set was moved by someone else
constexpr double kFadeStepMs = 20;          // tick interval while a fade runs
constexpr double kHoldTickMs = 250;         // tick interval while ducked and steady (new sessions, the cap)
constexpr double kOrphanLingerMs = 5000;    // after a lowered session vanished, keep looking for its successor this long
constexpr double kOrphanKeepMs = 30 * 60 * 1000.0;
bool near_to(float a, float b, float eps = kEps) { return std::fabs(a - b) <= eps; }
}  // namespace

double duck_now_ms() {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

DuckSettings DuckSettings::from_config(const Json& cfg) {
  const Json a = section(cfg, "audio");
  DuckSettings s;
  auto num = [&](const char* k, double d) { return a.contains(k) && a[k].is_number() ? a[k].get<double>() : d; };
  s.enabled = a.contains("duck_media") && a["duck_media"].is_boolean() ? a["duck_media"].get<bool>() : true;
  s.level = std::clamp(num("duck_level", s.level), 0.0, 1.0);
  s.min_peak = std::clamp(num("duck_min_level", s.min_peak), 0.0, 1.0);
  return s;
}

// ------------------------------------------------------------------------------------------------ engine

DuckEngine::DuckEngine(ISessionBackend& backend, DuckSettings s) : b_(backend), s_(s) { s_.level = std::clamp(s_.level, 0.0, 1.0); }

void DuckEngine::duck(double now_ms) {
  ++depth_;
  deadline_ms_ = now_ms + s_.cap_s * 1000.0;
}

void DuckEngine::restore(double) {
  if (depth_ > 0) --depth_;
}

void DuckEngine::extend(double now_ms) {
  if (depth_ > 0) deadline_ms_ = now_ms + s_.cap_s * 1000.0;
}

// Moves one managed session a step towards `want`.  e.last_set = -1 afterwards means the write failed (the session is gone).
void DuckEngine::step(double now_ms, Entry& e, const SessionInfo& s, float want) {
  if (e.to != want) {  // a new direction (ducked, restored, ducked again mid-fade): fade from where it is now
    e.from = s.volume;
    e.to = want;
    e.t0 = now_ms;
    e.fading = true;
  }
  if (!e.fading) return;
  const double p = s_.fade_ms <= 0 ? 1.0 : std::clamp((now_ms - e.t0) / s_.fade_ms, 0.0, 1.0);
  const float v = p >= 1.0 ? e.to : static_cast<float>(e.from + (e.to - e.from) * p);
  e.fading = p < 1.0;
  if (e.fading) fading_ = true;
  if (std::fabs(v - s.volume) > 1e-6f) {
    if (!b_.set_volume(s.key, v)) {
      e.last_set = -1;
      return;
    }
    e.last_set = v;
  } else {
    e.last_set = s.volume;
  }
}

void DuckEngine::tick(double now_ms) {
  last_tick_ms_ = now_ms;
  if (depth_ > 0 && now_ms >= deadline_ms_) {
    log_warn("audio", "media ducking released by the {:.0f} s safety cap", s_.cap_s);
    depth_ = 0;
  }
  fading_ = false;
  if (depth_ == 0 && entries_.empty() && orphans_.empty()) return;
  const std::vector<SessionInfo> list = b_.list();
  std::map<std::string, const SessionInfo*> by_key;
  for (const auto& s : list) by_key[s.key] = &s;

  for (auto it = entries_.begin(); it != entries_.end();) {
    Entry& e = it->second;
    auto f = by_key.find(it->first);
    if (f == by_key.end()) {  // the session ended while lowered
      if (!near_to(e.last_set, e.orig, 1e-4f)) orphans_.emplace(e.app_id, Orphan{e.orig, e.last_set, now_ms});
      it = entries_.erase(it);
      ++version_;
      continue;
    }
    const SessionInfo& s = *f->second;
    if (!near_to(s.volume, e.last_set)) {  // the owner (or the app) set it themselves: not ours any more
      log_info("audio", "media ducking: a session's volume was changed meanwhile; left alone");
      it = entries_.erase(it);
      ++version_;
      continue;
    }
    step(now_ms, e, s, depth_ > 0 ? e.target : e.orig);
    if (e.last_set < 0 || (depth_ == 0 && !e.fading && near_to(e.last_set, e.orig, 1e-4f))) {
      it = entries_.erase(it);
      ++version_;
      continue;
    }
    ++it;
  }

  // Sessions we do not manage yet.
  for (const auto& s : list) {
    if (entries_.count(s.key)) continue;
    if (s.system_sounds || s.muted || (s_.own_pid != 0 && s.pid == s_.own_pid)) continue;
    Entry e;
    e.app_id = s.app_id;
    bool adopt = false;
    auto range = orphans_.equal_range(s.app_id);
    for (auto o = range.first; o != range.second;) {
      if (near_to(s.volume, o->second.last_set)) {  // the program's next session came up at the volume we left: still ours to put back
        e.orig = o->second.orig;
        adopt = true;
      }
      o = orphans_.erase(o);  // matched or stale: either way the memory of it is spent
      if (adopt) break;
    }
    if (!adopt) {
      if (depth_ <= 0 || !s.on_default || !s.active || s.peak < s_.min_peak || s.volume <= 0.001f) continue;
      e.orig = s.volume;
    }
    e.last_set = s.volume;
    e.from = s.volume;
    e.to = e.orig;
    e.target = static_cast<float>(e.orig * s_.level);
    Entry& ne = entries_[s.key] = e;
    ++version_;
    step(now_ms, ne, s, depth_ > 0 ? ne.target : ne.orig);
    if (ne.last_set < 0) {
      entries_.erase(s.key);
      ++version_;
    }
  }
  for (auto it = orphans_.begin(); it != orphans_.end();) it = now_ms - it->second.at > kOrphanKeepMs ? orphans_.erase(it) : std::next(it);
}

double DuckEngine::next_tick_ms() const {
  if (fading_) return kFadeStepMs;
  if (depth_ > 0) return kHoldTickMs;
  if (!entries_.empty()) return kFadeStepMs;
  for (const auto& o : orphans_)
    if (last_tick_ms_ - o.second.at < kOrphanLingerMs) return 500;
  return -1;
}

void DuckEngine::restore_all() {
  depth_ = 0;
  if (entries_.empty() && orphans_.empty()) return;
  const std::vector<SessionInfo> list = b_.list();
  for (const auto& s : list) {
    auto f = entries_.find(s.key);
    if (f != entries_.end()) {
      if (near_to(s.volume, f->second.last_set)) b_.set_volume(s.key, f->second.orig);
      continue;
    }
    auto range = orphans_.equal_range(s.app_id);
    for (auto o = range.first; o != range.second; ++o)
      if (near_to(s.volume, o->second.last_set)) {
        b_.set_volume(s.key, o->second.orig);
        break;
      }
  }
  entries_.clear();
  orphans_.clear();
  ++version_;
}

std::vector<LedgerRow> DuckEngine::ledger() const {
  std::vector<LedgerRow> rows;
  for (const auto& [k, e] : entries_) rows.push_back({k, e.app_id, e.orig, e.target});
  return rows;
}

int DuckEngine::recover(ISessionBackend& backend, const std::vector<LedgerRow>& rows) {
  if (rows.empty()) return 0;
  const std::vector<SessionInfo> list = backend.list();
  int n = 0;
  for (const auto& r : rows)
    for (const auto& s : list) {
      // The key is per session instance and changes when the program restarts, but Windows keeps the lowered volume per program: match the program too.
      if (s.key != r.key && (r.app_id.empty() || s.app_id != r.app_id)) continue;
      // Still lowered (between the ducked and the original volume): put it back.  Anything else was set by the owner since.
      if (s.volume >= r.target - kEps && s.volume < r.orig - 0.005f && backend.set_volume(s.key, r.orig)) ++n;
    }
  return n;
}

// ------------------------------------------------------------------------------------------------ Core Audio

namespace {

std::string take_wide(LPWSTR w) {
  if (!w) return {};
  std::string s = narrow(w);
  CoTaskMemFree(w);
  return s;
}

class CoreAudioBackend final : public ISessionBackend {
 public:
  CoreAudioBackend() {
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), en_.put_void())))
      throw std::runtime_error("no audio device enumerator");
  }

  std::vector<SessionInfo> list() override {
    std::vector<SessionInfo> out;
    vols_.clear();
    std::string default_id;
    {
      ComPtr<IMMDevice> d;
      if (SUCCEEDED(en_->GetDefaultAudioEndpoint(eRender, eConsole, d.put()))) default_id = device_id(d.get());
    }
    ComPtr<IMMDeviceCollection> col;
    if (FAILED(en_->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, col.put()))) return out;
    UINT n = 0;
    col->GetCount(&n);
    std::map<std::string, ComPtr<IAudioSessionManager2>> fresh;
    for (UINT i = 0; i < n; ++i) {
      ComPtr<IMMDevice> dev;
      if (FAILED(col->Item(i, dev.put()))) continue;
      const std::string id = device_id(dev.get());
      ComPtr<IAudioSessionManager2> mgr;
      auto cached = mgrs_.find(id);
      if (cached != mgrs_.end()) mgr = std::move(cached->second);
      else if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, mgr.put_void()))) continue;
      ComPtr<IAudioSessionEnumerator> se;
      int count = 0;
      if (FAILED(mgr->GetSessionEnumerator(se.put())) || FAILED(se->GetCount(&count))) continue;  // stale manager: dropped, redone next time
      for (int k = 0; k < count; ++k) {
        ComPtr<IAudioSessionControl> ctl;
        if (FAILED(se->GetSession(k, ctl.put()))) continue;
        ComPtr<IAudioSessionControl2> c2;
        if (FAILED(ctl->QueryInterface(__uuidof(IAudioSessionControl2), c2.put_void()))) continue;
        AudioSessionState st = AudioSessionStateInactive;
        ctl->GetState(&st);
        if (st == AudioSessionStateExpired) continue;
        ComPtr<ISimpleAudioVolume> vol;
        if (FAILED(ctl->QueryInterface(__uuidof(ISimpleAudioVolume), vol.put_void()))) continue;
        SessionInfo s;
        LPWSTR w = nullptr;
        if (FAILED(c2->GetSessionInstanceIdentifier(&w))) continue;
        s.key = id + "|" + take_wide(w);
        w = nullptr;
        if (SUCCEEDED(c2->GetSessionIdentifier(&w))) s.app_id = take_wide(w);
        DWORD pid = 0;
        c2->GetProcessId(&pid);
        s.pid = pid;
        s.system_sounds = c2->IsSystemSoundsSession() == S_OK;
        s.active = st == AudioSessionStateActive;
        s.on_default = id == default_id;
        float v = 1;
        BOOL mute = FALSE;
        vol->GetMasterVolume(&v);
        vol->GetMute(&mute);
        s.volume = v;
        s.muted = mute != FALSE;
        ComPtr<IAudioMeterInformation> meter;
        float peak = 0;
        if (SUCCEEDED(ctl->QueryInterface(__uuidof(IAudioMeterInformation), meter.put_void()))) meter->GetPeakValue(&peak);
        s.peak = peak;
        vols_[s.key] = std::move(vol);
        out.push_back(std::move(s));
      }
      fresh[id] = std::move(mgr);
    }
    mgrs_ = std::move(fresh);
    return out;
  }

  bool set_volume(const std::string& key, float v) override {
    auto it = vols_.find(key);
    if (it == vols_.end()) return false;
    return SUCCEEDED(it->second->SetMasterVolume(std::clamp(v, 0.0f, 1.0f), nullptr));
  }

 private:
  static std::string device_id(IMMDevice* dev) {
    LPWSTR id = nullptr;
    std::string s;
    if (SUCCEEDED(dev->GetId(&id)) && id) s = narrow(id);
    if (id) CoTaskMemFree(id);
    return s;
  }
  ComPtr<IMMDeviceEnumerator> en_;
  std::map<std::string, ComPtr<IAudioSessionManager2>> mgrs_;
  std::map<std::string, ComPtr<ISimpleAudioVolume>> vols_;
};

std::atomic<MediaDucker*> g_active{nullptr};

std::vector<LedgerRow> read_ledger(const std::filesystem::path& p) {
  std::vector<LedgerRow> rows;
  std::ifstream in(p);
  std::string line;
  while (std::getline(in, line)) {
    std::vector<std::string> f;
    std::stringstream ss(line);
    std::string part;
    while (std::getline(ss, part, '\t')) f.push_back(part);
    if (f.size() != 4) continue;
    rows.push_back({f[0], f[1], static_cast<float>(std::atof(f[2].c_str())), static_cast<float>(std::atof(f[3].c_str()))});
  }
  return rows;
}

void write_ledger(const std::filesystem::path& p, const std::vector<LedgerRow>& rows) {
  std::error_code ec;
  if (rows.empty()) {
    std::filesystem::remove(p, ec);
    return;
  }
  const auto tmp = std::filesystem::path(p).concat(".tmp");
  {
    std::ofstream out(tmp, std::ios::trunc);
    for (const auto& r : rows) out << r.key << '\t' << r.app_id << '\t' << std::format("{:.6f}\t{:.6f}", r.orig, r.target) << '\n';
  }
  std::filesystem::rename(tmp, p, ec);
}

}  // namespace

std::unique_ptr<ISessionBackend> make_core_audio_backend() { return std::make_unique<CoreAudioBackend>(); }

// ------------------------------------------------------------------------------------------------ MediaDucker

MediaDucker::MediaDucker(DuckSettings s, std::filesystem::path ledger) : s_(s), ledger_(std::move(ledger)) {
  if (s_.own_pid == 0) s_.own_pid = GetCurrentProcessId();
  thread_ = std::thread([this] { run(); });
  g_active = this;
}

MediaDucker::~MediaDucker() {
  MediaDucker* self = this;
  g_active.compare_exchange_strong(self, nullptr);
  {
    std::lock_guard lk(mu_);
    quit_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
}

void MediaDucker::post(Cmd c) {
  {
    std::lock_guard lk(mu_);
    cmds_.push_back(c);
  }
  cv_.notify_all();
}

void MediaDucker::duck() { post(Cmd::Duck); }
void MediaDucker::restore() { post(Cmd::Restore); }
void MediaDucker::extend() { post(Cmd::Extend); }

void MediaDucker::restore_now() {
  std::unique_lock lk(mu_);
  const uint64_t ticket = ++posted_all_;
  cmds_.push_back(Cmd::RestoreAll);
  cv_.notify_all();
  cv_.wait_for(lk, std::chrono::milliseconds(1500), [&] { return done_all_ >= ticket || quit_; });
}

void MediaDucker::restore_all_registered() {
  if (MediaDucker* d = g_active.load()) d->restore_now();
  MediaPauser::restore_all_registered();  // on_wake = "pause": resume what Max paused, too
}

void MediaDucker::run() {
  ComScope com;  // this thread is its own multithreaded apartment; every Core Audio object lives and dies here
  std::unique_ptr<ISessionBackend> backend;
  try {
    backend = make_core_audio_backend();
  } catch (const std::exception& e) {
    log_warn("audio", "media ducking unavailable: {}", e.what());
  }
  std::unique_ptr<DuckEngine> eng;
  uint64_t seen = 0;
  if (backend) {
    eng = std::make_unique<DuckEngine>(*backend, s_);
    if (!ledger_.empty()) {
      try {
        const int n = DuckEngine::recover(*backend, read_ledger(ledger_));
        if (n > 0) log_info("audio", "media ducking: put back {} session(s) an earlier run left lowered", n);
        std::error_code ec;
        std::filesystem::remove(ledger_, ec);
      } catch (const std::exception& e) {
        log_warn("audio", "media ducking recovery failed: {}", e.what());
      }
    }
    seen = eng->ledger_version();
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
        // One failing command must not abandon the rest: a Restore queued behind it would leave the owner's volume down.
        // The restoring ones are tried again a couple of times.
        for (Cmd c : cmds) {
          const bool restoring = c == Cmd::Restore || c == Cmd::RestoreAll;
          for (int attempt = 0; attempt < (restoring ? 3 : 1); ++attempt) {
            try {
              switch (c) {
                case Cmd::Duck: eng->duck(now); break;
                case Cmd::Restore: eng->restore(now); break;
                case Cmd::Extend: eng->extend(now); break;
                case Cmd::RestoreAll: eng->restore_all(); break;
              }
              break;
            } catch (const std::exception& e) {
              log_warn("audio", "media ducking command failed: {}", e.what());
            }
          }
        }
        if (quit) eng->restore_all();
        else eng->tick(now);
        if (!ledger_.empty() && eng->ledger_version() != seen) {
          seen = eng->ledger_version();
          write_ledger(ledger_, eng->ledger());
        }
        wait_ms = eng->next_tick_ms();
      } catch (const std::exception& e) {
        log_warn("audio", "media ducking step failed: {}", e.what());
        wait_ms = kHoldTickMs;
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
}

}  // namespace max::audio
