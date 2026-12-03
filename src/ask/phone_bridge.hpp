// Contract between the phone web server (src/ask/phone_*) and Max's app (src/app), docs/PHONE_PLAN.md.
// The server only authenticates and moves bytes; everything that acts goes through MaxApp's normal turn and risk gate.
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace max::ask {

/// What the phone sees of one instruction.
struct PhoneTurnView {
  std::string id;
  std::string state;     // "queued" | "running" | "confirm" | "done" | "error" | "cancelled" | "unknown"
  std::string heard;     // the instruction text (typed, or what Moonshine heard)
  std::string answer;    // Max's reply text so far (final when state == "done")
  std::string error;     // one short sentence when state == "error"
  std::string confirm_id;        // set while state == "confirm"
  std::string confirm_question;  // the risk gate's question, as Max would say it
  bool has_audio = false;        // GET /api/turn/<id>/audio has Max's voice for the answer
};

/// Implemented by the app.  Every method is thread-safe and called from the server's worker threads.
class PhoneBridge {
 public:
  virtual ~PhoneBridge() = default;
  /// Queue an instruction exactly as if the owner had said it (no wake word).  Returns the turn id, or nullopt + `why` when
  /// Max is not ready (vault locked, shutting down) or a phone turn is already queued/running.
  virtual std::optional<std::string> submit(const std::string& text, const std::string& device_name, std::string& why) = 0;
  /// Current view; blocks up to `wait_ms` for a change since `since_version` (long poll).  `version` is bumped on any change.
  virtual PhoneTurnView poll(const std::string& id, uint64_t since_version, int wait_ms, uint64_t& version) = 0;
  /// The owner's answer to a pending risk-gate question for this turn.  False when there is no such question.
  virtual bool confirm(const std::string& id, const std::string& confirm_id, bool yes) = 0;
  /// Stop this turn (like saying "stop").
  virtual void cancel(const std::string& id) = 0;
  /// WAV (RIFF, PCM16) of Max's spoken answer, if voice for phone is on and synthesis worked.
  virtual std::optional<std::vector<uint8_t>> answer_audio(const std::string& id) = 0;
  /// WAV of Max's voice saying `text` (same TTS as answer_audio); nullopt when it cannot.  Used for the short "On it." replies.
  virtual std::optional<std::vector<uint8_t>> speak(const std::string& /*text*/) { return std::nullopt; }
  /// 16 kHz mono float samples -> text with the command speech model ("" = nothing heard).
  virtual std::string transcribe(const std::vector<float>& samples16k) = 0;
};

}  // namespace max::ask
