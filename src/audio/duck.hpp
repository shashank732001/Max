// maxaudio: media ducking.  While Max listens, thinks and talks, every OTHER program's audio session (a YouTube tab, a music
// player) is turned down to a fraction of what it was, so the owner can be heard over it; afterwards each session goes back to
// exactly the volume it had.  Only per-app session volumes (the Windows volume mixer's sliders) are touched, never the master
// volume, and only sessions Max itself changed: if the owner or the app moved a slider meanwhile, that session is left alone.
//
// Layers: DuckEngine is the pure logic (a session list in, volume writes out; no COM, no threads, explicit clock; unit-tested with a
// fake backend).  MediaDucker runs it on its own COM thread against Core Audio (IMMDeviceEnumerator -> IAudioSessionManager2 ->
// IAudioSessionEnumerator -> ISimpleAudioVolume / IAudioMeterInformation) and keeps a small ledger file so that a Max that was killed
// while ducking puts things right the next time it starts.
#pragma once
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/config.hpp"

namespace max::audio {

struct DuckSettings {
  bool enabled = true;
  double level = 0.15;      // a ducked session plays at this fraction of its own volume (0.15 = about -16 dB)
  double min_peak = 0.02;   // only duck a session whose meter peak is above this (0..1): nothing is touched when nothing is loud
  double fade_ms = 150;     // fade time, both ways
  double cap_s = 60;        // safety: ducking that nobody extended for this long is released
  uint32_t own_pid = 0;     // Max's own process: never ducked
  /// [audio] duck_media / duck_level / duck_min_level (defaults here, not in config_defaults()); out-of-range values are clamped.
  static DuckSettings from_config(const Json& cfg);
};

/// What the engine sees of one audio session.
struct SessionInfo {
  std::string key;     // unique for the life of the session (device + instance id)
  std::string app_id;  // stable for the same program across sessions (session identifier)
  uint32_t pid = 0;
  float volume = 1;    // ISimpleAudioVolume master volume of the session
  float peak = 0;      // meter peak 0..1
  bool active = false;
  bool muted = false;
  bool system_sounds = false;
  bool on_default = true;  // plays on the default render device
};

class ISessionBackend {
 public:
  virtual ~ISessionBackend() = default;
  virtual std::vector<SessionInfo> list() = 0;
  /// False = the session is gone.
  virtual bool set_volume(const std::string& key, float v) = 0;
};

struct LedgerRow {
  std::string key, app_id;
  float orig = 1, target = 1;
};

class DuckEngine {
 public:
  DuckEngine(ISessionBackend& backend, DuckSettings s);

  /// Nested: every duck() needs its restore().  Times are milliseconds on any steady clock.
  void duck(double now_ms);
  /// Releases one level; at zero every session we lowered fades back (those the owner did not change meanwhile).  No-op at zero.
  void restore(double now_ms);
  /// Another sign of life: the safety cap counts from here.  No-op unless ducked.
  void extend(double now_ms);
  /// Immediately and fully: depth to zero, every session we lowered (and that is still where we left it) back to its original volume.
  void restore_all();
  /// Scan and move volumes one step; call about every next_tick_ms().
  void tick(double now_ms);
  /// Milliseconds until the next tick is useful; negative = nothing to do until the next duck().
  double next_tick_ms() const;

  int depth() const { return depth_; }
  size_t managed() const { return entries_.size(); }
  const DuckSettings& settings() const { return s_; }
  /// What is ducked right now (for the ledger); version changes when the set of sessions changes.
  std::vector<LedgerRow> ledger() const;
  uint64_t ledger_version() const { return version_; }
  /// Put back sessions an earlier run left lowered (rows from its ledger): only those still between target and original.
  static int recover(ISessionBackend& backend, const std::vector<LedgerRow>& rows);

 private:
  struct Entry {
    std::string app_id;
    float orig = 1, last_set = 1, from = 1, to = 1;
    double t0 = 0;
    bool fading = false;
    float target = 1;  // the ducked volume
  };
  struct Orphan {  // a session that vanished while lowered; Windows may start the program's next session at that volume
    float orig, last_set;
    double at;
  };
  void step(double now_ms, Entry& e, const SessionInfo& s, float want);

  ISessionBackend& b_;
  DuckSettings s_;
  int depth_ = 0;
  double deadline_ms_ = 0;
  std::map<std::string, Entry> entries_;
  std::multimap<std::string, Orphan> orphans_;  // by app_id
  uint64_t version_ = 0;
  bool fading_ = false;
  double last_tick_ms_ = 0;
};

/// What MaxApp talks to (a fake in tests).
class IDucker {
 public:
  virtual ~IDucker() = default;
  virtual void duck() = 0;
  virtual void restore() = 0;
  virtual void extend() {}
  /// At once and complete (shutdown); blocks briefly.
  virtual void restore_now() {}
};

class MediaDucker final : public IDucker {
 public:
  /// Starts the COM thread.  `ledger` = a file to note what is lowered in (empty = none).
  explicit MediaDucker(DuckSettings s, std::filesystem::path ledger = {});
  ~MediaDucker() override;
  MediaDucker(const MediaDucker&) = delete;
  MediaDucker& operator=(const MediaDucker&) = delete;
  void duck() override;
  void restore() override;
  void extend() override;
  void restore_now() override;
  /// For a console control handler (any thread): restore_now() on the running ducker, if there is one.
  static void restore_all_registered();

 private:
  enum class Cmd { Duck, Restore, Extend, RestoreAll };
  void post(Cmd c);
  void run();
  DuckSettings s_;
  std::filesystem::path ledger_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::vector<Cmd> cmds_;
  uint64_t posted_all_ = 0, done_all_ = 0;
  bool quit_ = false;
  std::thread thread_;
};

/// A Windows session lister for tests/tools (the engine's real backend).  Must be used on a COM-initialised thread.
std::unique_ptr<ISessionBackend> make_core_audio_backend();

/// Milliseconds on the steady clock (what the engine's times are).
double duck_now_ms();

}  // namespace max::audio
