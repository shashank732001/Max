// maxaudio: pause-on-wake.  [audio] on_wake = "pause": when Max wakes, every media session that is Playing (Windows Global System Media
// Transport Controls: a YouTube tab, Spotify, a video player) is paused; when the conversation ends, ONLY the sessions Max paused are
// resumed, and only if they are still as Max left them (still Paused, same track, never played again meanwhile).  Whatever the owner
// paused or changed themselves is left alone.  Programs without transport controls are not touched here: the ducker (kept running next
// to the pauser, see CombinedDucker) turns those down as before.
//
// Layers like duck.hpp: PauseEngine is the pure logic (fake backend in tests), MediaPauser runs it on its own thread against GSMTC
// (C++/WinRT) and keeps a ledger file (data\media_pause.tsv) so a Max killed while paused resumes the sessions at its next start.
#pragma once
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio/duck.hpp"
#include "core/config.hpp"

namespace max::audio {

/// [audio] on_wake: "duck" (default; also for anything unknown) or "pause".
enum class OnWake { Duck, Pause };
OnWake parse_on_wake(const Json& cfg);

struct MediaSession {
  std::string id;      // app user model id (a suffix "|n" tells apart several sessions of one program)
  bool playing = false;
  bool paused = false;
  bool can_pause = false;
  std::string track;   // title and artist: a change means the owner moved on
  uint32_t plays = 0;  // how many times the session went to Playing since the backend first saw it (an owner play/pause shows here)
};

class IMediaBackend {
 public:
  virtual ~IMediaBackend() = default;
  virtual std::vector<MediaSession> list() = 0;
  virtual bool pause(const std::string& id) = 0;  // false = refused or gone
  virtual bool play(const std::string& id) = 0;
};

struct PauseRow {
  std::string id;
  int64_t paused_at = 0;  // unix seconds (the only two fields that reach the ledger file)
  std::string track;
  uint32_t plays = 0;
};

struct PauseSettings {
  double cap_s = 60;      // safety: a pause nobody extended for this long is released
  double recent_s = 300;  // crash recovery resumes only pauses younger than this
};

class PauseEngine {
 public:
  PauseEngine(IMediaBackend& backend, PauseSettings s = {}, std::function<int64_t()> wall_clock = {});

  /// Nested like DuckEngine: the first duck() pauses what is Playing, the last restore() resumes what is still ours.  Times in ms.
  void duck(double now_ms);
  void restore(double now_ms);
  void extend(double now_ms);
  void restore_all();
  void tick(double now_ms);
  double next_tick_ms() const { return depth_ > 0 ? 250 : -1; }

  int depth() const { return depth_; }
  const std::vector<PauseRow>& rows() const { return rows_; }
  uint64_t version() const { return version_; }
  /// Crash recovery: resume rows younger than recent_s whose session is still Paused; older rows are dropped without action.
  static int recover(IMediaBackend& backend, const std::vector<PauseRow>& rows, int64_t now_unix, double recent_s = 300);

 private:
  void resume();
  IMediaBackend& b_;
  PauseSettings s_;
  std::function<int64_t()> wall_;
  int depth_ = 0;
  double deadline_ms_ = 0;
  std::vector<PauseRow> rows_;
  uint64_t version_ = 0;
};

std::vector<PauseRow> read_pause_ledger(const std::filesystem::path& p);
void write_pause_ledger(const std::filesystem::path& p, const std::vector<PauseRow>& rows);  // empty rows = delete the file

class MediaPauser final : public IDucker {
 public:
  explicit MediaPauser(PauseSettings s = {}, std::filesystem::path ledger = {});
  ~MediaPauser() override;
  MediaPauser(const MediaPauser&) = delete;
  MediaPauser& operator=(const MediaPauser&) = delete;
  void duck() override { post(Cmd::Duck); }
  void restore() override { post(Cmd::Restore); }
  void extend() override { post(Cmd::Extend); }
  void restore_now() override;
  /// For a console control handler (any thread).
  static void restore_all_registered();

 private:
  enum class Cmd { Duck, Restore, Extend, RestoreAll };
  void post(Cmd c);
  void run();
  PauseSettings s_;
  std::filesystem::path ledger_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::vector<Cmd> cmds_;
  uint64_t posted_all_ = 0, done_all_ = 0;
  bool quit_ = false;
  std::thread thread_;
};

/// Drives two duckers as one (on_wake = "pause": the pauser plus the ducker that covers what cannot be paused).  `second` may be null.
class CombinedDucker final : public IDucker {
 public:
  CombinedDucker(std::shared_ptr<IDucker> first, std::shared_ptr<IDucker> second) : a_(std::move(first)), b_(std::move(second)) {}
  void duck() override { a_->duck(); if (b_) b_->duck(); }
  void restore() override { a_->restore(); if (b_) b_->restore(); }
  void extend() override { a_->extend(); if (b_) b_->extend(); }
  void restore_now() override { a_->restore_now(); if (b_) b_->restore_now(); }

 private:
  std::shared_ptr<IDucker> a_, b_;
};

}  // namespace max::audio
