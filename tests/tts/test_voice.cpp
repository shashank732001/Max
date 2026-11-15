// Voice behaviour with a scripted transport, a recording output and a fake offline voice.
#include <doctest/doctest.h>

#include <chrono>
#include <cstring>
#include <fstream>
#include <optional>

#include "core/log.hpp"
#include "fakes.hpp"
#include "testutil.hpp"

using namespace fake;
namespace fs = std::filesystem;

namespace {

double ms_since(std::chrono::steady_clock::time_point t) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

std::vector<int16_t> all_samples(const std::shared_ptr<Out>& o) {
  std::lock_guard lk(o->mu);
  return o->samples;
}

Scenario ok_stream(const std::vector<int16_t>& pcm, std::vector<size_t> sizes = {4096}) {
  Scenario s;
  s.chunks = split(pcm_bytes(pcm), sizes);
  return s;
}

}  // namespace

TEST_CASE("tts: the request has the Python version's shape") {
  Rig r;
  max::tts::TtsSettings s;
  s.optimize_streaming_latency = 2;
  auto req = make_tts_request(s, "KEY", "Hello there");
  CHECK(req.method == "POST");
  CHECK(req.target == "/v1/text-to-speech/CwhRBWXzGAHq8TQ4Fs17/stream?output_format=pcm_24000&optimize_streaming_latency=2");
  auto j = max::Json::parse(req.body);
  CHECK(j["text"] == "Hello there");
  CHECK(j["model_id"] == "eleven_flash_v2_5");
  CHECK(j["voice_settings"]["stability"] == 0.5);
  CHECK(j["voice_settings"]["similarity_boost"] == 0.75);
  CHECK(j["voice_settings"]["style"] == 0.0);
  CHECK(j["voice_settings"]["speed"] == 1.0);
  CHECK(j["voice_settings"]["use_speaker_boost"] == true);
  bool has_key = false;
  for (auto& [k, v] : req.headers)
    if (k == "xi-api-key") has_key = (v == "KEY");
  CHECK(has_key);
  CHECK(make_tts_request(max::tts::TtsSettings{}, "K", "x").target.find("optimize") == std::string::npos);
}

TEST_CASE("tts: PCM streamed in odd-sized chunks arrives sample-exact (chunks split mid-sample)") {
  Rig r;
  const auto pcm = ramp(30000);  // 1.25 s at 24 kHz
  r.tp->script = [&](const HttpRequest&) { return ok_stream(pcm, {1, 3, 4095, 7, 1001, 2, 5000, 13}); };
  std::atomic<int> first{0};
  r.voice->set_on_first_audio([&] { ++first; });
  r.voice->say("A sentence.");
  auto outs = r.outs.list();
  REQUIRE(outs.size() == 1);
  CHECK(outs[0]->rate == 24000);
  CHECK(all_samples(outs[0]) == pcm);
  CHECK(outs[0]->finished.load());
  CHECK(first.load() == 1);
  CHECK(r.offline->renders.load() == 0);
  CHECK(r.transport->count() == 1);
}

TEST_CASE("tts: a short answer below the prebuffer is still played") {
  Rig r;
  const auto pcm = ramp(300);  // 12 ms
  r.tp->script = [&](const HttpRequest&) { return ok_stream(pcm, {101}); };
  r.voice->say("Hi.");
  CHECK(all_samples(r.outs.list().at(0)) == pcm);
}

TEST_CASE("tts: 401 / quota fall back to the offline voice and pause ElevenLabs for 60 minutes") {
  Rig r;
  Scenario s;
  s.status = 401;
  s.body = R"({"detail":{"status":"invalid_api_key","message":"nope"}})";
  r.tp->script = [&](const HttpRequest&) { return s; };
  r.voice->say("One.");
  CHECK(r.offline->renders.load() == 1);
  CHECK(r.transport->count() == 1);
  CHECK(r.voice->elevenlabs_paused());
  auto outs = r.outs.list();
  REQUIRE(outs.size() == 2);  // the ElevenLabs player (never written) and the offline one
  CHECK(outs.back()->rate == 22050);
  CHECK(all_samples(outs.back()).size() == 4410);
  r.voice->say("Two.");  // breaker open: no request at all
  CHECK(r.transport->count() == 1);
  CHECK(r.offline->renders.load() == 2);
  r.clock = r.clock.load() + 59 * 60;
  CHECK(r.voice->elevenlabs_paused());
  r.clock = r.clock.load() + 2 * 60;
  CHECK_FALSE(r.voice->elevenlabs_paused());
  r.voice->say("Three.");
  CHECK(r.transport->count() == 2);
}

