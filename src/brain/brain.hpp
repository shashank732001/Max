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
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "brain/authorizer.hpp"
#include "brain/messages.hpp"
#include "brain/router.hpp"
#include "brain/session.hpp"
#include "brain/speech.hpp"
#include "brain/tool_hold.hpp"
#include "brain/tools.hpp"

namespace max::brain {

struct ConfigRefused : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct BrainConfig {
  std::string model = "claude-sonnet-5-5";       // the one model when auto_model = false
  bool auto_model = true;                          // pick a tier per turn (router) and let the model escalate (think_harder)
  std::string light_model = "claude-haiku-5-5";
  std::string standard_model = "claude-sonnet-5-5";
  std::string deep_model = "claude-opus-5-5";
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
  std::string effort = "medium";
  std::string thinking = "disabled";
  bool require_subscription = true;
  std::vector<std::string> tools = {"Bash", "PowerShell", "Read",     "Write",     "Edit",     "MultiEdit",
                                    "NotebookEdit", "Glob", "Grep", "WebSearch", "WebFetch", "TodoWrite"};
  std::map<std::string, std::string> extra_env;  // tests only (e.g. the scripted fake CLI)
  std::string system_prompt_override;            // tests only; also the tool-less ask session (src/ask)
  std::string disallowed_tools = "Task,Agent";   // --disallowedTools (the ask session lists every tool here as well)
  bool speak_progress = true;                    // false: text written between tool calls is not spoken ([app] speak_progress; the app default)
  bool warm_models = true;                       // auto_model: touch every tier once after connecting so the first real switch is cheap ([brain] warm_models)
  bool spec_tts = true;                          // hand not-yet-confirmed sentences to the app so their audio can be fetched early ([app] spec_tts)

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
  // Finer marks (always recorded, logged at debug level): the model switch before the request, the first streamed text,
  // the first complete sentence in the stream (before any holding), the end of the first message, and when the request began
  // (core monotonic_seconds, so the app can line these up with its own marks).
  double switch_ms = -1, first_text = -1, first_raw = -1, msg_stop = -1, started_at = -1;
};

struct TurnResult {
  int sentences = 0;        // sentences handed to the callback (includes a spoken error text)
  bool failed = false;      // the turn ended in an error (a spoken-friendly sentence was delivered)
  bool interrupted = false;
  std::string error;        // the spoken error sentence when failed
  TurnTiming timing;
  std::string model;        // the model that answered (from the CLI), or the one asked for
  std::string tier;         // "light" / "standard" / "deep"; empty when auto_model is off
  std::string tier_reason;
  int escalations = 0;      // think_harder switches during this turn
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
  /// Speculative turns (the owner may still be talking): hold_tools() makes every tool request wait before the risk gate;
  /// release_tools() lets them go on to the normal gate; deny_held_tools() answers them all "denied".  Any thread.
  void hold_tools() { hold_->hold(); }
  void release_tools() { hold_->release(); }
  void deny_held_tools() { hold_->deny(); }
  /// Tool requests the hold has let through so far (a counter; compare two readings).
  int tool_requests() const { return hold_->passed(); }
  /// Stop the running turn (safe from any thread); ask() then returns quickly with `interrupted`.
  void interrupt();
  /// Interrupt anything running and kill the CLI process tree.
  void close();
  /// close() for a turn that stopped answering (the app's watchdog): the running ask() ends with a spoken failure and does NOT reconnect
  /// and send the request again; the next ask() starts a fresh session.  Any thread.
  void kill();
  /// Called (on the brain's thread) with a sentence that is complete in the stream but not yet known to be part of the final spoken
  /// answer (speak_progress = false: a tool call may still follow in its message and then it is never spoken).  Only for fetching
  /// audio ahead of time; nothing may be played from it.  `cancel` = the held sentences were dropped (a tool call came).
  void set_provisional(std::function<void(const std::string&)> sentence, std::function<void()> cancel) {
    std::scoped_lock lk(prov_mu_);
    prov_sentence_ = std::move(sentence);
    prov_cancel_ = std::move(cancel);
  }

