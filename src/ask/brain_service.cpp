#include "ask/brain_service.hpp"

#include <algorithm>
#include <filesystem>

#include "brain/authorizer.hpp"
#include "brain/messages.hpp"
#include "brain/tools.hpp"
#include "core/log.hpp"

namespace max::ask {

namespace {
constexpr int kQuestionsPerSession = 10;  // a short context only: then a fresh session
}

std::string ask_disallowed_tools() {
  return "Task,Agent,Bash,PowerShell,Read,Write,Edit,MultiEdit,NotebookEdit,Glob,Grep,WebSearch,WebFetch,TodoWrite,"
         "mcp__max";
}

brain::BrainConfig make_ask_brain_config(const brain::BrainConfig& base, double timeout_s) {
  brain::BrainConfig c = base;
  c.auto_model = false;                         // the ask session stays on [brain] model: no router, no think_harder
  c.tools.clear();                              // --tools "": no built-in tools
  c.disallowed_tools = ask_disallowed_tools();  // and none even if one were requested
  c.system_prompt_override = kAskSystemPrompt;  // no persona, no memory context
  c.require_subscription = true;
  c.max_turns = 3;
  c.turn_timeout_s = timeout_s;
  c.initialize_timeout_s = std::min(base.initialize_timeout_s, 30.0);
  c.gate_timeout_s = 5.0;
  c.extra_env.clear();
  std::error_code ec;
  c.cwd = std::filesystem::temp_directory_path(ec) / L"max-ask-session";  // empty folder: no project files, never Max's own
  std::filesystem::create_directories(c.cwd, ec);
  return c;
}

BrainAskService::BrainAskService(brain::BrainConfig base, double timeout_s) : cfg_(make_ask_brain_config(base, timeout_s)), timeout_s_(timeout_s) {}

BrainAskService::~BrainAskService() { drop_brain(); }

void BrainAskService::drop_brain() {
  std::shared_ptr<brain::Brain> b;
  {
    std::lock_guard lk(mu_);
    b.swap(brain_);
    asked_ = 0;
  }
  if (b) b->close();
}

void BrainAskService::cancel() {
  cancelled_ = true;
  std::shared_ptr<brain::Brain> b;
  {
    std::lock_guard lk(mu_);
    b = brain_;
  }
  if (b) b->close();
}

AskResult BrainAskService::ask(const std::string& question) {
  AskResult out;
  if (cancelled_) return out;
  std::shared_ptr<brain::Brain> b;
  {
    std::lock_guard lk(mu_);
    if (brain_ && asked_ >= kQuestionsPerSession) {
      std::shared_ptr<brain::Brain> old;
      old.swap(brain_);
      asked_ = 0;
      old->close();
    }
    if (!brain_) {
      try {
        // Only DenyAll and an empty tool registry: whatever the model asks for is refused, and nothing exists to call.
        brain_ = std::make_shared<brain::Brain>(cfg_, std::make_shared<brain::DenyAll>(), std::make_shared<brain::SimpleToolRegistry>());
      } catch (const std::exception&) {
        log_warn("ask", "the ask brain could not be created (configuration)");
        return out;
      }
    }
    ++asked_;
    b = brain_;
  }
  std::string answer;
  const brain::TurnResult r = b->ask("Triton asks: " + question, [&](const std::string& sentence) {
    if (!answer.empty()) answer += ' ';
    answer += sentence;
  });
  if (r.failed || r.interrupted || answer.empty()) {
    out.status = (r.failed && r.error == brain::kMsgTimeout) ? AskResult::Status::Timeout : AskResult::Status::NotReady;
    log_warn("ask", "no answer ({})", out.status == AskResult::Status::Timeout ? "timeout" : "brain failed; the session restarts next time");
    drop_brain();  // restart the session on the next question
    return out;
  }
  out.status = AskResult::Status::Ok;
  out.answer = std::move(answer);
  return out;
}

}  // namespace max::ask