TEST_CASE("tts: 402 with a quota body pauses for 60 minutes, 400/404/422 for 10, 429 not at all") {
  struct Case {
    int status;
    const char* body;
    double minutes;  // 0 = not paused
  } cases[] = {
      {402, "", 60}, {429, R"({"detail":{"status":"quota_exceeded"}})", 60}, {400, "", 10}, {404, "", 10}, {422, "", 10},
      {429, "", 0},  {500, "", 0},  {503, "", 0},
  };
  for (const auto& c : cases) {
    CAPTURE(c.status);
    Rig r;
    Scenario s;
    s.status = c.status;
    s.body = c.body;
    r.tp->script = [&](const HttpRequest&) { return s; };
    r.voice->say("x");
    CHECK(r.offline->renders.load() == 1);
    if (c.minutes == 0) {
      CHECK_FALSE(r.voice->elevenlabs_paused());
    } else {
      CHECK(r.voice->elevenlabs_paused());
      r.clock = r.clock.load() + c.minutes * 60 - 1;
      CHECK(r.voice->elevenlabs_paused());
      r.clock = r.clock.load() + 2;
      CHECK_FALSE(r.voice->elevenlabs_paused());
    }
  }
}

TEST_CASE("tts: network failure and timeout fall back for that utterance only") {
  for (NetError e : {NetError::Network, NetError::Timeout}) {
    Rig r;
    Scenario s;
    s.error = e;
    r.tp->script = [&](const HttpRequest&) { return s; };
    r.voice->say("First.");
    CHECK(r.offline->renders.load() == 1);
    CHECK_FALSE(r.voice->elevenlabs_paused());
    s = ok_stream(ramp(2400));
    r.voice->say("Second.");
    CHECK(r.transport->count() == 2);
    CHECK(r.offline->renders.load() == 1);  // the second one came from ElevenLabs
  }
}

TEST_CASE("tts: a failure after audio has started does not replay the sentence") {
  Rig r;
  Scenario s = ok_stream(ramp(12000), {4096});  // 0.5 s: past the 120 ms prebuffer
  s.error = NetError::Network;
  r.tp->script = [&](const HttpRequest&) { return s; };
  r.voice->say("Long sentence.");
  CHECK(r.offline->renders.load() == 0);
  CHECK(r.offline->directs.load() == 0);
  auto outs = r.outs.list();
  REQUIRE(outs.size() == 1);
  CHECK(outs[0]->aborted.load());
  CHECK(all_samples(outs[0]).size() > 0);
  CHECK_FALSE(r.voice->elevenlabs_paused());
}

TEST_CASE("tts: a failure before any audio reached the player falls back to the offline voice") {
  Rig r;
  Scenario s = ok_stream(ramp(500), {1000});  // 20 ms: below the prebuffer, never written
  s.error = NetError::Network;
  r.tp->script = [&](const HttpRequest&) { return s; };
  r.voice->say("Short.");
  CHECK(r.offline->renders.load() == 1);
  CHECK(all_samples(r.outs.list().at(0)).empty());
}

TEST_CASE("tts: no API key means the offline voice and no request") {
  Rig r("");
  r.voice->say("Offline only.");
  CHECK(r.transport->count() == 0);
  CHECK(r.offline->renders.load() == 1);
  CHECK(r.voice->prepare("x") == nullptr);
  CHECK(r.voice->prepare_stock() == 0);
}

TEST_CASE("tts: offline render failure uses the direct path; an unopenable device is logged, not thrown") {
  Rig r("");
  r.offline->can_render = false;
  r.voice->say("Direct.");
  CHECK(r.offline->directs.load() == 1);
  Rig r2("");
  r2.outs.fail_open = true;
  CHECK_NOTHROW(r2.voice->say("No device."));
}

TEST_CASE("tts: stop() cuts a streaming sentence immediately") {
  Rig r;
  r.outs.write_delay_ms = 20;  // the "device" is slow: 20 ms per write
  r.tp->script = [&](const HttpRequest&) { return ok_stream(ramp(240000), {4096}); };  // 10 s of audio
  auto t0 = std::chrono::steady_clock::now();
  std::thread stopper([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    r.voice->stop();
  });
  r.voice->say("A very long sentence.");
  stopper.join();
  CHECK(ms_since(t0) < 1500);
  auto outs = r.outs.list();
  REQUIRE(outs.size() == 1);
  CHECK(outs[0]->aborted.load());
  CHECK(all_samples(outs[0]).size() < 120000);
  CHECK(r.offline->renders.load() == 0);  // a stopped sentence is not re-spoken
}