  std::string session_id() const;
  TurnTiming last_timing() const;
  /// The live CLI session (memory measurement, tests); null when not connected.
  std::shared_ptr<ClaudeSession> session() const;
  /// The argument list used to start the CLI (public for tests).
  std::vector<std::string> build_args(const std::optional<std::string>& resume) const;
  std::map<std::string, std::string> build_env() const;
  /// The model the live session is on ("" = unknown / not connected).
  std::string current_model() const;
  /// The model for a tier (auto_model) and the model of the first connection.
  std::string model_for(Tier t) const;
  /// Called with a one-line summary after every turn (the --timing report); any thread.
  void set_turn_report(std::function<void(const std::string&)> f) { turn_report_ = std::move(f); }
  /// think_harder: switch the running turn to a stronger tier (public for tests).
  ToolResult escalate(const std::string& level);

 private:
  struct Turn;
  void connect(const std::optional<std::string>& resume);
  void run_turn(const std::string& text, const std::string& want_model, Turn& turn, const SentenceCallback& cb, TurnTiming& timing);
  std::vector<std::string> handle(const nlohmann::json& msg, Turn& turn, SentenceStream& splitter);
  std::vector<std::string> handle_raw(const nlohmann::json& msg, Turn& turn, SentenceStream& splitter);
  void handle_init(const nlohmann::json& init);
  bool speakable_and_speak(const std::string& sentence, Turn& turn, const SentenceCallback& cb, TurnTiming& timing);
  void abort_turn(const std::shared_ptr<ClaudeSession>& s);
  std::string decorate(const std::string& text);
  std::string model_for_start() const;  // --model for a new CLI process

  BrainConfig cfg_;
  std::shared_ptr<Authorizer> authorizer_;
  std::shared_ptr<ToolRegistry> tools_;
  std::function<std::string()> memory_context_;
  std::filesystem::path cli_;
  std::filesystem::path cwd_;
  std::vector<std::string> tool_list_;
  std::shared_ptr<ToolHold> hold_ = std::make_shared<ToolHold>();

  mutable std::mutex mu_;  // guards session_, session_id_, last_timing_
  std::shared_ptr<ClaudeSession> session_;
  std::string session_id_;
  TurnTiming last_timing_;
  bool broken_ = false;
  std::atomic<bool> turn_active_{false};
  std::atomic<bool> killed_{false};  // kill(): the turn in flight must not be retried on a new session
  std::mutex turn_mu_;  // one turn at a time
  double last_stamp_ = 0;

  // Model switching (auto_model).  tier_mu_ guards everything below it.
  mutable std::mutex tier_mu_;
  std::string current_model_;                 // what the CLI session is on
  Tier last_tier_ = Tier::Standard;           // tier the previous turn ended on
  std::chrono::steady_clock::time_point last_turn_end_{};
  bool have_last_turn_ = false;
  Tier turn_tier_ = Tier::Standard;           // tier of the running turn (raised by think_harder)
  int turn_escalations_ = 0;
  bool turn_quick_ = false;                 // the running turn is a "quick answer": think_harder is refused
  std::atomic<bool> cue_pending_{false};      // say "One moment." after a think_harder switch
  std::string turn_model_seen_;               // model reported by the CLI for the running turn
  std::function<void(const std::string&)> turn_report_;
  std::shared_ptr<ToolRegistry> inner_tools_;
  void warm_models();                         // thread body: switch through the tiers once, end on the light one
  std::thread warm_thread_;
  std::atomic<bool> warm_abort_{false};
  std::mutex prov_mu_;
  std::function<void(const std::string&)> prov_sentence_;
  std::function<void()> prov_cancel_;
};

}  // namespace max::brain
