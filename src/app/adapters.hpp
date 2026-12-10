// maxapp: the real implementations of the app's seams (thin adapters over maxtts, maxbrain, maxmemory) plus the text-mode
// stand-ins (keyboard instead of microphone, print instead of speech) and the single audit writer.
#pragma once
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>

#include "app/interfaces.hpp"
#include "brain/brain.hpp"
#include "tts/voice.hpp"

namespace max::app {

/// The one writer of <data>/audit.log: the gate and the memory/vault both come through here (one lock, one rotation).
/// A failed write is re-thrown so the gate fails closed for anything but ALLOW calls.
class AuditLog {
 public:
  explicit AuditLog(std::filesystem::path data_dir) : dir_(std::move(data_dir)) {}
  void operator()(const nlohmann::ordered_json& record);

 private:
  std::filesystem::path dir_;
  std::mutex mu_;
};

class VoiceAdapter final : public IVoice {
 public:
  explicit VoiceAdapter(std::shared_ptr<tts::Voice> v) : v_(std::move(v)) {}
  void say(const std::string& text, Prepared prepared) override;
  Prepared prepare(const std::string& text) override;
  void discard(const Prepared& p) override { v_->discard(std::static_pointer_cast<tts::Voice::Prefetch>(p)); }
  void stop() override { v_->stop(); }
  void chime(const std::string& kind) override { v_->chime(kind); }
  bargein::EchoReference* reference() override { return &v_->reference(); }
  void set_on_first_audio(std::function<void()> fn) override { v_->set_on_first_audio(std::move(fn)); }
  void warm_up() override { v_->warm_up(); }
  void close() override { v_->close(); }
  tts::Voice& voice() { return *v_; }

 private:
  std::shared_ptr<tts::Voice> v_;
};

class BrainAdapter final : public IBrain {
 public:
  explicit BrainAdapter(std::shared_ptr<brain::Brain> b) : b_(std::move(b)) {}
  void start() override { b_->start(); }
  brain::TurnResult ask(const std::string& text, const brain::SentenceCallback& cb) override { return b_->ask(text, cb); }
  void interrupt() override { b_->interrupt(); }
  void close() override { b_->close(); }
  void hold_tools() override { b_->hold_tools(); }
  void release_tools() override { b_->release_tools(); }
  void deny_held_tools() override { b_->deny_held_tools(); }
  int tool_requests() override { return b_->tool_requests(); }
  void set_provisional(std::function<void(const std::string&)> s, std::function<void()> c) override {
    b_->set_provisional(std::move(s), std::move(c));
  }
  brain::Brain& brain() { return *b_; }

 private:
  std::shared_ptr<brain::Brain> b_;
};

class MemoryAdapter final : public IMemory {
 public:
  explicit MemoryAdapter(Memory& m, Memory::Summarizer summarizer = {}) : m_(m), summarizer_(std::move(summarizer)) {}
  void log(const std::string& line) override { m_.log(line); }
  void rollover() override { m_.rollover(summarizer_); }
  void lock() override { m_.lock(); }
  // Safety net: when the model saved nothing this turn, keep the personal statements the owner made (see personal_facts).
  void learn(const std::string& request) override {
    if (m_.save_count() == seen_)
      for (const auto& [text, category] : personal_facts(request)) {
        try {
          m_.remember(text, category);
        } catch (const std::exception&) {
        }
      }
    seen_ = m_.save_count();
  }

 private:
  unsigned seen_ = 0;
  Memory& m_;
  Memory::Summarizer summarizer_;
};

/// Keyboard instead of microphone (--text).
class TextEars final : public IEars {
 public:
  explicit TextEars(std::istream& in = std::cin);
  std::string wait_for_wake() override;
  std::optional<std::string> listen(double timeout_s) override;
  std::optional<std::string> listen_reply(double timeout_s) override;
  std::map<std::string, double> pop_timing() override { return {}; }
  void pause() override {}
  void resume() override {}
  void close() override;
  void set_on_capture(std::function<void()>) override {}
  bool arm_barge_in(bargein::EchoReference*, std::function<void()>) override { return false; }
  bool disarm_barge_in() override { return false; }
  std::optional<std::string> listen_interrupt(double) override { return std::nullopt; }
  /// A watch ended (MaxApp::post_announcement): wait_for_wake returns "" once, like the push-to-talk hotkey does.
  void request_listen() override;
  void clear_listen_request() override;

 private:
  struct State {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::string> lines;
    bool eof = false;
    bool closed = false;
    bool listen_requested = false;
  };
  std::shared_ptr<State> st_;
};

/// Prints instead of speaking (--text).
class TextVoice final : public IVoice {
 public:
  void say(const std::string& text, Prepared) override;
  void stop() override {}
  void chime(const std::string& kind) override;
};

}  // namespace max::app
