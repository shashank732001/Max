// maxbrain: one Claude Code CLI process speaking the stream-json control protocol (the part of the Agent SDK that matters:
// transport + Query).  Messages are one JSON object per line.
//
//   C++ -> CLI   control_request{initialize | interrupt}, control_response (answers to the requests below), user
//   CLI -> C++   control_response (answers to ours), control_request{hook_callback | can_use_tool | mcp_message},
//                control_cancel_request, and the conversation: system, stream_event, assistant, user, result, ...
//
// A reader thread routes lines; every control request from the CLI is answered on its own worker thread, so a spoken
// confirmation inside the Authorizer never blocks the stream.  Everything that fails answers "deny" (fail closed).
#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "brain/authorizer.hpp"
#include "brain/process.hpp"
#include "brain/tool_hold.hpp"
#include "brain/tools.hpp"

namespace max::brain {

struct SessionOptions {
  std::filesystem::path cli;                 // claude.exe
  std::vector<std::string> args;             // complete argument list (see Brain::build_args)
  std::filesystem::path cwd;
  std::map<std::string, std::string> env_set;
  std::vector<std::string> env_remove = {"CLAUDECODE"};
  std::string mcp_server_name = "max";
  std::string pin_home;                      // home folder for the shell pin when the Authorizer has none
  double gate_timeout_s = 300.0;             // longest an Authorizer may take before the call is denied
  double initialize_timeout_s = 60.0;
  bool register_hook = true;                 // register the PreToolUse hook (always true for the real brain)
  std::shared_ptr<ToolHold> hold;            // speculative turns: tool requests wait here (null = never held)
};

enum class EventStatus { Message, Timeout, Closed };

/// "cd" into `home` first: PowerShell uses Set-Location, everything else (Bash) cd (same text as brain.py pin_command).
std::string pin_command(const std::string& tool, const std::string& command, const std::string& home);

class ClaudeSession {
 public:
  ClaudeSession(SessionOptions opts, std::shared_ptr<Authorizer> authorizer, std::shared_ptr<ToolRegistry> tools);
  ~ClaudeSession();
  ClaudeSession(const ClaudeSession&) = delete;
  ClaudeSession& operator=(const ClaudeSession&) = delete;

  /// Spawn the CLI and run the initialize handshake.  Throws CliNotFound, ConnectionLost or BrainError.
  void start();
  /// Send one user turn (verbatim: spoken text must never trigger slash commands or @file reads).
  void send_user(const std::string& text);
  /// Next conversation message (system, stream_event, assistant, result, ...).
  EventStatus next_event(nlohmann::json& out, double timeout_s);
  void discard_events();
  /// Ask the CLI to stop the running turn (fire and forget; the turn then ends with a result message).
  void interrupt();
  /// Same request, but wait for the CLI's control_response; true when it answered "success" (no model request involved).
  bool interrupt_sync(double timeout_s);
  /// Switch the model of this conversation (control request set_model; the context is kept).  True when the CLI said success.
  bool set_model(const std::string& model, double timeout_s);
  /// Close stdin, give the CLI a moment, then kill the whole process tree.  Idempotent.
  void close();

  bool alive() const { return !closed_.load(); }
  /// True while an authorization is pending (model speech is held back).
  bool gate_pending() const { return gate_pending_.load() > 0; }
  /// Block until no authorization is pending (or the session closed).
  void wait_gate_idle();
  std::string stderr_tail() const;
  ChildProcess* process() { return proc_.get(); }
  const nlohmann::json& init_response() const { return init_response_; }

 private:
  struct Pending {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
    nlohmann::json payload;
    std::string error;
  };
  struct Worker {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };

  void reader_loop();
  void stderr_loop();
  void route_line(std::string_view line);
  // Control requests keep the CLI's key order (ordered_json) up to the authorizer and back out in the response.
  void handle_control_request(const nlohmann::ordered_json& msg, const std::shared_ptr<std::atomic<bool>>& cancelled);
  nlohmann::ordered_json handle_hook_callback(const nlohmann::ordered_json& req, const std::shared_ptr<std::atomic<bool>>& cancelled);
  nlohmann::ordered_json handle_can_use_tool(const nlohmann::ordered_json& req, const std::shared_ptr<std::atomic<bool>>& cancelled);
  nlohmann::ordered_json handle_mcp_message(const nlohmann::ordered_json& req);
  nlohmann::json mcp_dispatch(const nlohmann::json& message);
  nlohmann::ordered_json held_denial(const std::string& subtype, const nlohmann::ordered_json& req);
  AuthDecision authorize_fail_closed(const std::string& name, const nlohmann::ordered_json& input,
                                     const std::shared_ptr<std::atomic<bool>>& cancelled);
  std::optional<nlohmann::ordered_json> pinned_input(const std::string& name, const nlohmann::ordered_json& original, const AuthDecision& d);
  bool write_json(const nlohmann::ordered_json& j);
  nlohmann::json send_control_request(const nlohmann::json& request, double timeout_s);
  std::string next_request_id();
  void reap_workers();
  void release_gate();

  SessionOptions opts_;
  std::shared_ptr<Authorizer> authorizer_;
  std::shared_ptr<ToolRegistry> tools_;
  std::unique_ptr<ChildProcess> proc_;
  std::thread reader_, err_reader_;
  std::mutex write_mu_;

  std::mutex pending_mu_;
  std::map<std::string, std::shared_ptr<Pending>> pending_;
  std::atomic<unsigned> request_counter_{0};

  std::mutex ev_mu_;
  std::condition_variable ev_cv_;
  std::deque<nlohmann::json> events_;

  std::mutex work_mu_;
  std::vector<Worker> workers_;
  std::map<std::string, std::shared_ptr<std::atomic<bool>>> inflight_;

  std::atomic<bool> closed_{false};
  std::atomic<bool> closing_{false};
  std::atomic<int> gate_pending_{0};
  std::mutex gate_mu_;
  std::condition_variable gate_cv_;

  mutable std::mutex err_mu_;
  std::string err_tail_;
  nlohmann::json init_response_;
  bool started_ = false;
};

}  // namespace max::brain
