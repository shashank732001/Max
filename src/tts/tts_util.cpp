// maxtts: pure helpers: settings, error classification, cache key, stock phrases, chimes.
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cmath>
#include <numbers>
#include <set>
#include <stdexcept>

#include "core/util.hpp"
#include "tts/voice.hpp"

namespace max::tts {

namespace {

constexpr int kSupportedRates[] = {8000, 16000, 22050, 24000, 32000, 44100, 48000};

std::string lower_ascii(std::string_view s) {
  std::string o(s);
  for (char& c : o)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return o;
}

std::string trim_ws(std::string_view s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return std::string(s.substr(a, b - a));
}

/// Python's str[:n] (code points; here UTF-16 units, identical below U+10000).
std::string head_chars(const std::string& s, size_t n) {
  std::wstring w = widen(s);
  if (w.size() > n) w.resize(n);
  return narrow(w);
}

// json.dumps string (ensure_ascii=True)
std::string py_json_string(std::string_view utf8) {
  const std::wstring w = widen(utf8);
  std::string o = "\"";
  char buf[8];
  for (wchar_t c : w) {
    switch (c) {
      case L'"': o += "\\\""; break;
      case L'\\': o += "\\\\"; break;
      case L'\n': o += "\\n"; break;
      case L'\r': o += "\\r"; break;
      case L'\t': o += "\\t"; break;
      case L'\b': o += "\\b"; break;
      case L'\f': o += "\\f"; break;
      default:
        if (c < 0x20 || c > 0x7e) {
          std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
          o += buf;
        } else {
          o += static_cast<char>(c);
        }
    }
  }
  return o + "\"";
}

std::string sha1_hex(std::string_view data) {
  uint8_t out[20] = {};
  BCRYPT_ALG_HANDLE alg = nullptr;
  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0) != 0) throw std::runtime_error("sha1 unavailable");
  BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), static_cast<ULONG>(data.size()), out, 20);
  BCryptCloseAlgorithmProvider(alg, 0);
  return hex(out, 20);
}

double get_num(const Json& sec, const char* key, double dflt) {
  auto it = sec.find(key);
  return (it != sec.end() && it->is_number()) ? it->get<double>() : dflt;
}
std::string get_str(const Json& sec, const char* key, const std::string& dflt) {
  auto it = sec.find(key);
  return (it != sec.end() && it->is_string()) ? it->get<std::string>() : dflt;
}

/// Python's repr() of a JSON value (what str(detail) prints for a list or other non-string detail).
std::string py_repr(const Json& v) {
  if (v.is_null()) return "None";
  if (v.is_boolean()) return v.get<bool>() ? "True" : "False";
  if (v.is_number_integer()) return v.dump();
  if (v.is_number()) return py_float_repr(v.get<double>());
  if (v.is_string()) {
    const std::string raw = v.get<std::string>();
    const char sq = '\'', bs = '\\';
    const char q = (raw.find(sq) != std::string::npos && raw.find('"') == std::string::npos) ? '"' : sq;
    std::string o(1, q);
    for (char c : raw) {
      if (c == q || c == bs) {
        o += bs;
        o += c;
      } else if (c == 10) {
        o += "\\n";
      } else if (c == 13) {
        o += "\\r";
      } else if (c == 9) {
        o += "\\t";
      } else {
        o += c;
      }
    }
    return o + q;
  }
  std::string o;
  if (v.is_array()) {
    o = "[";
    for (size_t i = 0; i < v.size(); ++i) o += (i ? ", " : "") + py_repr(v[i]);
    return o + "]";
  }
  o = "{";
  bool first = true;
  for (auto it = v.begin(); it != v.end(); ++it) {
    o += (first ? "" : ", ") + py_repr(Json(it.key())) + ": " + py_repr(*it);
    first = false;
  }
  return o + "}";
}

