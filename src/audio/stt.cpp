#include "audio/stt.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <set>
#include <vector>

#include <sherpa-onnx/c-api/c-api.h>

#include "core/text.hpp"
#include "core/util.hpp"

namespace max::audio {

namespace fs = std::filesystem;

namespace {
constexpr size_t kMinSamples = 1600;  // 0.1 s: shorter clips are noise
const char* const kFiles[] = {"encoder_model.ort", "decoder_model_merged.ort", "tokens.txt"};

bool is_opener(wchar_t c) { return c == L'[' || c == L'(' || c == L'*' || c == 0x266A; }
bool is_closer(wchar_t c) { return c == L']' || c == L')' || c == L'*' || c == 0x266A; }

// _BRACKETED_RE.sub(" ", text)
std::wstring strip_brackets(std::wstring_view s) {
  std::wstring out;
  size_t i = 0;
  while (i < s.size()) {
    if (is_opener(s[i])) {
      size_t j = i + 1, count = 0;
      while (j < s.size() && count < 40 && !is_closer(s[j])) {
        ++j;
        ++count;
      }
      if (j < s.size() && is_closer(s[j])) {
        out.push_back(L' ');
        i = j + 1;
        continue;
      }
    }
    out.push_back(s[i++]);
  }
  return out;
}

std::wstring norm_phrase(std::wstring_view s) {
  std::wstring t;
  for (wchar_t c : s) {
    c = text::lower(c);
    if (c == 0x2019) c = L'\'';
    t.push_back((text::is_word_char(c) || text::is_space_char(c) || c == L'\'') ? c : L' ');
  }
  return text::collapse_ws(t);
}

bool is_repetition_loop(std::wstring_view text) {
  std::wstring n = norm_phrase(text);
  std::vector<std::wstring> words;
  size_t i = 0;
  while (i < n.size()) {
    size_t j = n.find(L' ', i);
    if (j == std::wstring::npos) j = n.size();
    if (j > i) words.push_back(n.substr(i, j - i));
    i = j + 1;
  }
  return words.size() >= 4 && std::set<std::wstring>(words.begin(), words.end()).size() == 1;
}
}  // namespace

std::optional<fs::path> find_moonshine_dir(const fs::path& models_dir, std::string_view size) {
  std::error_code ec;
  if (!fs::is_directory(models_dir, ec)) return std::nullopt;
  const std::wstring prefix = L"sherpa-onnx-moonshine-" + widen(size) + L"-en";
  std::vector<fs::path> cands;
  for (const auto& e : fs::directory_iterator(models_dir, ec)) {
    if (e.is_directory(ec) && e.path().filename().wstring().rfind(prefix, 0) == 0) cands.push_back(e.path());
  }
  std::sort(cands.begin(), cands.end(), std::greater<>());
  for (const auto& c : cands) {
    bool all = true;
    for (const char* f : kFiles) all = all && fs::is_regular_file(c / f, ec);
    if (all) return c;
  }
  return std::nullopt;
}

std::string clean_moonshine_text(std::string_view text) {
  std::wstring t = text::collapse_ws(strip_brackets(widen(text)));
  if (t.empty() || is_repetition_loop(t)) return {};
  return narrow(t);
}

std::string fix_known_mishearings(std::string_view text) {
  static const std::pair<const char*, const char*> kWords[] = {
      {"getthub", "GitHub"}, {"getthup", "GitHub"}, {"spatifi", "Spotify"}, {"spatifia", "Spotify"}, {"patifi", "Spotify"}, {"spotifi", "Spotify"}, {"spotifye", "Spotify"}};
  std::string out;
  size_t i = 0;
  while (i < text.size()) {
    if (!std::isalnum(static_cast<unsigned char>(text[i]))) {
      out.push_back(text[i++]);
      continue;
    }
    size_t j = i;
    while (j < text.size() && std::isalnum(static_cast<unsigned char>(text[j]))) ++j;
    std::string word(text.substr(i, j - i)), low = word;
    std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const char* fix = nullptr;
    for (const auto& [from, to] : kWords)
      if (low == from) fix = to;
    // "getup.com" is how "github.com" sounds; "get up" alone is a normal phrase.
    if (!fix && low == "getup" && text.substr(j, 4) == ".com") fix = "github";
    out += fix ? fix : word.c_str();
    i = j;
  }
  return out;
}

struct MoonshineTranscriber::Impl {
  const SherpaOnnxOfflineRecognizer* rec = nullptr;
  ~Impl() {
    if (rec) SherpaOnnxDestroyOfflineRecognizer(rec);
  }
};

MoonshineTranscriber::MoonshineTranscriber(const fs::path& models_dir, std::string_view size, int num_threads)
    : impl_(std::make_unique<Impl>()) {
  auto folder = find_moonshine_dir(models_dir, size);
  if (!folder) throw SttError("moonshine " + std::string(size) + " model files not found under " + narrow(models_dir.wstring()));
  dir_ = *folder;
  const std::string encoder = narrow((dir_ / L"encoder_model.ort").wstring());
  const std::string decoder = narrow((dir_ / L"decoder_model_merged.ort").wstring());
  const std::string tokens = narrow((dir_ / L"tokens.txt").wstring());

  SherpaOnnxOfflineRecognizerConfig cfg;
  std::memset(&cfg, 0, sizeof(cfg));
  cfg.feat_config.sample_rate = 16000;
  cfg.feat_config.feature_dim = 80;
  cfg.model_config.moonshine.encoder = encoder.c_str();
  cfg.model_config.moonshine.merged_decoder = decoder.c_str();
  cfg.model_config.tokens = tokens.c_str();
  cfg.model_config.num_threads = num_threads;
  cfg.model_config.provider = "cpu";
  cfg.model_config.debug = 0;
  cfg.decoding_method = "greedy_search";
  cfg.max_active_paths = 4;
  impl_->rec = SherpaOnnxCreateOfflineRecognizer(&cfg);
  if (!impl_->rec) throw SttError("moonshine " + std::string(size) + " would not load");
}

MoonshineTranscriber::~MoonshineTranscriber() = default;

std::string MoonshineTranscriber::transcribe(const float* samples, size_t n) {
  if (n < kMinSamples) return {};
  std::lock_guard lk(mu_);
  const SherpaOnnxOfflineStream* stream = SherpaOnnxCreateOfflineStream(impl_->rec);
  if (!stream) throw SttError("cannot create a recognizer stream");
  SherpaOnnxAcceptWaveformOffline(stream, 16000, samples, static_cast<int32_t>(n));
  SherpaOnnxDecodeOfflineStream(impl_->rec, stream);
  const SherpaOnnxOfflineRecognizerResult* r = SherpaOnnxGetOfflineStreamResult(stream);
  std::string text = (r && r->text) ? r->text : "";
  if (r) SherpaOnnxDestroyOfflineRecognizerResult(r);
  SherpaOnnxDestroyOfflineStream(stream);
  return fix_known_mishearings(clean_moonshine_text(text));
}

}  // namespace max::audio
