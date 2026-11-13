// maxtts: the offline Windows voice (SAPI ISpVoice), rendered to a memory stream so that the player can stop and
// tap it.  COM is initialised per call on the calling thread, so it is safe from any worker thread.
#pragma once
#include <string>

#include "tts/interfaces.hpp"

namespace max::tts {

class SapiVoice final : public IOfflineVoice {
 public:
  /// `voice` is a case-insensitive fragment of the voice description ("David"; "" = system default).
  SapiVoice(std::string voice, int rate, int volume) : voice_(std::move(voice)), rate_(rate), volume_(volume) {}
  std::optional<OfflineRender> render(std::string_view text, const std::atomic<bool>& stop) override;
  bool speak_direct(std::string_view text, const std::atomic<bool>& stop) override;

 private:
  std::string voice_;
  int rate_, volume_;
};

}  // namespace max::tts