std::vector<double> tone(double freq, double seconds, int rate) {
  const int n = static_cast<int>(rate * seconds);
  std::vector<double> wave(static_cast<size_t>(n)), env(static_cast<size_t>(n));
  for (int i = 0; i < n; ++i) {
    const double t = static_cast<double>(i) / rate;
    wave[static_cast<size_t>(i)] = (std::sin(2 * std::numbers::pi * freq * t) + 0.25 * std::sin(2 * std::numbers::pi * 2 * freq * t)) / 1.25;
    env[static_cast<size_t>(i)] = std::exp(-4.0 * t / seconds);
  }
  const int attack = std::max(1, static_cast<int>(0.008 * rate));
  for (int i = 0; i < std::min(attack, n); ++i) {  // np.linspace(0, 1, attack): the last element is exactly 1
    const double v = attack == 1 ? 0.0 : (i == attack - 1 ? 1.0 : static_cast<double>(i) * (1.0 / (attack - 1)));
    env[static_cast<size_t>(i)] *= v;
  }
  const int tail = std::max(1, static_cast<int>(0.01 * rate));
  for (int i = 0; i < std::min(tail, n); ++i) {
    const double v = tail == 1 ? 1.0 : (i == tail - 1 ? 0.0 : 1.0 + static_cast<double>(i) * (-1.0 / (tail - 1)));
    env[static_cast<size_t>(n - tail + i)] *= v;
  }
  std::vector<double> out(static_cast<size_t>(n));
  for (size_t i = 0; i < out.size(); ++i) out[i] = wave[i] * env[i];
  return out;
}

}  // namespace

std::optional<int> parse_pcm_rate(std::string_view fmt) {
  if (!fmt.starts_with("pcm_")) return std::nullopt;
  const std::string_view r = fmt.substr(4);
  if (r.empty() || !std::all_of(r.begin(), r.end(), [](char c) { return c >= '0' && c <= '9'; })) return std::nullopt;
  int v = 0;
  if (std::from_chars(r.data(), r.data() + r.size(), v).ec != std::errc()) return std::nullopt;
  for (int ok : kSupportedRates)
    if (ok == v) return v;
  return std::nullopt;
}

int TtsSettings::sample_rate() const { return parse_pcm_rate(output_format).value_or(24000); }

TtsSettings TtsSettings::from_config(const Json& cfg) {
  TtsSettings s;
  const Json t = section(cfg, "tts");
  const Json audio = section(cfg, "audio");
  const Json app = section(cfg, "app");
  s.base_url = get_str(t, "base_url", kDefaultBaseUrl);
  while (!s.base_url.empty() && s.base_url.back() == '/') s.base_url.pop_back();
  s.voice_id = get_str(t, "voice_id", kDefaultVoiceId);
  s.model_id = get_str(t, "model_id", kDefaultModelId);
  s.stability = get_num(t, "stability", 0.5);
  s.similarity_boost = get_num(t, "similarity_boost", 0.75);
  s.style = get_num(t, "style", 0.0);
  s.speed = get_num(t, "speed", 1.0);
  if (auto it = t.find("use_speaker_boost"); it != t.end() && it->is_boolean()) s.use_speaker_boost = it->get<bool>();
  if (auto it = t.find("optimize_streaming_latency"); it != t.end() && it->is_number())
    s.optimize_streaming_latency = static_cast<int>(it->get<double>());
  s.prebuffer_ms = get_num(t, "prebuffer_ms", 120);
  s.chime_volume = get_num(t, "chime_volume", 0.25);
  if (auto it = t.find("offline_voice"); it != t.end() && it->is_string()) s.offline_voice = it->get<std::string>();
  s.offline_rate = static_cast<int>(get_num(t, "offline_rate", 1));
  s.offline_volume = static_cast<int>(get_num(t, "offline_volume", 100));
  s.connect_timeout_s = get_num(t, "connect_timeout_s", 5.0);
  s.read_timeout_s = get_num(t, "read_timeout_s", 15.0);
  for (const Json* src : {&t, &audio}) {
    auto it = src->find("output_device");
    if (it == src->end()) continue;
    if (it->is_string()) s.output_device = it->get<std::string>();
    else if (it->is_number_integer()) s.output_device = std::to_string(it->get<long long>());
    break;
  }
  const std::string fmt = get_str(t, "output_format", kDefaultOutputFormat);
  s.output_format = parse_pcm_rate(fmt) ? fmt : std::string(kDefaultOutputFormat);
  const std::string cd = get_str(t, "cache_dir", "cache/tts");
  s.cache_dir = resolve_path(cfg, cd);
  std::vector<std::string> extra;
  for (const Json* arr : {&app["ack_phrases"], &app["progress_phrases"], &t["stock_phrases"]}) {
    if (!arr->is_array()) continue;
    for (const Json& p : *arr)
      if (p.is_string()) extra.push_back(p.get<std::string>());
  }
  s.stock_texts = stock_phrases(extra);
  return s;
}