TEST_CASE("tts: stop() interrupts a stalled stream without waiting for the read timeout") {
  Rig r;
  Scenario s = ok_stream(ramp(5000), {4096});
  s.stall = true;
  r.tp->script = [&](const HttpRequest&) { return s; };
  auto t0 = std::chrono::steady_clock::now();
  std::thread stopper([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    r.voice->stop();
  });
  r.voice->say("Stalls.");
  stopper.join();
  CHECK(ms_since(t0) < 1500);
  CHECK(r.offline->renders.load() == 0);
}

TEST_CASE("tts: prepare() prefetches, caps at two concurrent fetches, and say() plays the prefetched audio") {
  Rig r;
  std::atomic<bool> release{false};
  r.tp->script = [&](const HttpRequest& req) {
    while (!release.load() && !(req.cancel && req.cancel->cancelled())) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return ok_stream(ramp(6000), {1500});
  };
  auto a = r.voice->prepare("First sentence.");
  auto b = r.voice->prepare("Second sentence.");
  auto c = r.voice->prepare("Third sentence.");
  CHECK(a != nullptr);
  CHECK(b != nullptr);
  CHECK(c == nullptr);  // two fetches already running
  release = true;
  r.voice->say("First sentence.", a);
  r.voice->say("Second sentence.", b);
  CHECK(r.transport->count() == 2);  // the prefetches were used, not re-requested
  CHECK(all_samples(r.outs.list().at(0)) == ramp(6000));
  CHECK(r.transport->max_concurrent.load() <= 2);
  CHECK(r.voice->prepare("Fourth.") != nullptr);  // slots free again
}

