// maxtts: Max's voice.  Port of maxbot/tts.py (Voice), phrases.py and the stock-phrase cache.
// ElevenLabs streaming text-to-speech over WinHTTP with an offline Windows (SAPI) fallback.
#pragma once
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "bargein/bargein.hpp"
#include "core/config.hpp"
#include "tts/interfaces.hpp"

namespace max::tts {

inline constexpr const char* kDefaultBaseUrl = "https://api.elevenlabs.io";
inline constexpr const char* kDefaultVoiceId = "CwhRBWXzGAHq8TQ4Fs17";  // "Roger" (premade)
inline constexpr const char* kDefaultModelId = "eleven_flash_v2_5";
inline constexpr const char* kDefaultOutputFormat = "pcm_24000";
inline constexpr int kChimeRate = 24000;

/// `[tts]` of config.toml (+ audio.output_device, app.ack_phrases / progress_phrases for the stock phrases).
struct TtsSettings {
  std::string base_url = kDefaultBaseUrl;
  std::string voice_id = kDefaultVoiceId;
  std::string model_id = kDefaultModelId;
  std::string output_format = kDefaultOutputFormat;
  double stability = 0.5, similarity_boost = 0.75, style = 0.0, speed = 1.0;
  bool use_speaker_boost = true;
  std::optional<int> optimize_streaming_latency;
  double prebuffer_ms = 120;
  double chime_volume = 0.25;
  std::string offline_voice = "David";
  int offline_rate = 1;
  int offline_volume = 100;
  double connect_timeout_s = 5.0;
  double read_timeout_s = 15.0;
  std::string output_device;                 // "" = default device
  std::filesystem::path cache_dir;           // resolved
  std::vector<std::string> stock_texts;      // fixed phrases whose audio is cached

  static TtsSettings from_config(const Json& cfg);
  int sample_rate() const;                   // of output_format (24000 for pcm_24000)
};

/// "pcm_24000" -> 24000; nullopt for non-PCM / unsupported formats.
std::optional<int> parse_pcm_rate(std::string_view output_format);

/// A non-200 ElevenLabs answer turned into a log-safe reason ("401 unauthorized ...", "quota exceeded", ...).
std::string classify_http_error(int status, std::string_view body);
/// ElevenLabs' own error code and message from an error body, trimmed to 200 chars ("" if absent).
std::string provider_reason(std::string_view body);

/// Short pleasant tones as int16 mono PCM (kinds: wake, done, error, confirm, ack).  Throws std::invalid_argument.
std::vector<int16_t> synth_chime(std::string_view kind, double volume = 0.25, int rate = kChimeRate);

// ---- stock phrases (phrases.py) ----
const std::vector<std::string>& ack_phrases();
const std::vector<std::string>& progress_phrases();
const std::vector<std::string>& closing_phrases();
/// "Done.", "Opened." ...: what Max says after an action; cached like the other stock phrases.
const std::vector<std::string>& confirmation_phrases();
inline constexpr const char* kOkay = "Okay.";
inline constexpr const char* kSleepLine = "Okay. Just say my name when you need me.";
inline constexpr const char* kShutdownLine = "Shutting down. Bye!";
/// Every phrase whose audio is worth caching (order kept, duplicates dropped).
std::vector<std::string> stock_phrases(const std::vector<std::string>& extra = {});

// ---- cache key (identical to tts.py so the Python and C++ versions share cache\tts) ----
/// sha1(json.dumps([voice_id, model_id, output_format, voice_settings], sort_keys=True))[:10]
std::string stock_prefix(const TtsSettings& s);
/// "<prefix>_<sha1(text)[:12]>.pcm"
std::string stock_file_name(const TtsSettings& s, std::string_view text);
/// Delete the cached stock phrases (*.pcm in `dir`, nothing else, never the memory vault).  Returns how many files went.
int clear_stock_cache(const std::filesystem::path& dir);
/// Python's repr(float) (used to build the key).
std::string py_float_repr(double v);

/// The request for one sentence: POST /v1/text-to-speech/{voice_id}/stream?output_format=...
HttpRequest make_tts_request(const TtsSettings& s, const std::string& api_key, std::string_view text);

struct VoiceDeps {
  std::shared_ptr<ITransport> transport;                                    // default: WinHTTP
  std::function<std::unique_ptr<IAudioOut>(int rate)> make_out;             // default: WASAPI + echo-reference tap
  std::shared_ptr<IOfflineVoice> offline;                                   // default: SAPI
  std::function<double()> clock;                                            // monotonic seconds; default steady clock
};

/// Blocking text-to-speech.  Safe to call from multiple worker threads.
class Voice {
 public:
  /// One sentence being fetched from ElevenLabs on a worker thread.
  class Prefetch;

