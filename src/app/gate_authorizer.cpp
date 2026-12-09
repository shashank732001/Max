#include "app/gate_authorizer.hpp"

#include <windows.h>

#include <algorithm>
#include <filesystem>
#include <random>
#include <stdexcept>

#include "brain/messages.hpp"
#include "core/log.hpp"
#include "core/scrub.hpp"
#include "core/util.hpp"
#include "gate/relaxed.hpp"

namespace max::app {

namespace fs = std::filesystem;

namespace {
/// Thrown by the gate's say / listen / chime callbacks when the confirmation they belong to was cancelled (its turn ended, a new turn
/// began, the request timed out).  Not a DialogTimeout: the gate denies the call, and nothing is said or ended on behalf of it.
struct DialogCancelled : std::runtime_error {
  DialogCancelled() : std::runtime_error("confirmation cancelled") {}
};

const char* const kEnvKeys[] = {"USERPROFILE", "APPDATA", "LOCALAPPDATA", "TEMP", "TMP", "PROGRAMDATA", "PROGRAMFILES",
                                "PROGRAMFILES(X86)", "WINDIR", "SYSTEMROOT", "SYSTEMDRIVE", "HOMEDRIVE", "HOMEPATH",
                                "ONEDRIVE", "PUBLIC"};

std::string env_value(const char* key) {
  const std::wstring k = widen(key);
  DWORD n = GetEnvironmentVariableW(k.c_str(), nullptr, 0);
  if (n == 0) return {};
  std::wstring v(n, L'\0');
  n = GetEnvironmentVariableW(k.c_str(), v.data(), n);
  v.resize(n);
  return narrow(v);
}

/// _resolve_paths: realpath (symlinks / junctions resolved, nothing needs to exist) and existence, normalised.
gate::Json resolve_paths(const std::vector<std::string>& paths) {
  gate::Json real = gate::Json::object(), exists = gate::Json::object();
  for (const auto& p : paths) {
    try {
      std::error_code ec;
      fs::path wp = fs::weakly_canonical(fs::path(widen(p)), ec);
      if (ec) continue;
      std::string resolved = narrow(wp.wstring());
      if (resolved.rfind("\\\\?\\", 0) == 0 && resolved.rfind("\\\\?\\UNC", 0) != 0) resolved = resolved.substr(4);
      real[p] = gate::n(resolved);
      exists[p] = fs::exists(fs::path(widen(p)), ec);
    } catch (const std::exception&) {
      continue;
    }
  }
  gate::Json out = gate::Json::object();
  out["real"] = std::move(real);
  out["exists"] = std::move(exists);
  return out;
}
}  // namespace

gate::PolicyContext make_policy_context(const Json& cfg, const std::string& max_root, const std::string& cwd,
                                        std::vector<std::string> self_roots) {
  const Json g = section(cfg, "gate");
  gate::PolicyContext c;
  for (const char* k : kEnvKeys) {
    std::string v = env_value(k);
    if (!v.empty()) c.env.emplace_back(k, v);
  }
  const std::string* up = c.env_get("USERPROFILE");
  c.home = up ? *up : narrow(widen(env_value("USERPROFILE")));
  if (c.home.empty()) c.home = env_value("HOMEDRIVE") + env_value("HOMEPATH");
  c.max_root = max_root;
  c.self_roots = std::move(self_roots);
  c.cwd = cwd.empty() ? c.home : cwd;
  // No Python install is used: python_base is a (protected anyway) folder inside the root.
  c.python_base = max_root + "\\python";
  if (g.contains("extra_confirm_tools") && g["extra_confirm_tools"].is_array())
    for (const auto& t : g["extra_confirm_tools"])
      if (t.is_string()) c.extra_confirm_tools.push_back(t.get<std::string>());
  const bool missing = !g.contains("profile");
  gate::Json prof = missing ? gate::Json(nullptr) : (g["profile"].is_string() ? gate::Json(g["profile"].get<std::string>()) : gate::Json(nullptr));
  c.profile = gate::profile_from_config(prof, missing);
  c.extra_delete_shapes = true;  // node fs.rmSync / InvokeVerb("delete") / wmic delete ask too (the Python gate let them through)
  c.deny_audit_read = true;  // audit.log / max.log are Max's own records: the tools may not read them (the Python gate allowed it)
  c.deny_data_reach = true;  // wildcards / recursive Grep+Glob that reach audit.log, ask.token, unlock.dpapi, ... are refused like the literal path (C++ only)
  // [gate] block_mode: "ask" (default; anything but "deny") turns former DENY verdicts into a spoken REPEAT confirmation, except
  // Max's secret material and credential extraction; "deny" restores the hard refusals.
  c.allow_screen_share = true;  // screen_share only talks to the paired Triton Screen Share app on the LAN (C++ only)
  c.allow_assistant_tools = true;  // reminder_* store the owner's text (follow-up runs as a gated turn); desktop_system_status is read-only (C++ only)
  c.allow_watch_tools = true;  // watch_until / watch_list / watch_cancel only look at a window and store the follow-up (C++ only)
  c.block_ask = !(g.contains("block_mode") && g["block_mode"].is_string() && g["block_mode"].get<std::string>() == "deny");
  c.allow_security_changes = g.contains("allow_security_changes") && g["allow_security_changes"].is_boolean() &&
                             g["allow_security_changes"].get<bool>();
  return c;
}

std::vector<std::string> protected_program_roots(const fs::path& exe_dir, const fs::path& config_root, const std::string& home) {
  std::vector<std::string> out;
  auto lower_trim = [](std::wstring w) {
    for (auto& ch : w) ch = static_cast<wchar_t>(towlower(ch));
    while (w.size() > 3 && (w.back() == L'\\' || w.back() == L'/')) w.pop_back();
    for (auto& ch : w) if (ch == L'/') ch = L'\\';
    return w;
  };
  const std::wstring h = lower_trim(widen(home));
  for (const fs::path& p : {exe_dir, config_root}) {
    if (p.empty()) continue;
    std::error_code ec;
    fs::path c = fs::weakly_canonical(p, ec);
    if (ec) c = p;
    const std::wstring w = lower_trim(c.wstring());
    if (w.size() <= 3) continue;  // a drive root
    if (!h.empty() && (h == w || (h.size() > w.size() && h.compare(0, w.size(), w) == 0 && h[w.size()] == L'\\'))) continue;  // home or a parent of it
    const std::string s = narrow(c.wstring());
    if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
  }
  return out;
}

namespace {
std::string clean_spoken(const std::string& s, size_t max_cp) {
  std::string out;
  bool space = false;
  for (unsigned char ch : s) {
    if (ch < 0x20 || ch == 0x7f) ch = ' ';
    if (ch == ' ') {
      space = !out.empty();
      continue;
    }
    if (space) out += ' ';
    space = false;
    out += static_cast<char>(ch);
  }
  size_t cps = 0, i = 0;
  for (; i < out.size(); ++i) {
    if ((static_cast<unsigned char>(out[i]) & 0xC0) != 0x80 && ++cps > max_cp) break;
  }
  out.resize(i);
  return scrub(out);
}

/// The gate's fixed rule text for P-SELF is shared with the retired Python gate ("... program files or Python"); Max has no Python, so
/// drop that wording before the owner or the model sees it.  Only that exact fixed phrase is rewritten: a path or summary the model or
/// the owner supplied ("x or Python") is never touched.
std::string user_text(std::string s) {
  static const std::string kOld = "Max's own program files or Python";
  static const std::string kNew = "Max's own program files";
  for (size_t at = s.find(kOld); at != std::string::npos; at = s.find(kOld, at + kNew.size())) s.replace(at, kOld.size(), kNew);
  static const std::string kBlocked = "It's locked down.";
  static const std::string kOnly = "Skipping that one. Anything else is fair game.";
  for (size_t at = s.find(kBlocked); at != std::string::npos; at = s.find(kBlocked, at + kOnly.size())) s.replace(at, kBlocked.size(), kOnly);
  return s;
}

/// What the MODEL is told when one action is not carried out.  The gate's fixed texts ("blocked ... cannot be performed even if
/// the user asks", "do not retry or an equivalent") made the model announce that its tools were blocked and stop trying.  They
/// are rewritten here (the gate library keeps the Python texts for the parity corpus) so that they say plainly that only THIS
/// action was not carried out.
std::string model_text(const std::string& s) {
  auto starts = [&](const char* p) { return s.rfind(p, 0) == 0; };
  static const char kTail[] = " Nothing else is blocked and no tool is disabled: other actions, searches and a corrected retry are fine, "
                              "and the next request starts clean. Never tell the owner your tools are blocked.";
  if (starts("This action is blocked by Max's security policy"))
    return std::string("This one action was not carried out: it is refused by Max's security policy (it touches Max's own secrets or "
                       "saved credentials).") + kTail + " Tell the owner briefly what was refused and carry on.";
  if (starts("The user declined this action.")) {
    const size_t said = s.find(" The user said:");
    return std::string("The owner declined this one action, so it was not carried out. Do not repeat this same action unless they ask "
                       "again.") + kTail + (said == std::string::npos ? std::string() : s.substr(said));
  }
  if (starts("No confirmation was received; the action was not performed."))
    return std::string("No confirmation was heard, so this one action was not carried out. Max has already told the owner, so say "
                       "nothing about it; the turn is over.") + kTail;
  if (starts("The security check failed, so the action was not performed."))
    return std::string("The security check failed for this one action, so it was not carried out.") + kTail;
  return s;
}

size_t count_words(const std::string& s) {
  size_t n = 0;
  bool in = false;
  for (unsigned char c : s) {
    const bool sp = c == ' ' || c == '\t' || c == '\n' || c == '\r';
    if (!sp && !in) ++n;
    in = !sp;
  }
  return n;
}

std::string lower_ascii_s(std::string s) {
  for (auto& c : s) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
  return s;
}

/// "desktop_ui_click" for "mcp__max__desktop_ui_click" / "desktop_ui_click"; "" for anything else.
std::string ui_acting_name(const std::string& tool) {
  std::string l = lower_ascii_s(tool);
  if (l.rfind("mcp__max__", 0) == 0) l = l.substr(10);
  return (l == "desktop_ui_click" || l == "desktop_ui_set_text" || l == "desktop_ui_select") ? l : std::string();
}
}  // namespace

std::string ui_prompt_summary(const std::string& tool, const UiCheckResult& r) {
  const std::string n = ui_acting_name(tool);
  const char* verb = n == "desktop_ui_set_text" ? "type into" : n == "desktop_ui_select" ? "choose" : "press";
  const std::string el = clean_spoken(r.element, 50);
  const std::string win = clean_spoken(r.window, 60);
  return std::string(verb) + " " + (el.empty() ? "an unnamed control" : el) + (win.empty() ? "" : " in " + win);
}

GateAuthorizer::GateAuthorizer(gate::PolicyContext ctx, GateDeps deps, double confirm_timeout_s)
    : ctx_(std::move(ctx)), deps_(std::move(deps)) {
  gate::GateCallbacks cb;
  cb.lenient_answers = true;  // "yeah, go ahead Max" is a yes; a misspelt challenge word still counts (the Python gate was stricter)
  cb.say = [this](const std::string& t) {
    if (dialog_cancelled()) throw DialogCancelled();
    ensure_dialog();
    const bool challenge = t.find("say: ") != std::string::npos || t.find("repeat: ") != std::string::npos;
    if (t.find("Yes or no?") != std::string::npos || challenge) repeat_question_ = challenge;
    // A REPEAT challenge is a one-time secret between Max and the owner: like the audit trail, the log keeps its words out.
    if (challenge) log_info("gate", "confirmation: asked the owner to repeat a two-word challenge (words not logged)");
    else log_info("gate", "confirmation: asked the owner a yes-or-no question (text not logged)");  // it quotes paths and commands
    if (deps_.say) deps_.say(user_text(t));
  };
  cb.listen = [this](double timeout) -> std::optional<std::string> {
    if (dialog_cancelled()) throw DialogCancelled();
    ensure_dialog();
    const double t0 = deps_.clock ? deps_.clock() : monotonic_seconds();
    double wait = timeout;
    if (deps_.dialog_budget_s > 0 && dialog_start_ > 0) {
      const double left = deps_.dialog_budget_s - (t0 - dialog_start_);
      if (left < 0.5) {
        log_info("gate", "confirmation: the {:.0f} s budget for the whole question is used up; not listening any longer", deps_.dialog_budget_s);
        throw gate::DialogTimeout("confirmation budget used up");
      }
      wait = std::min(wait, left);
    }
    log_info("gate", "confirmation: listening for the answer ({:.1f} s)", wait);
    std::optional<std::string> heard = deps_.listen ? deps_.listen(wait) : std::nullopt;
    const double ms = ((deps_.clock ? deps_.clock() : monotonic_seconds()) - t0) * 1000.0;
    if (!heard || count_words(*heard) == 0)
      log_info("gate", "confirmation: nothing heard in {:.0f} ms", ms);
    else if (repeat_question_)
      log_info("gate", "confirmation: heard {} word(s) after {:.0f} ms (challenge answer, text not logged)", count_words(*heard), ms);
    else
      log_info("gate", "confirmation: heard \"{}\" after {:.0f} ms", clean_spoken(*heard, 120), ms);
    return heard;
  };
  if (deps_.chime)
    cb.chime = [this](const std::string& k) {
      if (dialog_cancelled()) throw DialogCancelled();
      ensure_dialog();
      deps_.chime(k);
    };
  if (deps_.console_confirm) cb.console_confirm = deps_.console_confirm;
  cb.audit = [this](const gate::Json& rec) {
    try {
      if (rec.is_object() && rec.value("asked", false)) {  // one line per spoken question: how it ended (never the tool input)
        const std::string result = rec.contains("result") && rec["result"].is_string() ? rec["result"].get<std::string>() : std::string();
        const std::string tool = rec.contains("tool") && rec["tool"].is_string() ? rec["tool"].get<std::string>() : std::string();
        std::string rules;
        if (rec.contains("rules") && rec["rules"].is_array())
          for (const auto& r : rec["rules"]) rules += (rules.empty() ? "" : ",") + (r.is_string() ? r.get<std::string>() : std::string());
        log_info("gate", "confirmation: decision {} for {} (rules {}, {} ms)", result, tool, rules.empty() ? "-" : rules,
                 rec.contains("ms") && rec["ms"].is_number() ? rec["ms"].get<long long>() : 0LL);
      }
    } catch (const std::exception&) {
    }
    if (deps_.audit) deps_.audit(rec);
  };
  cb.clock = deps_.clock ? deps_.clock : std::function<double()>(monotonic_seconds);
  cb.foreground = deps_.foreground;
  cb.resolve_paths = resolve_paths;
  cb.choice = deps_.choice ? deps_.choice : std::function<std::string()>([] {
    static thread_local std::mt19937 rng{std::random_device{}()};
    return gate::WORDS[std::uniform_int_distribution<size_t>(0, gate::WORDS.size() - 1)(rng)];
  });
  gate_ = std::make_unique<gate::RiskGate>(std::move(cb), ctx_, confirm_timeout_s);
}

void GateAuthorizer::ensure_dialog() {
  if (dialog_start_ <= 0) dialog_start_ = deps_.clock ? deps_.clock() : monotonic_seconds();  // the budget runs from the first word
  if (dialog_held_ || deps_.dialog_lock == nullptr) return;
  deps_.dialog_lock->lock();
  dialog_held_ = true;
}

void GateAuthorizer::release_dialog() {
  dialog_start_ = 0;
  repeat_question_ = false;
  if (!dialog_held_) return;
  dialog_held_ = false;
  deps_.dialog_lock->unlock();
}

/// Nothing usable was heard in time: Max says so in one line (the dialogue lock is still held, so nothing else talks) and the app ends the
/// turn, so the owner is not left waiting for a model that was told "not done" and has nothing to add.
void GateAuthorizer::say_unanswered() {
  if (dialog_cancelled()) {  // a stale confirmation (its turn is over): it must neither speak nor end the turn that runs now
    log_info("gate", "confirmation: cancelled, so nothing is said and no turn is ended");
    return;
  }
  log_info("gate", "confirmation: no usable answer in time; the action is not carried out and the turn ends");
  try {
    ensure_dialog();
    if (deps_.say) deps_.say(kUnansweredLine);
  } catch (const std::exception&) {
  }
  try {
    if (deps_.unanswered) deps_.unanswered();
  } catch (const std::exception&) {
  }
}

bool GateAuthorizer::is_unanswered(const std::string& message) { return message.rfind("No confirmation was received;", 0) == 0; }

std::pair<bool, std::string> GateAuthorizer::run_gate(const std::string& tool, const gate::Json& input) {
  return gate_->authorize(tool, input);
}

brain::AuthDecision GateAuthorizer::authorize(const std::string& tool_name, const nlohmann::ordered_json& tool_input) {
  const uint64_t asked_gen = turn_gen_.load();  // before waiting for the gate: a call overtaken by a new turn while it waited is stale
  std::lock_guard lk(mu_);
  dialog_gen_ = asked_gen;
  struct Release {
    GateAuthorizer& g;
    ~Release() {
      g.release_dialog();
      try {
        g.apply_pending_locked();
      } catch (...) {
      }
    }
  } release{*this};
  try {
    apply_pending_locked();
    if (dialog_cancelled()) return brain::AuthDecision{false, brain::kMsgGateError, std::nullopt};
    const gate::Json& input = tool_input;  // same type (ordered_json): the key order is kept as the CLI sent it
    // UI-Automation pre-check (C++ only; can only add strictness).  The control is resolved first, without acting.
    UiCheckResult ui;
    const bool ui_acting = deps_.ui_check && !ui_acting_name(tool_name).empty();
    if (ui_acting) {
      ui = deps_.ui_check(tool_name, nlohmann::json::parse(tool_input.dump(-1, ' ', false, nlohmann::ordered_json::error_handler_t::replace)));
      if (ui.kind == UiCheckResult::Kind::Unresolved) {
        if (deps_.audit) {
          gate::Json rec = gate::Json::object();
          rec["ev"] = "gate";
          rec["tool"] = tool_name;
          rec["decision"] = "DENY";
          rec["rules"] = gate::Json::array({"UI-UNRESOLVED"});
          rec["asked"] = false;
          rec["result"] = "denied";
          try { deps_.audit(rec); } catch (const std::exception&) {}
        }
        return brain::AuthDecision{false,
                                   "I could not find that control any more. Call desktop_ui_tree again and use a fresh reference.",
                                   std::nullopt};
      }
    }
    auto [allowed, message] = run_gate(tool_name, input);
    if (!allowed && is_unanswered(message)) say_unanswered();
    brain::AuthDecision d;
    d.allow = allowed;
    if (!allowed) d.message = message.empty() ? brain::kMsgGateDenied : model_text(user_text(message));
    if (allowed && ui_acting && (ui.kind == UiCheckResult::Kind::Send || ui.kind == UiCheckResult::Kind::Delete)) {
      auto [ok, why] = gate_->confirm_custom(tool_name, input, ui_prompt_summary(tool_name, ui),
                                             ui.kind == UiCheckResult::Kind::Send ? "UI-SEND" : "UI-DELETE");
      if (!ok) {
        if (is_unanswered(why)) say_unanswered();
        d.allow = false;
        d.message = why.empty() ? brain::kMsgGateDenied : model_text(user_text(why));
      }
    }
    return d;
  } catch (const std::exception&) {
    log_warn("gate", "the gate failed; the call was denied");  // never log the tool input
    return brain::AuthDecision{false, brain::kMsgGateError, std::nullopt};
  } catch (...) {
    return brain::AuthDecision{false, brain::kMsgGateError, std::nullopt};
  }
}

void GateAuthorizer::apply_pending_locked() {
  if (pending_begin_.exchange(false)) gate_->begin_turn();
  if (pending_clear_.exchange(false)) gate_->clear_grants();
}

void GateAuthorizer::cancel_pending() { turn_gen_.fetch_add(1); }

// begin_turn / clear_grants must never wait for a confirmation (mu_ is held for the whole dialogue): they cancel it and, when the gate
// is busy, leave the work to the authorize() that holds it (it applies it when it ends) or to the next one.
void GateAuthorizer::begin_turn() {
  turn_gen_.fetch_add(1);
  pending_begin_ = true;
  if (!mu_.try_lock()) return;
  std::lock_guard lk(mu_, std::adopt_lock);
  apply_pending_locked();
}

void GateAuthorizer::clear_grants() {
  turn_gen_.fetch_add(1);
  pending_clear_ = true;
  if (!mu_.try_lock()) return;
  std::lock_guard lk(mu_, std::adopt_lock);
  apply_pending_locked();
}

std::optional<int64_t> GateAuthorizer::approved_hwnd(const std::string& tool, const nlohmann::ordered_json& tool_input) {
  std::lock_guard lk(mu_);
  try {
    apply_pending_locked();
    return gate_->approved_hwnd(tool, tool_input);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

}  // namespace max::app
