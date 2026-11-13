// max_bargein_live: real-speaker check of the barge-in detector.  Max's offline voice speaks N sentences through the
// speakers while the microphone is captured; the detector must stay quiet on Max's own voice.  (Never prints what
// was spoken beyond its index; no audio is stored.)
//   max_bargein_live [--sentences N] [--mic NAME] [--out NAME] [--owner-db X]
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "audio/capture.hpp"
#include "audio/vad.hpp"
#include "bargein/bargein.hpp"
#include "core/config.hpp"
#include "core/log.hpp"
#include "core/util.hpp"
#include "tts/voice.hpp"

#ifndef MAX_PY_DIR
#define MAX_PY_DIR "C:/Users/shash/playground/max"
#endif

namespace {
const char* kSentences[] = {
    "Sure. The capital of France is Paris.",
    "It is about seven weeks until the end of the year.",
    "Your meeting starts at three o'clock this afternoon.",
    "I found two files with that name in your documents folder.",
    "The weather today is mostly sunny with a light breeze.",
    "Okay, I have added milk and eggs to your shopping list.",
    "That will take about ten minutes if the traffic is light.",
    "There are three unread messages waiting in your inbox.",
    "The battery is at sixty percent and charging normally.",
    "Here is a quick summary of what I found online.",
    "I can set a timer for you, just tell me how long.",
    "Tomorrow looks busy, with two calls and a lunch meeting.",
};
}  // namespace

int main(int argc, char** argv) {
  int n = 10;
  std::string mic, out;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--sentences" && i + 1 < argc) n = std::atoi(argv[++i]);
    else if (a == "--mic" && i + 1 < argc) mic = argv[++i];
    else if (a == "--out" && i + 1 < argc) out = argv[++i];
  }
  max::Json cfg = max::config_defaults();
  if (!out.empty()) cfg["tts"]["output_device"] = out;
  max::tts::Voice voice(max::tts::TtsSettings::from_config(cfg), std::nullopt);
  max::audio::SileroVad vad(max::audio::find_silero_model(MAX_PY_DIR));
  max::bargein::BargeInDetector det(max::bargein::BargeInConfig{}, [&](const float* f) { return vad(f); }, voice.reference(),
                                    [&] { vad.reset(); });
  max::audio::CaptureStream cap;
  std::string err;
  if (!cap.start(mic, err)) {
    std::fprintf(stderr, "cannot open the microphone: %s\n", err.c_str());
    return 1;
  }
  std::printf("microphone: %s\n", cap.description().c_str());

  std::atomic<bool> running{true};
  std::atomic<int> events{0}, frames{0};
  std::atomic<double> last_event_ts{0};
  std::atomic<int> state_seen{0};
  double noise_db_sum = 0;
  std::thread reader([&] {
    std::vector<float> f(512);
    while (running) {
      if (cap.available() < 512) {
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
        continue;
      }
      cap.read(f.data(), 512);
      const double ts = max::monotonic_seconds() - static_cast<double>(cap.available()) / 16000.0;
      ++frames;
      if (auto ev = det.feed(f.data(), ts)) {
        ++events;
        last_event_ts = ev->ts;
      }
    }
  });

  std::this_thread::sleep_for(std::chrono::seconds(2));  // ambient: noise floor
  int quiet = 0, armed_at = -1;
  int events_after_armed = 0;
  for (int i = 0; i < n; ++i) {
    det.begin();
    const int before = events.load();
    const auto t0 = std::chrono::steady_clock::now();
    voice.say(kSentences[i % 12]);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));  // the tail of the echo
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const int fired = events.load() - before;
    const auto st = det.state();
    if (armed_at < 0 && (st == max::bargein::BargeState::Ready || st == max::bargein::BargeState::Clean)) armed_at = i;
    const bool counts = st == max::bargein::BargeState::Ready || (armed_at >= 0 && i > armed_at);
    if (counts) events_after_armed += fired;
    if (fired == 0) ++quiet;
    std::printf("sentence %2d: %.1f s  state=%-9s triggers=%d  delay=%3.0f ms corr=%.2f\n", i + 1, secs, max::bargein::to_string(st), fired,
                det.delay_s() * 1000.0, det.correlation());
  }
  running = false;
  reader.join();
  voice.close();
  cap.stop();
  (void)noise_db_sum;
  (void)state_seen;
  std::printf("RESULT: %d of %d sentences without a trigger; triggers after the detector armed: %d; final state %s (%s)\n", quiet, n,
              events_after_armed, max::bargein::to_string(det.state()),
              det.state() == max::bargein::BargeState::Disabled ? det.disabled_reason().c_str() : det.last_arm_note().c_str());
  return 0;
}
