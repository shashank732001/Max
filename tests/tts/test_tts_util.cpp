// maxtts pure logic against fixtures made by the Python Max: error text, cache keys, chimes, phrases.
#include <doctest/doctest.h>

#include <cstring>
#include <set>

#include "testutil.hpp"
#include "tts/voice.hpp"

using namespace max::tts;
namespace fs = std::filesystem;

namespace {
fs::path fixtures() { return maxtest::source_dir() / "tests" / "tts" / "fixtures"; }
}  // namespace

TEST_CASE("tts: error classification matches tts.py on 171 status/body pairs") {
  const auto cases = maxtest::load_json(fixtures() / "errors.json");
  REQUIRE(cases.size() >= 150);
  int n = 0;
  for (const auto& c : cases) {
    const std::string body = c["body"].get<std::string>();
    // The caller passes at most the first 500 characters, like Python's resp.text[:500].
    CHECK_MESSAGE(classify_http_error(c["status"].get<int>(), body.substr(0, 500)) == c["reason"].get<std::string>(),
                  "status " << c["status"].get<int>() << " body " << body.substr(0, 60));
    ++n;
  }
  CHECK(n == static_cast<int>(cases.size()));
}

TEST_CASE("tts: ElevenLabs' own error code and message are logged, trimmed") {
  CHECK(classify_http_error(400, R"({"detail":{"status":"voice_not_found","message":"No such voice"}})") ==
        "400 request rejected (voice_not_found: No such voice)");
  CHECK(classify_http_error(422, "") == "422 request rejected (check voice_id / model_id / output_format)");
  CHECK(classify_http_error(500, R"({"detail":"boom"})") == "HTTP 500 (boom)");
  CHECK(provider_reason(R"({"detail":{"message":")" + std::string(500, 'x') + R"("}})").size() <= 200);
}

TEST_CASE("tts: Python float repr (used in the cache key)") {
  CHECK(py_float_repr(0.5) == "0.5");
  CHECK(py_float_repr(1.0) == "1.0");
  CHECK(py_float_repr(0.0) == "0.0");
  CHECK(py_float_repr(0.1 + 0.2) == "0.30000000000000004");
  CHECK(py_float_repr(1e-5) == "1e-05");
  CHECK(py_float_repr(0.0001) == "0.0001");
  CHECK(py_float_repr(1e16) == "1e+16");
  CHECK(py_float_repr(1e15) == "1000000000000000.0");
  CHECK(py_float_repr(123456.789) == "123456.789");
  CHECK(py_float_repr(0.00001234) == "1.234e-05");
  CHECK(py_float_repr(-2.5) == "-2.5");
  CHECK(py_float_repr(2.0) == "2.0");
}

TEST_CASE("tts: cache key and file names are identical to the Python version (9 voice configurations)") {
  const auto cases = maxtest::load_json(fixtures() / "cache.json");
  REQUIRE(cases.size() == 9);
  int checked = 0;
  for (const auto& c : cases) {
    max::Json cfg = max::config_defaults();
    cfg["tts"] = c["tts"];
    const TtsSettings s = TtsSettings::from_config(cfg);
    CHECK(stock_prefix(s) == c["prefix"].get<std::string>());
    for (auto& [text, name] : c["files"].items()) {
      CHECK(stock_file_name(s, text) == name.get<std::string>());
      ++checked;
    }
  }
  CHECK(checked == 9 * 7);
}

TEST_CASE("tts: stock phrases are the fixed lists of phrases.py, deduplicated") {
  const auto all = stock_phrases();
  CHECK(all.size() == 14);
  CHECK(all.front() == "Yeah?");
  CHECK(all.back() == "Okay.");
  const auto more = stock_phrases({"Yeah?", "  New one.  ", "", "Okay."});
  CHECK(more.size() == 15);
  CHECK(more.back() == "New one.");
  const auto s = TtsSettings::from_config(max::config_defaults());
  CHECK(s.stock_texts == all);
  CHECK(s.cache_dir.filename() == "tts");
}

TEST_CASE("tts: settings from config follow tts.py defaults and fall back on a bad output_format") {
  const TtsSettings d = TtsSettings::from_config(max::config_defaults());
  CHECK(d.base_url == "https://api.elevenlabs.io");
  CHECK(d.voice_id == "CwhRBWXzGAHq8TQ4Fs17");
  CHECK(d.model_id == "eleven_flash_v2_5");
  CHECK(d.output_format == "pcm_24000");
  CHECK(d.sample_rate() == 24000);
  CHECK(d.prebuffer_ms == 120);
  CHECK(d.connect_timeout_s == 5.0);
  CHECK(d.read_timeout_s == 15.0);
  CHECK(d.offline_voice == "David");
  CHECK(d.offline_rate == 1);
  CHECK(d.offline_volume == 100);
  CHECK_FALSE(d.optimize_streaming_latency.has_value());
  max::Json j = max::deep_merge(max::config_defaults(),
                                max::toml_to_json("[tts]\nbase_url = \"http://127.0.0.1:9/\"\noutput_format = \"mp3_44100_128\"\n"
                                                  "optimize_streaming_latency = 3\n[audio]\noutput_device = 2\n"));
  const TtsSettings s = TtsSettings::from_config(j);
  CHECK(s.base_url == "http://127.0.0.1:9");
  CHECK(s.output_format == "pcm_24000");
  CHECK(s.optimize_streaming_latency == 3);
  CHECK(s.output_device == "2");
  CHECK(parse_pcm_rate("pcm_16000") == 16000);
  CHECK_FALSE(parse_pcm_rate("pcm_12345").has_value());
  CHECK_FALSE(parse_pcm_rate("mp3_44100").has_value());
  CHECK_FALSE(parse_pcm_rate("pcm_").has_value());
}

TEST_CASE("tts: chimes equal the Python synthesis (all kinds, two volumes)") {
  const auto meta = maxtest::load_json(fixtures() / "chimes.json");
  const auto blob = maxtest::read_file(fixtures() / "chimes.bin");
  REQUIRE(meta.size() == 10);
  for (auto& [key, c] : meta.items()) {
    CAPTURE(key);
    const auto pcm = synth_chime(c["kind"].get<std::string>(), c["volume"].get<double>());
    REQUIRE(pcm.size() == c["count"].get<size_t>());
    const size_t off = c["offset"].get<size_t>() * 2;
    int max_diff = 0;
    for (size_t i = 0; i < pcm.size(); ++i) {
      int16_t want;
      std::memcpy(&want, blob.data() + off + i * 2, 2);
      max_diff = std::max(max_diff, std::abs(static_cast<int>(pcm[i]) - want));
    }
    CHECK(max_diff <= 1);
  }
  CHECK_THROWS_AS(synth_chime("bogus"), std::invalid_argument);
  const auto quiet = synth_chime("ack", 0.0);
  CHECK(std::all_of(quiet.begin(), quiet.end(), [](int16_t v) { return v == 0; }));
}
