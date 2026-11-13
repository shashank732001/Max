// maxtts: the seams of the voice (HTTP transport, audio output, offline voice) so that tests can substitute fakes
// that need no network, speakers or SAPI.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace max::tts {

/// The output device could not be opened or written.
struct AudioDeviceError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

/// Lets another thread abort a blocking request: the transport installs a hook that cancels it.
class CancelToken {
 public:
  void cancel() {
    std::lock_guard lk(mu_);
    cancelled_.store(true);
    if (hook_) hook_();
  }
  bool cancelled() const { return cancelled_.load(); }
  /// Transport side.  If the token is already cancelled the hook runs at once.
  void set_hook(std::function<void()> h) {
    std::lock_guard lk(mu_);
    hook_ = std::move(h);
    if (cancelled_.load() && hook_) hook_();
  }
  void clear_hook() {
    std::lock_guard lk(mu_);
    hook_ = nullptr;
  }

 private:
  std::mutex mu_;
  std::atomic<bool> cancelled_{false};
  std::function<void()> hook_;
};

struct HttpRequest {
  std::string method = "POST";
  std::string target;  // path and query, relative to the transport's base URL
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  std::shared_ptr<CancelToken> cancel;  // may be null
};

enum class NetError { None, Timeout, Network };

struct HttpResult {
  int status = 0;            // 0 when no response arrived
  NetError error = NetError::None;
  std::string detail;        // short, log-safe description of a network error
  std::string body;          // response body of a non-200 answer (first 4 KiB)
};

/// Called for every piece of a 200 response as it arrives; return false to abandon the response.
using ChunkSink = std::function<bool(const uint8_t*, size_t)>;

/// Blocking HTTP client; one instance is shared by worker threads (keep-alive connections are reused).
class ITransport {
 public:
  virtual ~ITransport() = default;
  /// Never throws.  A 200 answer streams to `on_chunk`; any other status is returned with its body.
  virtual HttpResult request(const HttpRequest& req, const ChunkSink& on_chunk) = 0;
  virtual void close() {}
};

/// One utterance's audio output (int16 mono at the rate given when it was made).
class IAudioOut {
 public:
  virtual ~IAudioOut() = default;
  /// Queue samples; blocks while the device already has about 100 ms queued.  Returns promptly after abort().
  /// Throws AudioDeviceError if the device cannot be opened.
  virtual void write(const int16_t* samples, size_t n) = 0;
  /// Wait until everything written has been played (or abort()).
  virtual void finish() = 0;
  /// Any thread: silence at once and unblock write()/finish().  Idempotent.
  virtual void abort() = 0;
  virtual uint64_t samples_written() const = 0;
};

struct OfflineRender {
  std::vector<int16_t> pcm;  // mono
  int rate = 0;
};

/// The offline Windows voice.  Must be callable concurrently from worker threads.
class IOfflineVoice {
 public:
  virtual ~IOfflineVoice() = default;
  /// Render `text` to memory (empty optional = cannot render).  Returns early if `stop` becomes true.
  virtual std::optional<OfflineRender> render(std::string_view text, const std::atomic<bool>& stop) = 0;
  /// Speak straight to the default device (backup path when rendering fails); stops when `stop` becomes true.
  virtual bool speak_direct(std::string_view text, const std::atomic<bool>& stop) = 0;
};

}  // namespace max::tts
