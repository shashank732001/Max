// Test doubles for maxtts: a scripted HTTP transport, a recording audio output and a fake offline voice.
// None of them touches the network, the speakers or SAPI.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstring>
#include <optional>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "tts/interfaces.hpp"
#include "tts/voice.hpp"

namespace fake {

using namespace max::tts;

struct Scenario {
  int status = 200;
  std::vector<std::vector<uint8_t>> chunks;   // delivered in order (status 200)
  int chunk_delay_ms = 0;                     // pause before every chunk
  NetError error = NetError::None;            // reported after the chunks
  std::string body;                           // body of a non-200 answer
  bool stall = false;                         // after the chunks: hang until cancelled (or `stall_ms`)
  int stall_ms = 60000;
};

class Transport final : public ITransport {
 public:
  std::function<Scenario(const HttpRequest&)> script;
  std::mutex mu;
  std::vector<HttpRequest> requests;
  std::atomic<int> concurrent{0}, max_concurrent{0};

  int count() {
    std::lock_guard lk(mu);
    return static_cast<int>(requests.size());
  }

  HttpResult request(const HttpRequest& req, const ChunkSink& on_chunk) override {
    {
      std::lock_guard lk(mu);
      requests.push_back(req);
    }
    const int now = ++concurrent;
    int prev = max_concurrent.load();
    while (now > prev && !max_concurrent.compare_exchange_weak(prev, now)) {
    }
    struct Dec {
      Transport& t;
      ~Dec() { --t.concurrent; }
    } dec{*this};
    Scenario sc = script ? script(req) : Scenario{};
    HttpResult res;
    res.status = sc.status;
    if (sc.status != 200) {
      res.body = sc.body;
      return res;
    }
    auto cancelled = [&] { return req.cancel && req.cancel->cancelled(); };
    for (const auto& c : sc.chunks) {
      if (sc.chunk_delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(sc.chunk_delay_ms));
      if (cancelled()) return res;
      if (!on_chunk(c.data(), c.size())) return res;
    }
    if (sc.stall) {
      for (int waited = 0; waited < sc.stall_ms && !cancelled(); waited += 5) std::this_thread::sleep_for(std::chrono::milliseconds(5));
      if (cancelled()) return res;
    }
    res.error = sc.error;
    res.detail = sc.error == NetError::Timeout ? "timeout" : sc.error == NetError::Network ? "fake" : "";
    return res;
  }
};

class Out final : public IAudioOut {
 public:
  explicit Out(int r, int ms_per_write = 0) : rate(r), delay_ms(ms_per_write) {}
  void write(const int16_t* s, size_t n) override {
    if (aborted.load()) return;
    if (delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    std::lock_guard lk(mu);
    samples.insert(samples.end(), s, s + n);
    written = samples.size();
    ++writes;
  }
  void finish() override { finished = true; }
  void abort() override { aborted = true; }
  uint64_t samples_written() const override { return written.load(); }

  int rate;
  int delay_ms;
  std::mutex mu;
  std::vector<int16_t> samples;
  std::atomic<uint64_t> written{0};
  std::atomic<bool> aborted{false}, finished{false};
  int writes = 0;
};

class Outs {
 public:
  int write_delay_ms = 0;
  bool fail_open = false;
  std::mutex mu;
  std::vector<std::shared_ptr<Out>> made;

  std::function<std::unique_ptr<IAudioOut>(int)> factory() {
    return [this](int rate) -> std::unique_ptr<IAudioOut> {
      if (fail_open) throw AudioDeviceError("fake: no device");
      auto o = std::make_unique<Shared>(this, rate);
      return o;
    };
  }
  std::vector<std::shared_ptr<Out>> list() {
    std::lock_guard lk(mu);
    return made;
  }

 private:
  // The factory hands out unique_ptr<IAudioOut>; keep a shared handle to the recording object for assertions.
  struct Shared final : IAudioOut {
    Shared(Outs* o, int rate) : inner(std::make_shared<Out>(rate, o->write_delay_ms)) {
      std::lock_guard lk(o->mu);
      o->made.push_back(inner);
    }
    void write(const int16_t* s, size_t n) override { inner->write(s, n); }
    void finish() override { inner->finish(); }
    void abort() override { inner->abort(); }
    uint64_t samples_written() const override { return inner->samples_written(); }
    std::shared_ptr<Out> inner;
  };
};

class Offline final : public IOfflineVoice {
 public:
  std::atomic<int> renders{0}, directs{0};
  bool can_render = true;
  int rate = 22050;
  std::vector<int16_t> pcm = std::vector<int16_t>(4410, 1234);
  std::optional<OfflineRender> render(std::string_view, const std::atomic<bool>&) override {
    ++renders;
    if (!can_render) return std::nullopt;
    return OfflineRender{pcm, rate};
  }
  bool speak_direct(std::string_view, const std::atomic<bool>&) override {
    ++directs;
    return true;
  }
};

inline std::vector<uint8_t> pcm_bytes(const std::vector<int16_t>& s) {
  std::vector<uint8_t> b(s.size() * 2);
  std::memcpy(b.data(), s.data(), b.size());
  return b;
}

/// A ramp 1..n as int16 samples.
inline std::vector<int16_t> ramp(size_t n, int16_t base = 1) {
  std::vector<int16_t> v(n);
  for (size_t i = 0; i < n; ++i) v[i] = static_cast<int16_t>(base + static_cast<int>(i % 20000));
  return v;
}

/// Split bytes into chunks of the given sizes (cycled); odd sizes split samples in half.
inline std::vector<std::vector<uint8_t>> split(const std::vector<uint8_t>& b, const std::vector<size_t>& sizes) {
  std::vector<std::vector<uint8_t>> out;
  size_t at = 0, i = 0;
  while (at < b.size()) {
    const size_t n = std::min(sizes[i++ % sizes.size()], b.size() - at);
    out.emplace_back(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + n));
    at += n;
  }
  return out;
}

struct Rig {
  std::shared_ptr<Transport> tp = std::make_shared<Transport>();
  Transport* transport;
  Outs outs;
  std::shared_ptr<Offline> offline = std::make_shared<Offline>();
  std::atomic<double> clock{1000.0};
  std::unique_ptr<Voice> voice;

  explicit Rig(const std::string& key = "TEST-KEY", TtsSettings s = {}) : transport(tp.get()) {
    VoiceDeps d;
    d.transport = tp;
    d.make_out = outs.factory();
    d.offline = offline;
    d.clock = [this] { return clock.load(); };
    voice = std::make_unique<Voice>(std::move(s), key.empty() ? std::nullopt : std::optional<std::string>(key), std::move(d));
  }
};

}  // namespace fake