TEST_CASE("tts: a prefetch made before stop() is discarded and fetched again") {
  Rig r;
  r.tp->script = [&](const HttpRequest&) { return ok_stream(ramp(3000), {1000}); };
  auto p = r.voice->prepare("Old.");
  REQUIRE(p != nullptr);
  // The prefetch runs on its own thread: wait until its request has really gone out, otherwise stop() and say() can win the
  // race and the count is 1 for a moment (the old flaky failure under load).  The voice itself is correct either way.
  for (int i = 0; i < 2000 && r.transport->count() < 1; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  REQUIRE(r.transport->count() == 1);
  r.voice->stop();
  r.voice->say("Old.", p);
  CHECK(r.transport->count() == 2);
  CHECK(all_samples(r.outs.list().back()) == ramp(3000));
}

TEST_CASE("tts: prepare() returns nothing while ElevenLabs is paused") {
  Rig r;
  Scenario s;
  s.status = 401;
  r.tp->script = [&](const HttpRequest&) { return s; };
  r.voice->say("x");
  CHECK(r.voice->prepare("y") == nullptr);
}

TEST_CASE("tts: first-audio callback fires once per utterance, also for the offline voice") {
  Rig r("");
  std::atomic<int> n{0};
  r.voice->set_on_first_audio([&] { ++n; });
  r.voice->say("a");
  r.voice->say("b");
  CHECK(n.load() == 2);
}

TEST_CASE("tts: chimes: unknown kind throws, known kinds play at 24 kHz") {
  Rig r("");
  CHECK_THROWS_AS(r.voice->chime("nope"), std::invalid_argument);
  for (const char* k : {"wake", "done", "error", "confirm", "ack"}) {
    r.voice->chime(k);
    CHECK(r.outs.list().back()->rate == 24000);
    CHECK(all_samples(r.outs.list().back()).size() > 1000);
  }
}

// ------------------------------------------------------------------------------------------- stock phrases

TEST_CASE("tts: stock phrases are cached under the Python key, reloaded without a request, and nothing else is cached") {
  maxtest::TempDir td;
  max::tts::TtsSettings s = max::tts::TtsSettings::from_config(max::config_defaults());
  s.cache_dir = td.path;
  const auto expected_texts = s.stock_texts;
  CHECK(expected_texts.size() == 20);  // 5 ack + 4 progress + 4 closing + 6 confirmations + Okay.
  {
    Rig r("KEY", s);
    r.tp->script = [&](const HttpRequest& req) {
      const auto text = max::Json::parse(req.body)["text"].get<std::string>();
      return ok_stream(ramp(500 + text.size() * 10), {777});
    };
    CHECK(r.voice->prepare_stock() == 20);
    CHECK(r.transport->count() == 20);
    for (const auto& t : expected_texts) CHECK(fs::exists(td.path / fs::path(max::widen(max::tts::stock_file_name(s, t)))));
    r.voice->say("Yeah?");  // from the cache: no request
    CHECK(r.transport->count() == 20);
    CHECK(all_samples(r.outs.list().back()) == ramp(500 + 5 * 10));
    r.voice->say("What the owner said, or a model reply.");  // not a stock phrase: requested, never stored
    CHECK(r.transport->count() == 21);
    size_t files = 0;
    for (auto& e : fs::directory_iterator(td.path)) files += e.path().extension() == ".pcm";
    CHECK(files == 20);
  }
  {
    Rig r("KEY", s);  // new session: everything comes from disk
    CHECK(r.voice->prepare_stock() == 20);
    CHECK(r.transport->count() == 0);
  }
  {
    // another voice: the old files are dropped
    max::tts::TtsSettings other = s;
    other.voice_id = "another-voice";
    Rig r("KEY", other);
    r.tp->script = [&](const HttpRequest&) { return ok_stream(ramp(400), {400}); };
    CHECK(r.voice->prepare_stock() == 20);
    size_t files = 0;
    for (auto& e : fs::directory_iterator(td.path)) {
      ++files;
      CHECK(e.path().filename().string().starts_with(max::tts::stock_prefix(other) + "_"));
    }
    CHECK(files == 20);
  }
}

TEST_CASE("tts: a failed stock synthesis is skipped, not fatal") {
  maxtest::TempDir td;
  max::tts::TtsSettings s = max::tts::TtsSettings::from_config(max::config_defaults());
  s.cache_dir = td.path;
  Rig r("KEY", s);
  r.tp->script = [&](const HttpRequest&) {
    Scenario sc;
    sc.status = 500;
    return sc;
  };
  CHECK(r.voice->prepare_stock() == 0);
  CHECK(r.transport->count() == 20);
}

TEST_CASE("tts: a cache directory written by the Python Voice is read as is") {
  const fs::path fixture = maxtest::source_dir() / "tests" / "tts" / "fixtures";
  const auto meta = maxtest::load_json(fixture / "py_cache.json");
  maxtest::TempDir td;
  for (auto& f : meta["files"]) fs::copy_file(fixture / "py_cache" / f.get<std::string>(), td.path / f.get<std::string>());
  max::tts::TtsSettings s = max::tts::TtsSettings::from_config(max::config_defaults());
  s.cache_dir = td.path;
  // the phrases the Python version cached (Max has since added confirmations such as "Done."; those are not in the fixture)
  s.stock_texts.clear();
  for (auto& [text, name] : meta["by_text"].items()) s.stock_texts.push_back(text);
  Rig r("KEY", s);
  CHECK(r.voice->prepare_stock() == meta["count"].get<int>());
  CHECK(r.transport->count() == 0);
  for (auto& [text, name] : meta["by_text"].items()) {
    CHECK(max::tts::stock_file_name(s, text) == name.get<std::string>());
    const auto bytes = maxtest::read_file(fixture / "py_cache" / name.get<std::string>());
    r.voice->say(text);
    auto got = all_samples(r.outs.list().back());
    REQUIRE(got.size() * 2 == bytes.size());
    CHECK(std::memcmp(got.data(), bytes.data(), bytes.size()) == 0);
  }
  CHECK(r.transport->count() == 0);
}

// ------------------------------------------------------------------------------------------- logging

TEST_CASE("tts: the API key and the spoken text never reach the log") {
  maxtest::TempDir td;
  const fs::path logfile = td.path / "max.log";
  max::LogOptions lo;
  lo.file = logfile;
  lo.level = max::LogLevel::Debug;
  max::log_configure(lo);
  {
    Rig r("sk_SECRETKEY1234567890abcdef");
    Scenario s;
    s.status = 400;
    s.body = R"({"detail":{"status":"invalid_uid","message":"bad voice"}})";
    r.tp->script = [&](const HttpRequest&) { return s; };
    r.voice->say("Purple elephants discuss the confidential merger.");
    s = ok_stream(ramp(12000), {4096});
    s.error = NetError::Network;
    r.clock = r.clock.load() + 3600;
    r.voice->say("Another private sentence about the merger.");
  }
  max::log_close();
  std::ifstream in(logfile, std::ios::binary);
  const std::string log((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK(log.find("tts") != std::string::npos);
  CHECK(log.find("400 request rejected (invalid_uid: bad voice)") != std::string::npos);
  CHECK(log.find("SECRETKEY") == std::string::npos);
  CHECK(log.find("elephants") == std::string::npos);
  CHECK(log.find("merger") == std::string::npos);
}
