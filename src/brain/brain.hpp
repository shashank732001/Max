// maxbrain: Max's brain, a long-lived Claude Code CLI session with a risk gate on every tool call (port of brain.py).
//
// * Billing: the CLI uses the owner's logged-in subscription.  ANTHROPIC_API_KEY / ANTHROPIC_AUTH_TOKEN are blanked in
//   the child's environment and the session refuses to run if the CLI reports an API-key credential source.
// * Gate: a PreToolUse hook is the primary gate (it runs for every tool call, including ones the CLI would auto-allow);
//   can_use_tool is a second, independent path to the same Authorizer.  Permission mode stays "default" and nothing is
//   pre-approved.  Any gate error or timeout is a denial.
// * Isolation: --setting-sources= (empty) and --strict-mcp-config, so none of the owner's own Claude Code settings,
//   hooks, plugins, skills or MCP servers load.
#pragma once
#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "brain/authorizer.hpp"
#include "brain/messages.hpp"
#include "brain/session.hpp"
#include "brain/speech.hpp"
#include "brain/tools.hpp"

namespace max::brain {

struct ConfigRefused : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct BrainConfig {
  std::string model = "claude-sonnet-5-5";
  std::string cheap_model = "claude-haiku-5-5";
  std::filesystem::path cli_path;                // "" = find it (bundled copy, PATH)
  std::vector<std::filesystem::path> cli_search;  // extra folders holding claude.exe (the app adds <exe folder>\claude)
  std::filesystem::path cwd;                     // "" = the user's home folder; never Max's own folder
  std::filesystem::path max_root;                // Max's project folder (cwd may not be inside it); "" = unchecked
  double turn_timeout_s = 240.0;
  double gate_timeout_s = 300.0;
  double summarize_timeout_s = 90.0;
  double initialize_timeout_s = 60.0;
  int max_turns = 30;
  std::string effort = "low";
  std::string thinking = "disabled";
  bool require_subscription = true;
  std::vector<std::string> tools = {"Bash", "PowerShell", "Read",     "Write",     "Edit",     "MultiEdit",
                                    "NotebookEdit", "Glob", "Grep", "WebSearch", "WebFetch", "TodoWrite"};
  std::map<std::string, std::string> extra_env;  // tests only (e.g. the scripted fake CLI)
  std::string system_prompt_override;            // tests only

  /// Read the [brain] section of a config (see config.toml); missing keys keep the defaults.
  static BrainConfig from_config(const nlohmann::json& cfg);
};

/// Refuse sub-agent and screen/browser-automation tools in the configured built-in tool list (throws ConfigRefused).
std::vector<std::string> safe_tools(const std::vector<std::string>& tools);
/// The session working folder: the user's home by default; throws ConfigRefused inside Max's own folder.
std::filesystem::path resolve_cwd(const BrainConfig& cfg);
/// claude.exe: configured path (relative = under the config root), cfg.cli_search folders (the app adds <exe folder>\claude),
/// MAX_CLAUDE_CLI, PATH, ~/.local/bin.  Empty when not found.
std::filesystem::path locate_claude_cli(const BrainConfig& cfg);
std::filesystem::path user_home();

/// Milliseconds since the start of the request (-1 = did not happen); never any text.
struct TurnTiming {
  double query_sent = -1, first_event = -1, first_sentence = -1, done = -1;
};

struct TurnResult {
  int sentences = 0;        // sentences handed to the callback (includes a spoken error text)
  bool failed = false;      // the turn ended in an error (a spoken-friendly sentence was delivered)
  bool interrupted = false;
  std::string error;        // the spoken error sentence when failed
  TurnTiming timing;
};

using SentenceCallback = std::function<void(const std::string& sentence)>;

class Brain {
 public:
  Brain(BrainConfig cfg, std::shared_ptr<Authorizer> authorizer, std::shared_ptr<ToolRegistry> tools,
        std::function<std::string()> memory_context = {});
  ~Brain();
  Brain(const Brain&) = delete;
  Brain& operator=(const Brain&) = delete;

  /// Connect the session (idempotent).  Throws BrainError with a spoken-friendly text.
  void start();
  /// Send `text`; complete speakable sentences are passed to `on_sentence` as they stream in (on the calling thread).
  /// Never throws for model/CLI trouble: those become a spoken sentence and `failed`.  One turn at a time.
  TurnResult ask(const std::string& text, const SentenceCallback& on_sentence);
  /// One-shot, tool-less, terse summary with the cheap model (memory rollover; port of Brain.summarize).  A separate CLI
  /// process with --tools "" and --max-turns 1, so nothing can run; throws std::runtime_error on failure or timeout.
  std::string summarize(const std::string& text);
  /// Stop the running turn (safe from any thread); ask() then returns quickly with `interrupted`.
  void interrupt();
  /// Interrupt anything running and kill the CLI process tree.
  void close();

  std::string session_id() const;
  TurnTiming last_timing() const;
  /// The live CLI session (memory measurement, tests); null when not connected.
  std::shared_ptr<ClaudeSession> session() const;
  /// The argument list used to start the CLI (public for tests).
  std::vector<std::string> build_args(const std::optional<std::string>& resume) const;
  std::map<std::string, std::string> build_env() const;

 private:
  struct Turn;
  void connect(const std::optional<std::string>& resume);
  void run_turn(const std::string& text, Turn& turn, const SentenceCallback& cb, TurnTiming& timing);
  std::vector<std::string> handle(const nlohmann::json& msg, Turn& turn, SentenceStream& splitter);
  void handle_init(const nlohmann::json& init);
  bool speakable_and_speak(const std::string& sentence, Turn& turn, const SentenceCallback& cb, TurnTiming& timing);
  void abort_turn(const std::shared_ptr<ClaudeSession>& s);
  std::string decorate(const std::string& text);

  BrainConfig cfg_;
  std::shared_ptr<Authorizer> authorizer_;
  std::shared_ptr<ToolRegistry> tools_;
  std::function<std::string()> memory_context_;
  std::filesystem::path cli_;
  std::filesystem::path cwd_;
  std::vector<std::string> tool_list_;

  mutable std::mutex mu_;  // guards session_, session_id_, last_timing_
  std::shared_ptr<ClaudeSession> session_;
  std::string session_id_;
  TurnTiming last_timing_;
  bool broken_ = false;
  std::atomic<bool> turn_active_{false};
  std::mutex turn_mu_;  // one turn at a time
  double last_stamp_ = 0;
};

}  // namespace max::brain
