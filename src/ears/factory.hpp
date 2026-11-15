// maxears: build the real Ears (Silero VAD + Moonshine through maxaudio) from the config.
#pragma once
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include "ears/ears.hpp"

namespace max::ears {

/// Folder holding the sherpa-onnx-moonshine-* models: [stt] download_root, else "<config folder>\models".
std::filesystem::path models_dir(const Json& cfg);
/// Silero VAD model: [wake] vad_model, else silero_vad*.onnx in the models folder, else the Python Max's copy.
std::filesystem::path vad_model_path(const Json& cfg);

/// The acoustic keyword spotter folder: [wake] kws_model (relative paths against the config folder), else the newest sherpa-onnx-kws-* under models_dir().
std::optional<std::filesystem::path> kws_model_path(const Json& cfg);

/// `source` replaces the real microphone (WAV-fed fake for tests / verification); null = WASAPI.
/// Loads the models now unless [stt] preload = false.  Throws std::exception (audio::VadError / SttError) on failure.
std::shared_ptr<Ears> make_ears(const Json& cfg, std::unique_ptr<IFrameSource> source = {});

}  // namespace max::ears
