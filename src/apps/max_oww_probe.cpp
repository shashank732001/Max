// max_oww_probe <mel.onnx> <embedding.onnx> <wake.onnx> <clip.wav> [verifier.json]
// Prints "block model_score final_score" per 80 ms block for the clip padded with 1 s of silence each side
// (tools/wake_train/oww_reference.py --compare reads this).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <exception>

#include "audio/wav.hpp"
#include "wake/oww.hpp"

int main(int argc, char** argv) {
  if (argc < 5) { std::fprintf(stderr, "usage: max_oww_probe mel emb wake wav [verifier.json]\n"); return 2; }
  try {
    auto w = max::audio::read_wav(argv[4]);
    if (w.sample_rate != 16000) { std::fprintf(stderr, "need a 16 kHz wav\n"); return 2; }
    std::vector<int16_t> pcm(16000, 0);
    for (float f : w.mono) pcm.push_back(int16_t(std::lround(std::clamp(f * 32768.0f, -32768.0f, 32767.0f))));
    pcm.resize(pcm.size() + 16000, 0);
    max::wake::OwwDetector d(argv[1], argv[2], argv[3], argc > 5 ? argv[5] : "");
    int i = 0;
    for (size_t off = 0; off < pcm.size(); off += 512)  // odd frame size on purpose
      for (auto& b : d.feed(pcm.data() + off, std::min<size_t>(512, pcm.size() - off)))
        std::printf("%d %.6f %.6f\n", i++, b.model_score, b.score);
  } catch (const std::exception& e) { std::fprintf(stderr, "error: %s\n", e.what()); return 1; }
}