// ---------------------------------------------------------------- errors

std::string provider_reason(std::string_view body) {
  Json j = Json::parse(body.begin(), body.end(), nullptr, false);
  if (j.is_discarded() || !j.is_object()) return "";
  auto it = j.find("detail");
  if (it == j.end() || it->is_null()) return "";
  auto as_str = [](const Json& v) { return v.is_string() ? v.get<std::string>() : v.is_null() ? std::string("None") : py_repr(v); };
  if (it->is_object()) {
    std::string out;
    for (const char* key : {"status", "message"}) {
      auto f = it->find(key);
      const std::string part = f == it->end() ? std::string() : as_str(*f);
      if (part.empty()) continue;
      if (!out.empty()) out += ": ";
      out += part;
    }
    return head_chars(out, 200);
  }
  const bool truthy = !((it->is_string() && it->get_ref<const std::string&>().empty()) || (it->is_array() && it->empty()) ||
                        (it->is_boolean() && !it->get<bool>()) || (it->is_number() && it->get<double>() == 0));
  return truthy ? head_chars(as_str(*it), 200) : "";
}

std::string classify_http_error(int status, std::string_view body) {
  const std::string lowered = lower_ascii(body);
  const bool quota_status = status == 401 || status == 402 || status == 429;
  if (lowered.find("quota_exceeded") != std::string::npos || (lowered.find("quota") != std::string::npos && quota_status))
    return "quota exceeded";
  if (status == 401) return "401 unauthorized (bad or missing API key)";
  if (status == 429) return "429 rate limited / too many concurrent requests";
  if (status == 402) return "402 payment required (plan limit)";
  const std::string why = provider_reason(body);
  if (status == 400 || status == 404 || status == 422) {
    const std::string hint = why.empty() ? "check voice_id / model_id / output_format" : why;
    return std::to_string(status) + " request rejected (" + hint + ")";
  }
  return "HTTP " + std::to_string(status) + (why.empty() ? "" : " (" + why + ")");
}

// ---------------------------------------------------------------- phrases

const std::vector<std::string>& ack_phrases() {
  static const std::vector<std::string> v = {"Yeah?", "Mm-hm?", "What's up?", "Yes?", "I'm here."};
  return v;
}
const std::vector<std::string>& progress_phrases() {
  static const std::vector<std::string> v = {"One sec, on it.", "On it, give me a moment.", "Working on it.",
                                             "Hang on, almost there."};
  return v;
}
const std::vector<std::string>& closing_phrases() {
  static const std::vector<std::string> v = {"Anytime.", "You got it.", "Sure thing.", "No problem."};
  return v;
}

const std::vector<std::string>& confirmation_phrases() {
  // The confirmations the persona prescribes after an action, and what the local intents say: they play from the cache.
  static const std::vector<std::string> v = {"Done.", "Opened.", "Closed.", "Sent.", "Got it.", "Playing it now."};
  return v;
}

std::vector<std::string> stock_phrases(const std::vector<std::string>& extra) {
  std::vector<std::string> all;
  for (const auto* list : {&ack_phrases(), &progress_phrases(), &closing_phrases(), &confirmation_phrases()})
    all.insert(all.end(), list->begin(), list->end());
  all.emplace_back(kOkay);
  all.insert(all.end(), extra.begin(), extra.end());
  std::vector<std::string> out;
  std::set<std::string> seen;
  for (const std::string& p : all) {
    std::string t = trim_ws(p);
    if (!t.empty() && seen.insert(t).second) out.push_back(std::move(t));
  }
  return out;
}

