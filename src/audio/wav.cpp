#include "audio/wav.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>

namespace max::audio {

namespace {
uint32_t u32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}
uint16_t u16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
}  // namespace

WavData read_wav(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw WavError("cannot open " + path.string());
  std::vector<uint8_t> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (raw.size() < 12 || std::memcmp(raw.data(), "RIFF", 4) != 0 || std::memcmp(raw.data() + 8, "WAVE", 4) != 0)
    throw WavError("not a RIFF/WAVE file");
  uint16_t fmt_tag = 0, channels = 0, bits = 0;
  uint32_t rate = 0;
  const uint8_t* data = nullptr;
  size_t data_len = 0;
  size_t pos = 12;
  while (pos + 8 <= raw.size()) {
    const uint8_t* ck = raw.data() + pos;
    size_t len = u32(ck + 4);
    const uint8_t* body = ck + 8;
    size_t avail = raw.size() - (pos + 8);
    if (len > avail) len = avail;  // truncated / streaming header: use what is there
    if (std::memcmp(ck, "fmt ", 4) == 0 && len >= 16) {
      fmt_tag = u16(body);
      channels = u16(body + 2);
      rate = u32(body + 4);
      bits = u16(body + 14);
      if (fmt_tag == 0xFFFE && len >= 26) fmt_tag = u16(body + 24);  // WAVE_FORMAT_EXTENSIBLE sub-format
    } else if (std::memcmp(ck, "data", 4) == 0) {
      data = body;
      data_len = len;
      break;
    }
    pos += 8 + len + (len & 1);
  }
  if (!data || channels == 0 || rate == 0) throw WavError("WAV has no usable fmt/data chunk");
  const size_t bytes = bits / 8;
  if (!((fmt_tag == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32)) || (fmt_tag == 3 && bits == 32)))
    throw WavError("unsupported WAV sample format");
  const size_t frames = data_len / (bytes * channels);
  WavData w;
  w.sample_rate = static_cast<int>(rate);
  w.mono.resize(frames);
  for (size_t f = 0; f < frames; ++f) {
    double acc = 0;
    for (uint16_t c = 0; c < channels; ++c) {
      const uint8_t* s = data + (f * channels + c) * bytes;
      double v = 0;
      if (fmt_tag == 3) {
        float x;
        std::memcpy(&x, s, 4);
        v = x;
      } else if (bits == 8) {
        v = (static_cast<int>(s[0]) - 128) / 128.0;
      } else if (bits == 16) {
        v = static_cast<int16_t>(u16(s)) / 32768.0;
      } else if (bits == 24) {
        int32_t x = static_cast<int32_t>((static_cast<uint32_t>(s[0]) << 8) | (static_cast<uint32_t>(s[1]) << 16) |
                                         (static_cast<uint32_t>(s[2]) << 24));
        v = x / 2147483648.0;
      } else {
        v = static_cast<int32_t>(u32(s)) / 2147483648.0;
      }
      acc += v;
    }
    w.mono[f] = static_cast<float>(acc / channels);
  }
  return w;
}

void write_wav16(const std::filesystem::path& path, const std::vector<float>& mono, int sample_rate) {
  std::vector<uint8_t> out;
  auto put32 = [&](uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
  };
  auto put16 = [&](uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>(v >> 8));
  };
  auto tag = [&](const char* t) { out.insert(out.end(), t, t + 4); };
  const uint32_t data_bytes = static_cast<uint32_t>(mono.size() * 2);
  tag("RIFF");
  put32(36 + data_bytes);
  tag("WAVE");
  tag("fmt ");
  put32(16);
  put16(1);
  put16(1);
  put32(static_cast<uint32_t>(sample_rate));
  put32(static_cast<uint32_t>(sample_rate) * 2);
  put16(2);
  put16(16);
  tag("data");
  put32(data_bytes);
  for (float s : mono) {
    float c = std::clamp(s, -1.0f, 1.0f);
    put16(static_cast<uint16_t>(static_cast<int16_t>(std::lround(c * 32767.0f))));
  }
  std::ofstream f(path, std::ios::binary);
  f.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
}

}  // namespace max::audio