  /// `api_key` is passed in by the caller (it comes from the vault); it is never read from disk or environment
  /// and never logged.  nullopt or empty = offline voice only.
  Voice(TtsSettings settings, std::optional<std::string> api_key, VoiceDeps deps = {});
  ~Voice();
  Voice(const Voice&) = delete;
  Voice& operator=(const Voice&) = delete;

  /// Start fetching `text`'s audio now (while an earlier sentence plays); say(text, handle) plays it.  Returns null
  /// when there is nothing to prefetch (offline voice, ElevenLabs paused) or two fetches are already running.
  std::shared_ptr<Prefetch> prepare(std::string_view text);
  /// Abandon a prefetch that will not be played (cancels its request; null is fine).
  void discard(const std::shared_ptr<Prefetch>& pf);
  /// Speak (blocks until done, stopped or failed).
  void say(std::string_view text, std::shared_ptr<Prefetch> prepared = nullptr);
  /// Render `text` to a RIFF/WAV (PCM16 mono) in memory without playing it (the phone remote): ElevenLabs when a key is set and it is
  /// not paused, else the offline voice.  nullopt = nothing could be rendered.  Safe from any thread; never touches the speakers.
  std::optional<std::vector<uint8_t>> synthesize_wav(std::string_view text);
  /// Cut playback immediately (any thread).
  void stop();
  /// In the background: open the keep-alive connection and load/create the cached stock phrases.
  void warm_up();
  /// Load cached stock phrases for the current voice, synthesising the missing ones.  Returns how many are ready.
  int prepare_stock();
  /// Play a chime (blocking).  Throws std::invalid_argument for an unknown kind.
  void chime(std::string_view kind);
  void close();

  /// Everything sent to the speakers, for barge-in's echo model.
  bargein::EchoReference& reference() { return reference_; }
  /// Called (any thread) when the first sample of an utterance is handed to the output device.
  void set_on_first_audio(std::function<void()> fn);
  /// True while ElevenLabs is paused by the circuit breaker.
  bool elevenlabs_paused() const;
  const TtsSettings& settings() const { return s_; }
  bool has_api_key() const { return !api_key_.empty(); }

 private:
  enum class Outcome { Done, Interrupted, Failed, DeviceError };
  struct SayResult {
    Outcome outcome = Outcome::Done;
    std::string reason;
  };
  std::shared_ptr<Prefetch> start_prefetch(std::string text);
  void fetch(const std::shared_ptr<Prefetch>& pf);
  SayResult say_elevenlabs(const std::string& text, std::shared_ptr<Prefetch> pf);
  void say_offline(const std::string& text);
  void play_samples(const int16_t* pcm, size_t n, int rate);
  void note_eleven_failure(const std::string& reason);
  void first_audio();
  void set_current(std::shared_ptr<IAudioOut> out, std::shared_ptr<Prefetch> pf);
  std::optional<std::vector<uint8_t>> synthesize_stock(const std::string& text);
  void drop_stale_cache() const;

  TtsSettings s_;
  std::string api_key_;
  VoiceDeps deps_;
  int rate_;
  bargein::EchoReference reference_;
  std::atomic<bool> stop_{false};
  std::atomic<int> epoch_{0};
  std::atomic<double> eleven_off_until_{0.0};
  std::mutex state_mu_;
  std::shared_ptr<IAudioOut> cur_out_;
  std::shared_ptr<Prefetch> cur_prefetch_;
  std::mutex cb_mu_;
  std::function<void()> on_first_audio_;
  // outstanding fetches (ElevenLabs limits concurrent requests; two like the Python version)
  std::mutex fetch_mu_;
  std::condition_variable fetch_cv_;
  int outstanding_ = 0;
  int running_threads_ = 0;
  std::vector<std::weak_ptr<Prefetch>> live_;
  // stock phrases
  std::mutex stock_mu_;
  std::unordered_map<std::string, std::vector<uint8_t>> stock_;
  std::thread warm_thread_;
  std::shared_ptr<CancelToken> warm_cancel_;
  bool closed_ = false;
};

}  // namespace max::tts