// ---------------------------------------------------------------- cache key

std::string py_float_repr(double v) {
  if (v == 0.0) return std::signbit(v) ? "-0.0" : "0.0";
  char buf[64];
  auto res = std::to_chars(buf, buf + sizeof buf, std::fabs(v), std::chars_format::scientific);
  const std::string sci(buf, res.ptr);  // d.ddde+XX
  const size_t e = sci.find('e');
  std::string digits;
  for (size_t i = 0; i < e; ++i)
    if (sci[i] != '.') digits += sci[i];
  const int exp10 = std::stoi(sci.substr(e + 1));
  const std::string sign = v < 0 ? "-" : "";
  const int nd = static_cast<int>(digits.size());
  if (exp10 < -4 || exp10 >= 16) {
    std::string m = digits.substr(0, 1);
    if (nd > 1) m += "." + digits.substr(1);
    char eb[16];
    std::snprintf(eb, sizeof eb, "e%c%02d", exp10 < 0 ? '-' : '+', std::abs(exp10));
    return sign + m + eb;
  }
  const int decpt = exp10 + 1;
  if (decpt <= 0) return sign + "0." + std::string(static_cast<size_t>(-decpt), '0') + digits;
  if (decpt >= nd) return sign + digits + std::string(static_cast<size_t>(decpt - nd), '0') + ".0";
  return sign + digits.substr(0, static_cast<size_t>(decpt)) + "." + digits.substr(static_cast<size_t>(decpt));
}

std::string stock_prefix(const TtsSettings& s) {
  // json.dumps(..., sort_keys=True): the voice settings keys in alphabetical order.
  std::string j = "[" + py_json_string(s.voice_id) + ", " + py_json_string(s.model_id) + ", " + py_json_string(s.output_format) +
                  ", {\"similarity_boost\": " + py_float_repr(s.similarity_boost) + ", \"speed\": " + py_float_repr(s.speed) +
                  ", \"stability\": " + py_float_repr(s.stability) + ", \"style\": " + py_float_repr(s.style) +
                  ", \"use_speaker_boost\": " + (s.use_speaker_boost ? "true" : "false") + "}]";
  return sha1_hex(j).substr(0, 10);
}

int clear_stock_cache(const std::filesystem::path& dir) {
  int n = 0;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(dir, ec))
    if (e.is_regular_file(ec) && e.path().extension() == ".pcm" && std::filesystem::remove(e.path(), ec)) ++n;
  return n;
}

std::string stock_file_name(const TtsSettings& s, std::string_view text) {
  return stock_prefix(s) + "_" + sha1_hex(text).substr(0, 12) + ".pcm";
}

// ---------------------------------------------------------------- chimes

std::vector<int16_t> synth_chime(std::string_view kind, double volume, int rate) {
  struct Note {
    double freq, dur;
  };
  std::vector<Note> plan;
  if (kind == "wake") plan = {{659.25, 0.09}, {880.0, 0.13}};          // E5 -> A5, rising
  else if (kind == "done") plan = {{880.0, 0.08}, {659.25, 0.14}};     // A5 -> E5, settling
  else if (kind == "error") plan = {{329.63, 0.14}, {246.94, 0.22}};   // E4 -> B3, low and soft
  else if (kind == "confirm") plan = {{523.25, 0.16}, {392.0, 0.28}};  // C5 -> G4, calm "ding-dong"
  else if (kind == "ack") plan = {{1046.5, 0.07}};                     // one very short soft tick
  else throw std::invalid_argument("unknown chime kind '" + std::string(kind) + "'; expected one of ack, confirm, done, error, wake");
  std::vector<int16_t> out;
  const double vol = std::clamp(volume, 0.0, 1.0);
  for (const Note& n : plan) {
    for (double v : tone(n.freq, n.dur, rate)) out.push_back(static_cast<int16_t>(v * vol * 32767.0));
  }
  return out;
}

}  // namespace max::tts
