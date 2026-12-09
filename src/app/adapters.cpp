#include "app/adapters.hpp"

#include <chrono>
#include <thread>

#include "core/log.hpp"
#include "vault/vault.hpp"

namespace max::app {

void AuditLog::operator()(const nlohmann::ordered_json& record) {
  try {
    std::lock_guard lk(mu_);
    append_audit(dir_, record);
  } catch (const std::exception&) {
    log_error("app", "could not write audit log");
    throw;
  }
}

void VoiceAdapter::say(const std::string& text, Prepared prepared) {
  v_->say(text, std::static_pointer_cast<tts::Voice::Prefetch>(prepared));
}

Prepared VoiceAdapter::prepare(const std::string& text) {
  std::shared_ptr<tts::Voice::Prefetch> p = v_->prepare(text);
  return std::static_pointer_cast<void>(p);
}

// ------------------------------------------------------------------------------------------ text mode

TextEars::TextEars(std::istream& in) : st_(std::make_shared<State>()) {
  // The reader blocks in getline() and cannot be interrupted; it owns only the shared state, so it may outlive this
  // object safely (at process exit it dies with the process).
  std::thread([st = st_, &in] {
    std::string line;
    while (std::getline(in, line)) {
      while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
      {
        std::lock_guard lk(st->mu);
        st->lines.push_back(line);
      }
      st->cv.notify_all();
    }
    {
      std::lock_guard lk(st->mu);
      st->eof = true;
    }
    st->cv.notify_all();
  }).detach();
}

std::string TextEars::wait_for_wake() {
  std::cout << "you> " << std::flush;
  std::unique_lock lk(st_->mu);
  st_->cv.wait(lk, [&] { return !st_->lines.empty() || st_->eof || st_->closed || st_->listen_requested; });
  if (st_->closed) throw ears::EarsClosed("closed");
  if (st_->listen_requested) {
    st_->listen_requested = false;
    return {};
  }
  if (st_->lines.empty()) throw ears::InputClosed("input closed");
  std::string line = std::move(st_->lines.front());
  st_->lines.pop_front();
  return line;
}

std::optional<std::string> TextEars::listen(double timeout_s) {
  std::cout << "you> " << std::flush;
  std::unique_lock lk(st_->mu);
  const bool got = st_->cv.wait_for(lk, std::chrono::duration<double>(std::max(timeout_s, 0.1)),
                                    [&] { return !st_->lines.empty() || st_->eof || st_->closed; });
  if (!got || st_->lines.empty()) {
    std::cout << std::endl;
    if (st_->closed) throw ears::EarsClosed("closed");
    return std::nullopt;
  }
  std::string line = std::move(st_->lines.front());
  st_->lines.pop_front();
  if (line.empty()) return std::nullopt;
  return line;
}

// A gate question is answered by a line typed AFTER it was asked.  Lines already waiting (piped input, type-ahead) are not
// answers: they are left in place, in order, for the next request.
std::optional<std::string> TextEars::listen_reply(double timeout_s) {
  std::cout << "you> " << std::flush;
  std::unique_lock lk(st_->mu);
  const size_t before = st_->lines.size();
  const bool got = st_->cv.wait_for(lk, std::chrono::duration<double>(std::max(timeout_s, 0.1)),
                                    [&] { return st_->lines.size() > before || st_->eof || st_->closed; });
  if (!got || st_->lines.size() <= before) {
    std::cout << std::endl;
    if (st_->closed) throw ears::EarsClosed("closed");
    return std::nullopt;
  }
  // the lines before `before` may have been taken by another reader in between; the new one is the last
  std::string line = std::move(st_->lines.back());
  st_->lines.pop_back();
  if (line.empty()) return std::nullopt;
  return line;
}

void TextEars::request_listen() {
  {
    std::lock_guard lk(st_->mu);
    st_->listen_requested = true;
  }
  st_->cv.notify_all();
}

void TextEars::clear_listen_request() {
  std::lock_guard lk(st_->mu);
  st_->listen_requested = false;
}

void TextEars::close() {
  {
    std::lock_guard lk(st_->mu);
    st_->closed = true;
  }
  st_->cv.notify_all();
}

void TextVoice::say(const std::string& text, Prepared) { std::cout << "max> " << text << std::endl; }

void TextVoice::chime(const std::string& kind) {
  static const std::set<std::string> kinds = {"wake", "done", "error", "confirm", "ack"};
  if (!kinds.count(kind)) throw std::invalid_argument("unknown chime kind '" + kind + "'");
}

}  // namespace max::app
