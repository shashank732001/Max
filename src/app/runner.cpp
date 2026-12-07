#include "app/runner.hpp"

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <format>
#include <thread>

#include "app/adapters.hpp"
#include "app/computer_control.hpp"
#include "app/gate_authorizer.hpp"
#include "app/phone_remote.hpp"
#include "app/reminders.hpp"
#include "app/screen_share.hpp"
#include "app/setup.hpp"
#include "app/watch.hpp"
#include "app/wiring.hpp"
#include "ask/endpoint.hpp"
#include "audio/duck.hpp"
#include "audio/media_session.hpp"
#include "brain/brain.hpp"
#include "core/log.hpp"
#include "core/wake_log.hpp"
#include "core/scrub.hpp"
#include "core/util.hpp"
#include "desktop/desktop.hpp"
#include "ears/ears.hpp"
#include "ears/factory.hpp"
#include "tts/voice.hpp"


namespace max::app {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {
double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

/// Milliseconds since this process was created.
double process_age_ms() {
  FILETIME c, e, k, u, now;
  if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return -1;
  GetSystemTimeAsFileTime(&now);
  auto v = [](FILETIME f) { return static_cast<double>((static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime); };
  return (v(now) - v(c)) / 1e4;
}

/// The folder holding the running executable (max.exe or MaxApp.exe).
fs::path exe_folder() {
  wchar_t buf[MAX_PATH * 2];
  const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
  return n ? fs::path(std::wstring(buf, n)).parent_path() : fs::path();
}

fs::path canon(const fs::path& p) {
  std::error_code ec;
  fs::path c = fs::weakly_canonical(p, ec);
  return ec ? p : c;
}

/// A background thread that waits `seconds` (or until destroyed) and then runs `fn`.
class DelayedAction {
 public:
  DelayedAction() = default;
  ~DelayedAction() { cancel(); }
  void start(double seconds, std::function<void()> fn) {
    thread_ = std::thread([this, seconds, fn = std::move(fn)] {
      std::unique_lock lk(mu_);
      if (!cv_.wait_for(lk, std::chrono::duration<double>(seconds), [&] { return cancelled_; })) {
        lk.unlock();
        fn();
      }
    });
  }
  void cancel() {
    {
      std::lock_guard lk(mu_);
      cancelled_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool cancelled_ = false;
  std::thread thread_;
};
}  // namespace

fs::path effective_data_dir(const Json& cfg, const std::optional<fs::path>& over) { return over ? *over : data_dir(cfg); }

fs::path check_security_config(const Json& cfg, const std::optional<fs::path>& over) {
  brain::BrainConfig bc = brain::BrainConfig::from_config(cfg);
  (void)brain::resolve_cwd(bc);  // throws ConfigRefused inside Max's own folder
  (void)brain::safe_tools(bc.tools);
  fs::path root = config_root(cfg);
  const fs::path dd = canon(effective_data_dir(cfg, over));
  if (over) {
    if (dd.filename() != fs::path(L"data"))
      throw ConfigError("--data-dir must name a folder called 'data': the safety system only protects <max folder>\\data.");
    root = dd.parent_path();
  } else if (dd != canon(root / L"data")) {
    throw ConfigError("memory.data_dir must be the 'data' folder inside Max's folder: the safety system only protects the vault there.");
  }
  return root;
}

void AppRunner::request_stop() {
  std::lock_guard lk(mu_);
  stop_ = true;
  if (app_) app_->request_stop();
}

PhonePairInfo AppRunner::phone_pair() {
  std::lock_guard lk(mu_);
  if (phone_) return phone_->new_pairing();
  PhonePairInfo i;
  i.message = ask::PhoneConfig::from_config(cfg_).enabled
                  ? "The phone remote could not start; the reason is in max.log."
                  : "The phone remote is off. Set enabled = true under [phone] in config.toml, then restart Max.";
  return i;
}

int AppRunner::phone_forget() {
  std::lock_guard lk(mu_);
  return phone_ ? static_cast<int>(phone_->forget_all()) : -1;
}

ask::RemoteStatus AppRunner::phone_remote_status() {
  std::lock_guard lk(mu_);
  return phone_ ? phone_->remote_status() : ask::RemoteStatus{};
}
void AppRunner::phone_remote_stop_on_pc() {
  std::lock_guard lk(mu_);
  if (phone_) phone_->remote_stop_on_pc();
}
void AppRunner::phone_remote_allow_again() {
  std::lock_guard lk(mu_);
  if (phone_) phone_->remote_allow_again();
}
bool AppRunner::phone_set_control_pin(const std::string& pin) {
  std::lock_guard lk(mu_);
  return phone_ && phone_->set_control_pin(pin);
}

void AppRunner::request_listen() {
  std::lock_guard lk(mu_);
  if (app_) app_->request_listen();
}

void AppRunner::reopen_microphone(const std::string& why) {
  std::lock_guard lk(mu_);
  if (app_) app_->reopen_microphone(why);
}

int AppRunner::run() {
  ConsolePrompts console;
  Prompts& io = opts_.prompts ? *opts_.prompts : static_cast<Prompts&>(console);
  const auto t_begin = Clock::now();
  std::atomic<double> idle_ms{-1};
  std::atomic<double> vault_ms{0}, models_ms{0};
  auto emit = [&](const std::string& state, const std::string& detail = {}) {
    if (!opts_.on_state) return;
    try {
      opts_.on_state(state, detail);
    } catch (const std::exception&) {
    }
  };
  emit("starting");

  // ---- checks that must fail before any passphrase prompt
  fs::path root, ddir;
  try {
    root = check_security_config(cfg_, opts_.data_dir);
    ddir = effective_data_dir(cfg_, opts_.data_dir);
    std::error_code ec;
    fs::create_directories(ddir, ec);
    LogOptions lo;
    const Json acfg = section(cfg_, "app");
    lo.file = opts_.data_dir ? ddir / L"max.log" : resolve_path(cfg_, acfg.value("log_file", std::string("data/max.log")));
    lo.max_bytes = static_cast<uint64_t>(acfg.value("log_max_bytes", 1000000));
    lo.backups = acfg.value("log_backups", 3);
    lo.level = parse_log_level(acfg.value("log_level", std::string("INFO")));
    log_configure(lo);
    log_info("app", "Max starting (text_mode={})", opts_.text_mode);
    {
      // The wake log (data\wake.log): only what the wake path does; [wake] log = false turns it off.
      WakeLogOptions wo;
      wo.file = ddir / L"wake.log";
      wo.enabled = !opts_.text_mode && wake_log_enabled_in(cfg_);
      wake_log_open(wo);
      wake_log("listen", "Max starting: loading the speech models, then listening for the wake word");
    }
  } catch (const brain::ConfigRefused& e) {
    io.tell(std::string("Config problem: ") + e.what());
    emit("error", std::string("Config problem: ") + e.what());
    return 2;
  } catch (const ConfigError& e) {
    io.tell(std::string("Config problem: ") + e.what());
    emit("error", std::string("Config problem: ") + e.what());
    return 2;
  } catch (const std::exception&) {
    const std::string m = "Could not open Max's data folder.";
    io.tell(m);
    emit("error", m);
    return 1;
  }

  // ---- vault
  auto audit = std::make_shared<AuditLog>(ddir);
  MemoryOptions mo;
  mo.audit = [audit](const nlohmann::ordered_json& r) { (*audit)(r); };
  std::unique_ptr<Memory> memory;
  try {
    memory = std::make_unique<Memory>(ddir, std::move(mo));
    emit("locked", memory->exists() ? "Waiting for your passphrase" : "First-time setup");
    const auto t_vault = Clock::now();
    open_vault(*memory, io, remember_options(cfg_, ddir));
    vault_ms = ms_since(t_vault);
  } catch (const StartupAbort& e) {
    if (e.code == kExitAlreadyRunning) {  // open_vault already said so
      emit("error", "Max is already running with this data folder.");
      return e.code;
    }
    io.tell("Max's memory was not unlocked, so Max did not start.");
    emit("locked", "Could not unlock Max's memory");
    return e.code;
  } catch (const VaultError& e) {
    io.tell(vault_message(e));
    emit("error", vault_message(e));
    return 1;
  } catch (const std::exception&) {
    io.tell("Could not open Max's data folder.");
    emit("error", "Could not open Max's data folder.");
    return 1;
  }
  struct LockOnExit {
    Memory& m;
    ~LockOnExit() {
      try {
        m.lock();
      } catch (const std::exception&) {
      }
    }
  } lock_on_exit{*memory};

  // ---- voice and ears
  std::optional<std::string> api_key;
  if (!opts_.text_mode) {
    try {
      api_key = memory->get_secret(kElevenSecret);
      if (api_key) register_secret(*api_key);
    } catch (const std::exception&) {
      api_key.reset();
    }
  }
  std::shared_ptr<IEars> ears;
  std::shared_ptr<IVoice> voice;
  std::shared_ptr<ears::Ears> real_ears;  // the phone remote decodes its speech with the ears' command model
  std::shared_ptr<tts::Voice> tts_voice;  // ... and makes its answer audio with Max's voice
  if (opts_.text_mode) {
    ears = std::make_shared<TextEars>();
    voice = std::make_shared<TextVoice>();
  } else {
    try {
      emit("loading_models", "Loading speech models");
      io.tell("Loading speech models...");
      const auto t_models = Clock::now();
      auto v = std::make_shared<tts::Voice>(tts::TtsSettings::from_config(cfg_), api_key);
      std::unique_ptr<ears::IFrameSource> source;
      if (!opts_.input_wavs.empty()) source = ears::make_file_source(opts_.input_wavs);
      real_ears = ears::make_ears(cfg_, std::move(source));
      ears = real_ears;
      tts_voice = v;
      voice = std::make_shared<VoiceAdapter>(std::move(v));
      models_ms = ms_since(t_models);
    } catch (const std::exception& e) {
      io.tell(std::string("Could not start the speech models: ") + e.what());
      emit("error", "Could not start the speech models");
      return 1;
    }
  }
  if (api_key && !api_key->empty()) secure_zero(api_key->data(), api_key->size());
  api_key.reset();

  // ---- brain: the authorizer and the tool list are a compile-time decision (build_flags.hpp)
  std::mutex dialog_mu;
  std::atomic<MaxApp*> app_ref{nullptr};
  auto registry = std::make_shared<brain::SimpleToolRegistry>();
  brain::register_memory_tools(*registry, *memory);
  registry->add(brain::ToolDef{"clear_cache", "Delete Max's cached voice phrases (they are re-made when needed). Memory is never touched.", {{"type", "object"}, {"properties", nlohmann::json::object()}}},
                [dir = tts::TtsSettings::from_config(cfg_).cache_dir](const nlohmann::json&) -> brain::ToolResult {
                  return {"Cleared " + std::to_string(tts::clear_stock_cache(dir)) + " cached voice phrases. Memory is untouched.", false};
                });
  brain::BrainConfig bc = brain::BrainConfig::from_config(cfg_);
  bc.max_root = root;
  bc.cli_search.push_back(exe_folder() / L"claude");  // brain.cli_path (config) wins, then <exe folder>\claude\claude.exe
  ComputerControlHost host;
  // During a phone turn the risk gate asks on the phone (Yes / No) instead of aloud; same gate, only the channel changes.
  std::atomic<PhoneBridgeImpl*> phone_gate{nullptr};
  auto on_phone = [&phone_gate]() -> PhoneBridgeImpl* {
    PhoneBridgeImpl* p = phone_gate.load();
    return p && p->gate_active() ? p : nullptr;
  };
  host.say = [&, on_phone](const std::string& t) {
    if (PhoneBridgeImpl* p = on_phone()) return p->gate_say(t);
    if (MaxApp* a = app_ref.load()) a->say(t, true);
  };
  host.listen = [&, on_phone](double timeout) -> std::optional<std::string> {
    if (PhoneBridgeImpl* p = on_phone()) return p->gate_listen(timeout);
    MaxApp* a = app_ref.load();
    return a ? a->listen(timeout, true) : std::nullopt;
  };
  host.chime = [&, on_phone](const std::string& k) {
    if (on_phone()) return;  // nobody is at the speakers
    if (MaxApp* a = app_ref.load()) a->play_chime(k);
  };
  host.unanswered = [&] {
    if (MaxApp* a = app_ref.load()) a->abandon_turn();
  };
  host.audit = [audit](const gate::Json& r) { (*audit)(r); };
  host.dialog_lock = &dialog_mu;
  if (!opts_.text_mode)
    host.console_confirm = [&io](const std::string& summary) {
      io.tell("\nMax wants to " + summary + ". Press Enter in this window to allow, or type anything to refuse.");
      const std::string a = io.ask_visible("> ");
      return a.find_first_not_of(" \t\r\n") == std::string::npos;
    };
  host.root = root;
  host.exe_dir = exe_folder();
  BrainWiring wiring = wire_computer_control<kGateApprovedForTools>(cfg_, bc, *registry, host);
  auto brain_obj = std::make_shared<brain::Brain>(bc, wiring.authorizer, registry, [m = memory.get()] { return m->context(); });
  auto brain_adapter = std::make_shared<BrainAdapter>(brain_obj);
  if (opts_.timing_report) brain_obj->set_turn_report([&io](const std::string& s) { io.tell(s); });
  // Watch mode: a poll thread looks at the watched window; when it ends the app loop is handed the stored follow-up.
  std::shared_ptr<WatchManager> watcher;
  std::shared_ptr<ReminderManager> reminders;
  if (wiring.computer_control) {
    watcher = make_win32_watch_manager([&app_ref](const WatchFire& f) {
      if (MaxApp* a = app_ref.load()) a->post_announcement(f.line, f.then);
    });
    register_watch_tools(*registry, watcher);
    if (section(cfg_, "reminders").value("enabled", true)) {
      reminders = make_file_reminder_manager(cfg_, ddir, [&app_ref](const std::string& line, const std::string& then) {
        if (MaxApp* a = app_ref.load()) a->post_announcement(line, then);
      });
      register_reminder_tools(*registry, reminders);
    }
    register_screen_share_tool(*registry, screen_share_opts(cfg_));
  }
  if (!wiring.computer_control) io.tell(kComputerControlDisabledLine);
  log_info("app", "computer control: {}", wiring.computer_control ? "enabled (gate approved)" : "disabled in this build");

  // ---- the app
  AppOptions ao;
  ao.text_mode = opts_.text_mode;
  const bool custom = opts_.prompts != nullptr;
  if (custom || !opts_.print_status) ao.status = [](const std::string&) {};
  if (custom) ao.notify = [&io](const std::string& m) { io.tell(m); };
  ao.dialog_lock = &dialog_mu;
  ao.on_state = [&](const std::string& s, const std::string& d) {
    if (s == "idle" && idle_ms.load() < 0) {
      idle_ms = ms_since(t_begin);
      const double age = process_age_ms();
      log_info("app", "ready: {:.0f} ms after the run began, {:.0f} ms after process start", idle_ms.load(), age);
      if (opts_.timing_report)
        io.tell(std::format("[startup] process start to idle {:.0f} ms (run began {:.0f} ms before idle; vault {:.0f} ms, models {:.0f} ms)", age,
                            idle_ms.load(), vault_ms.load(), models_ms.load()));
    }
    emit(s, d);
  };
  if (wiring.computer_control) {
    // Local intents ("open Calculator", "volume up") run the desktop tool the model would have called: first the same
    // authorizer (the risk gate; it writes the same audit entry), then the same registry.
    ao.local_tool = [auth = wiring.authorizer, registry](const std::string& tool, const nlohmann::ordered_json& input) -> LocalToolResult {
      LocalToolResult r;
      const brain::AuthDecision d = auth->authorize("mcp__max__" + tool, input);
      if (!d.allow) {
        r.text = d.message;
        return r;
      }
      r.allowed = true;
      const brain::ToolResult tr = registry->call(tool, nlohmann::json::parse(input.dump()));
      r.ok = !tr.is_error;
      r.text = tr.text;
      return r;
    };
  }
  if (wiring.gate) {
    ao.gate_begin_turn = [g = wiring.gate] { g->begin_turn(); };
    ao.gate_clear_grants = [g = wiring.gate] { g->clear_grants(); };
  }
  // Media ducking: other programs' audio sessions go down while Max listens and talks.  Not in text mode or with scripted input
  // (a test run must not touch the real mixer).  Declared before the app so that it outlives it.
  std::shared_ptr<audio::MediaDucker> ducker;
  if (!opts_.text_mode && opts_.input_wavs.empty()) {
    const audio::DuckSettings ds = audio::DuckSettings::from_config(cfg_);
    if (ds.enabled) {
      ducker = std::make_shared<audio::MediaDucker>(ds, ddir / L"duck_state.tsv");
      ao.duck = ducker;
    }
    // on_wake = "pause": Playing sessions are paused (and resumed after); the ducker above still covers what cannot be paused.
    if (audio::parse_on_wake(cfg_) == audio::OnWake::Pause)
      ao.duck = std::make_shared<audio::CombinedDucker>(std::make_shared<audio::MediaPauser>(audio::PauseSettings{}, ddir / L"media_pause.tsv"), ducker);
  }
  MaxApp app(cfg_, ears, voice, brain_adapter, std::make_shared<MemoryAdapter>(*memory, [b = brain_obj](const std::string& t) { return b->summarize(t); }), ao);
  app_ref = &app;
  if (reminders) reminders->start();  // after app_ref: a reminder that came due while Max was off is announced right away

  // The local ask endpoint (Triton asks Max questions): its own tool-less Claude session, started on the first question.
  // Starting only opens a loopback socket, so voice start-up is not delayed; any failure is just a warning.
  std::unique_ptr<ask::AskEndpoint> ask_endpoint = ask::start_endpoint(cfg_, bc, ddir);

  // The phone remote ([phone] enabled = true; the vault is unlocked at this point): HTTPS on the home network, paired phones only.
  PhoneRemote::Hooks ph;
  if (tts_voice) ph.synthesize = [v = tts_voice](const std::string& t) { return v->synthesize_wav(t); };
  if (real_ears) ph.transcribe = [e = real_ears](const std::vector<float>& s) { return e->transcribe_external(s); };
  ph.ready = [&app_ref] {
    MaxApp* a = app_ref.load();
    return a && !a->exit_requested();
  };
  std::shared_ptr<PhoneRemote> phone = PhoneRemote::start(cfg_, app, ddir, std::move(ph));
  if (phone) phone_gate = &phone->bridge();

  DelayedAction stopper, reporter;
  io.tell(std::string("Max is ready. ") + (opts_.text_mode ? "Type a request." : "Just say 'Max'.") + " Ctrl+C to quit.");
  if (opts_.report_memory_after_s > 0)
    reporter.start(opts_.report_memory_after_s, [&] {
      MemoryInfo me = process_memory();
      std::string line = std::format("[memory] max.exe working set {:.1f} MiB, private {:.1f} MiB, peak working set {:.1f} MiB", me.working_set_mb,
                                     me.private_mb, me.peak_working_set_mb);
      if (auto s = brain_obj->session(); s && s->process())
        line += std::format("; claude.exe working set {:.1f} MiB, process tree {:.1f} MiB", s->process()->working_set_mb(),
                            s->process()->tree_working_set_mb());
      io.tell(line);
    });
  if (opts_.auto_stop_after_s > 0) stopper.start(opts_.auto_stop_after_s, [&] { request_stop(); });
  {
    std::lock_guard lk(mu_);
    app_ = &app;
    phone_ = phone;
    if (stop_) app.request_stop();
  }
  app.run();
  {
    std::lock_guard lk(mu_);
    phone_.reset();
  }
  phone_gate = nullptr;
  if (phone) phone->stop();  // before the app goes away: it ends long polls and any waiting confirmation
  phone.reset();
  if (watcher) watcher->stop();
  if (reminders) reminders->stop();
  wake_log("listen", "listening stopped: Max's run ended");
  {
    std::lock_guard lk(mu_);
    app_ = nullptr;
  }
  app_ref = nullptr;
  stopper.cancel();
  reporter.cancel();
  if (ask_endpoint) ask_endpoint->stop();
  return 0;
}

}  // namespace max::app
