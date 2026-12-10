#include "gate/gate.hpp"

#include <algorithm>
#include <ctime>

#include "gate/relaxed.hpp"

namespace max::gate {

namespace {
constexpr double kGrantSeconds = 120.0;
constexpr size_t kMaxGrants = 16;
// C++ only (block_mode = ask): typing / keys while Max's own window is in front.  Plain tool error; says that only this call failed.
constexpr const char* MSG_OWN_WINDOW =
    "Not sent: the window in front is Max's own window, so nothing was typed or pressed. Only this call failed and no tool is blocked. "
    "Bring the app you mean to the front with desktop_focus_window (or desktop_open_app), then try again.";

Json strs(const std::vector<std::string>& v) { Json a = Json::array(); for (const auto& s : v) a.push_back(s); return a; }

std::string iso_now() {
  std::time_t t = std::time(nullptr);
  std::tm tm{};
  localtime_s(&tm, &t);
  char buf[32];
  std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%S", &tm);
  return buf;
}
}  // namespace

RiskGate::RiskGate(GateCallbacks cb, PolicyContext ctx, double confirm_timeout_s)
    : cb_(std::move(cb)), ctx_(std::move(ctx)), timeout_(confirm_timeout_s) {}

void RiskGate::begin_turn() {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  state_.tainted = false;
  state_.taint_src.clear();
  state_.last_input.reset();
  state_.downloaded.clear();
}

void RiskGate::clear_grants() {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  grants_.clear();
}

std::optional<int64_t> RiskGate::approved_hwnd(const std::string& tool, const Json& input) {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  std::string key = sha256_hex(canonical(tool, input));
  for (auto it = approved_.begin(); it != approved_.end(); ++it) {
    if (it->first == key) {
      int64_t h = it->second;
      approved_.erase(it);
      return h ? std::optional<int64_t>(h) : std::nullopt;
    }
  }
  return std::nullopt;
}

std::optional<Fg> RiskGate::read_foreground() {
  if (!cb_.foreground) return std::nullopt;
  try { return cb_.foreground(); } catch (const std::exception&) { return std::nullopt; }
}

void RiskGate::after_allowed(const std::string& tool, const Json& inp, const Json* facts) {
  py::ScopedBudget budget;
  RelaxState& st = state_;
  std::string low = py::lower(tool);
  if ((low == "write" || low == "edit" || low == "multiedit" || low == "notebookedit") && inp.is_object()) {
    if (auto raw = field(inp, {"file_path", "notebook_path"})) if (auto p = norm_path(*raw, ctx_).path) st.written.insert(*p);
  }
  if (low == "write" && inp.is_object()) {
    if (auto raw = field(inp, {"file_path", "notebook_path"})) {
      if (auto p = norm_path(*raw, ctx_).path) {
        FactTables ft = real_lookup(facts);
        auto it = ft.exists.find(*p);
        if (it != ft.exists.end() && !it->second) st.created.insert(*p);
      }
    }
  }
  if ((low == "bash" || low == "powershell") && inp.is_object()) {
    auto it = inp.find("command");
    if (it != inp.end() && it->is_string()) {
      auto more = download_targets(it->get<std::string>(), ctx_);
      st.downloaded.insert(more.begin(), more.end());
    }
  }
  std::string src = taint_source(tool, inp, ctx_, facts);
  if (!src.empty()) {
    st.tainted = true;
    if (st.taint_src.empty()) st.taint_src = src;
  }
  if (low == "mcp__max__desktop_type_text" || low == "mcp__max__desktop_press_keys") {
    int64_t hwnd = st.fg ? st.fg->hwnd : 0;
    st.last_input = std::make_pair(low.substr(low.rfind("__") + 2), hwnd);
    std::string key = sha256_hex(canonical(tool, inp));
    while (approved_.size() >= 32) approved_.pop_front();
    bool found = false;
    for (auto& kv : approved_) if (kv.first == key) { kv.second = hwnd; found = true; }
    if (!found) approved_.emplace_back(key, hwnd);
  }
}

std::pair<bool, std::string> RiskGate::authorize(const std::string& tool, const Json& input) {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  try {
    double started = cb_.clock();  // inside the try: a failing clock must also end in the fail-closed result
    return authorize_inner(tool, input, started);
  } catch (...) {  // fail closed: any exception, std or not
    try {
      Json rec = Json::object();
      rec["ev"] = "gate_error";
      rec["error"] = "Exception";
      cb_.audit(rec);
    } catch (...) {
    }
    return {false, MSG_ERROR};
  }
}

std::pair<bool, std::string> RiskGate::confirm_custom(const std::string& tool, const Json& input, const std::string& summary,
                                                      const std::string& rule_id) {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  try {
    double started = cb_.clock();
    bool relaxed = ctx_.profile == "relaxed";
    Verdict v;
    v.decision = Decision::Confirm;
    v.rules = {rule_id};
    v.spoken_summary = summary;
    v.reason = rule_id + ": " + summary;
    Json record = Json::object();
    record["ev"] = "gate";
    record["tool"] = tool;
    record["decision"] = decision_name(v.decision);
    record["rules"] = strs(v.rules);
    record["profile"] = relaxed ? "relaxed" : "strict";
    if (relaxed) record["tainted"] = state_.tainted;
    return ask(v, record, started, tool, input, std::string(), relaxed && state_.tainted, /*grant=*/false);
  } catch (...) {  // fail closed: any exception, std or not
    try {
      Json rec = Json::object();
      rec["ev"] = "gate_error";
      rec["error"] = "Exception";
      cb_.audit(rec);
    } catch (...) {
    }
    return {false, MSG_ERROR};
  }
}

std::optional<Json> RiskGate::gather_facts(const std::string& tool, const Json& inp) {
  py::ScopedBudget budget;  // wall-clock bound (the spoken dialogue is deliberately NOT under a budget: a human answers slowly)
  try {
    std::vector<std::string> paths = inp.is_object() ? extract_paths(tool, inp, ctx_) : std::vector<std::string>{};
    if (paths.empty()) {
      Json f = Json::object();
      f["real"] = Json::object();
      f["exists"] = Json::object();
      return f;
    }
    return cb_.resolve_paths(paths);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::pair<bool, std::string> RiskGate::authorize_inner(const std::string& tool, const Json& inp, double started) {
  std::optional<Json> facts = gather_facts(tool, inp);
  const Json* fp = facts ? &*facts : nullptr;
  if (ctx_.profile != "relaxed") return decide(assess(tool, inp, ctx_, fp, nullptr), started, tool, inp, false);
  state_.fg = py::starts_with(py::lower(tool), "mcp__max__desktop_") ? read_foreground() : std::nullopt;
  Verdict verdict = assess(tool, inp, ctx_, fp, &state_);
  auto result = decide(verdict, started, tool, inp, true);
  if (result.first) after_allowed(tool, inp, fp);
  return result;
}

std::pair<bool, std::string> RiskGate::decide(const Verdict& v, double started, const std::string& tool, const Json& inp, bool relaxed) {
  Json record = Json::object();
  record["ev"] = "gate";
  record["tool"] = tool;
  record["decision"] = decision_name(v.decision);
  record["rules"] = strs(v.rules);
  record["profile"] = relaxed ? "relaxed" : "strict";
  if (relaxed) record["tainted"] = state_.tainted;
  if (v.decision == Decision::Allow) return finish(record, started, tool, inp, true, "allowed", "", false);
  if (v.decision == Decision::Deny && ctx_.block_ask) {
    bool kept = false, own_window = false;
    for (const auto& rule : v.rules) {
      if (rule == "P-VAULT" || rule == "P-CRED" || rule == "P-BROWSER" || rule == "SH-CRED" || rule == "GLOB-SECRET" || rule == "GATE-ERR") kept = true;
      if (rule == "DESKTOP-MAX") own_window = true;
    }
    if (!kept && own_window) {  // a focus mistake, not a risk: no question, no speech; the model fixes the focus itself
      record["note"] = "own window: focus the target app first";
      return finish(record, started, tool, inp, false, "denied", MSG_OWN_WINDOW, false);
    }
    if (!kept) {  // block_mode = ask: the former DENY becomes the strongest confirmation; nothing is remembered (no grant)
      Verdict asked = v;
      asked.decision = Decision::Repeat;
      record["decision"] = decision_name(asked.decision);
      record["was"] = "DENY";
      return ask(asked, record, started, tool, inp, std::string(), relaxed && state_.tainted, /*grant=*/false, /*flagged=*/true);
    }
  }
  if (v.decision == Decision::Deny) {
    announce_deny(v);
    return finish(record, started, tool, inp, false, "denied", MSG_DENY, false);
  }
  std::string key = sha256_hex(canonical(tool, inp));
  if (v.decision == Decision::Confirm && grant_valid(key)) return finish(record, started, tool, inp, true, "grant", "", false);
  return ask(v, record, started, tool, inp, key, relaxed && state_.tainted);
}

void RiskGate::do_chime(const std::string& kind) {
  if (!cb_.chime) return;
  try {
    cb_.chime(kind);
  } catch (const std::exception&) {
    if (kind == "confirm") cb_.chime("wake");
    else throw;
  }
}

void RiskGate::announce_deny(const Verdict& v) {
  try {
    do_chime("error");
    cb_.say("Nah, not touching that one: " + v.spoken_summary + ". It's locked down.");
  } catch (const std::exception&) {  // denial stands regardless
  }
}

std::string RiskGate::pick_challenge() {
  std::string first = cb_.choice();
  for (int i = 0; i < 20; ++i) {
    std::string second = cb_.choice();
    if (second != first) return first + " " + second;
  }
  size_t idx = std::find(WORDS.begin(), WORDS.end(), first) - WORDS.begin();
  return first + " " + WORDS[(idx + 1) % WORDS.size()];
}

std::tuple<std::string, std::optional<std::string>, std::string> RiskGate::dialogue(bool repeat, const std::string& challenge, const std::string& prompt) {
  std::optional<std::string> reply;
  std::string retry = repeat ? "Please say: " + challenge + "." : "Didn't catch that. Yes or no?";
  std::string retry_spoken;
  for (int attempt = 1; attempt <= 2; ++attempt) {
    std::optional<std::string> raw = cb_.listen(timeout_);
    if (!raw || py::strip(*raw).empty()) {
      if (attempt == 1) { cb_.say(retry); retry_spoken = retry; continue; }
      return {"timeout", reply, MSG_TIMEOUT};
    }
    reply = *raw;
    if (repeat) {
      if (has_no_term(normalise_answer(*reply))) return {"declined", reply, MSG_DECLINED};
      if (challenge_matches(*reply, challenge, prompt, retry_spoken)) return {"allowed", reply, ""};
      if (cb_.lenient_answers && challenge_matches_lenient(*reply, challenge, prompt, retry_spoken)) return {"allowed", reply, ""};
    } else {
      std::string verdict = classify_answer(*reply, prompt, retry_spoken);
      if (cb_.lenient_answers && verdict == "unclear") verdict = classify_answer_lenient(*reply, prompt, retry_spoken);
      if (verdict == "yes") return {"allowed", reply, ""};
      if (verdict == "no") return {"declined", reply, declined_message(*reply)};
    }
    if (attempt == 1) { cb_.say(retry); retry_spoken = retry; }
  }
  return {"declined", reply, MSG_DECLINED};
}

std::pair<bool, std::string> RiskGate::ask(const Verdict& v, Json record, double started, const std::string& tool, const Json& inp, const std::string& key,
                                           bool tainted, bool grant, bool flagged) {
  bool repeat = v.decision == Decision::Repeat;
  std::string challenge = repeat ? pick_challenge() : "";
  const std::string& summary = v.spoken_summary;
  std::optional<std::string> reply;
  std::string outcome = "declined", message = MSG_DECLINED;
  std::string lead = tainted ? "after reading outside content, Max wants to" : "I'm about to";
  std::string prompt = flagged ? "I flagged this as risky, and I may have misheard you: " + summary + ". To go ahead, repeat: " + challenge + "."
               : repeat ? "Heads up, " + lead + " " + summary + ". This can't be undone. To confirm, say: " + challenge + "."
                              : "Heads up, " + lead + " " + summary + ". Cool? Yes or no.";
  try {
    try {
      do_chime("confirm");
      cb_.say(prompt);
      auto r = dialogue(repeat, challenge, prompt);
      outcome = std::get<0>(r); reply = std::get<1>(r); message = std::get<2>(r);
    } catch (const DialogTimeout&) {
      outcome = "timeout"; reply.reset(); message = MSG_TIMEOUT;
    }
    if (outcome == "allowed" && repeat && cb_.console_confirm) {
      bool ok = false;
      try { ok = cb_.console_confirm(summary); } catch (const std::exception&) { ok = false; }
      if (!ok) { outcome = "declined"; message = MSG_DECLINED; }
    }
  } catch (const std::exception&) {
    outcome = "error"; message = MSG_ERROR; reply.reset();
  }
  bool allowed = outcome == "allowed";
  record["challenge_ok"] = repeat ? Json(allowed) : Json(nullptr);
  if (allowed && grant && v.decision == Decision::Confirm) add_grant(key);
  return finish(record, started, tool, inp, allowed, outcome, allowed ? "" : message, true, repeat ? std::nullopt : reply);
}

std::pair<bool, std::string> RiskGate::finish(Json record, double started, const std::string& tool, const Json& inp, bool allowed, const std::string& outcome,
                                              const std::string& message, bool asked, const std::optional<std::string>& reply) {
  ++seq_;
  record["ts"] = iso_now();
  record["seq"] = seq_;
  record["input"] = redact_input(tool, inp);
  record["asked"] = asked;
  record["reply"] = reply ? Json(py::slice(scrub(*reply), std::nullopt, 80)) : Json(nullptr);
  record["result"] = outcome;
  record["ms"] = static_cast<long long>((cb_.clock() - started) * 1000);
  if (!record.contains("challenge_ok")) record["challenge_ok"] = nullptr;
  try {
    cb_.audit(record);
  } catch (const std::exception&) {
    if (allowed && record["decision"] == "ALLOW") {
      // allowed call proceeds
    } else if (allowed) {
      return {false, MSG_ERROR};
    }
  }
  return {allowed, message};
}

bool RiskGate::grant_valid(const std::string& key) {
  for (auto it = grants_.begin(); it != grants_.end(); ++it) {
    if (it->first != key) continue;
    if (cb_.clock() >= it->second) { grants_.erase(it); return false; }
    return true;
  }
  return false;
}

void RiskGate::add_grant(const std::string& key) {
  double now = cb_.clock();
  std::deque<std::pair<std::string, double>> keep;
  for (auto& kv : grants_) if (kv.second > now) keep.push_back(kv);
  grants_ = keep;
  while (grants_.size() >= kMaxGrants) grants_.pop_front();
  grants_.emplace_back(key, now + kGrantSeconds);
}

}  // namespace max::gate
