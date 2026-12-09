#include "brain/session.hpp"

#include <chrono>
#include <format>
#include <random>

#include "brain/messages.hpp"
#include "core/log.hpp"
#include "core/util.hpp"

namespace max::brain {

using nlohmann::json;
using nlohmann::ordered_json;
using namespace std::chrono_literals;

namespace {

std::string lower_ascii(std::string s) {
  for (auto& c : s) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
  return s;
}

std::string replace_all(std::string s, const std::string& from, const std::string& to) {
  std::string out;
  for (size_t i = 0; i < s.size();) {
    if (s.compare(i, from.size(), from) == 0) {
      out += to;
      i += from.size();
    } else out.push_back(s[i++]);
  }
  return out;
}

/// A string member, or `fallback` when the key is missing or not a string (nlohmann's value() throws type_error on a mismatch, and the
/// CLI's lines must never be able to throw on the reader thread).
template <class J>
std::string str_or(const J& j, const char* key, const std::string& fallback = std::string()) {
  if (!j.is_object()) return fallback;
  const auto it = j.find(key);
  return it != j.end() && it->is_string() ? it->template get<std::string>() : fallback;
}

json jsonrpc_error(const json& id, int code, const std::string& message) {
  return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
}

constexpr size_t kMaxLine = 32u << 20;
constexpr size_t kMaxQueuedEvents = 20000;

}  // namespace

std::string pin_command(const std::string& tool, const std::string& command, const std::string& home) {
  std::string prefix;
  if (lower_ascii(tool) == "powershell") prefix = "Set-Location -LiteralPath '" + replace_all(home, "'", "''") + "'; ";
  else prefix = "cd '" + replace_all(replace_all(home, "\\", "/"), "'", "'\\''") + "' && ";
  return command.compare(0, prefix.size(), prefix) == 0 ? command : prefix + command;
}

ClaudeSession::ClaudeSession(SessionOptions opts, std::shared_ptr<Authorizer> authorizer, std::shared_ptr<ToolRegistry> tools)
    : opts_(std::move(opts)), authorizer_(std::move(authorizer)), tools_(std::move(tools)) {}

ClaudeSession::~ClaudeSession() { close(); }

std::string ClaudeSession::next_request_id() {
  static std::random_device rd;
  return std::format("req_{}_{:08x}", ++request_counter_, rd());
}

// ------------------------------------------------------------------------------------------ start / close

void ClaudeSession::start() {
  if (started_) return;
  if (!std::filesystem::exists(opts_.cli)) throw CliNotFound("claude executable not found");
  SpawnOptions so;
  so.exe = opts_.cli;
  so.args = opts_.args;
  so.cwd = opts_.cwd;
  so.env_set = opts_.env_set;
  so.env_remove = opts_.env_remove;
  try {
    proc_ = ChildProcess::spawn(so);
  } catch (const std::exception& e) {
    throw ConnectionLost(std::string("failed to start Claude Code: ") + e.what());
  }
  started_ = true;
  reader_ = std::thread([this] { reader_loop(); });
  err_reader_ = std::thread([this] { stderr_loop(); });

  json hooks = nullptr;
  if (opts_.register_hook)
    hooks = {{"PreToolUse",
              json::array({{{"matcher", nullptr},
                            {"hookCallbackIds", json::array({"hook_0"})},
                            {"timeout", opts_.gate_timeout_s},
                            {"onFailure", "block"}}})}};
  json resp;
  try {
    resp = send_control_request({{"subtype", "initialize"}, {"hooks", hooks}}, opts_.initialize_timeout_s);
  } catch (const std::exception&) {
    close();
    throw ConnectionLost("initialize failed");
  }
  if (opts_.register_hook) {
    // A guard set to fail closed would fail open or never run if the CLI does not honour onFailure / did not register it.
    if (!resp.value("hook_on_failure_supported", false) || (resp.contains("hooks_applied") && resp["hooks_applied"] == false)) {
      close();
      throw BrainError(kMsgGeneric, "the Claude CLI does not honour fail-closed hooks");
    }
  }
  init_response_ = resp;
}

void ClaudeSession::close() {
  closing_ = true;
  if (proc_) {
    proc_->close_stdin();
    proc_->wait(1.5);        // a graceful exit after stdin closes
    proc_->terminate_tree();  // then everything the CLI started (shell tools, children) goes too
  }
  closed_ = true;
  {
    std::scoped_lock lk(gate_mu_);
  }
  gate_cv_.notify_all();
  ev_cv_.notify_all();
  if (reader_.joinable() && reader_.get_id() != std::this_thread::get_id()) reader_.join();
  if (err_reader_.joinable()) err_reader_.join();
  std::vector<Worker> ws;
  {
    std::scoped_lock lk(work_mu_);
    ws.swap(workers_);
  }
  for (auto& w : ws)
    if (w.thread.joinable()) w.thread.join();
}

// ------------------------------------------------------------------------------------------ reading

void ClaudeSession::reader_loop() {
  std::string pending;
  std::vector<char> buf(1 << 16);
  bool overflow = false;
  for (;;) {
    size_t n = proc_->read_stdout(buf.data(), buf.size());
    if (n == 0) break;
    pending.append(buf.data(), n);
    size_t start = 0;
    for (size_t nl; (nl = pending.find('\n', start)) != std::string::npos; start = nl + 1) {
      if (overflow) overflow = false;  // the tail of a discarded oversized line
      else {
        try {
          route_line(std::string_view(pending).substr(start, nl - start));
        } catch (const std::exception& e) {  // one odd line must never end the reader thread (std::terminate)
          log_warn("brain", "a line from the Claude CLI could not be handled: {}", e.what());
        } catch (...) {
          log_warn("brain", "a line from the Claude CLI could not be handled");
        }
      }
    }
    pending.erase(0, start);
    if (pending.size() > kMaxLine) {
      log_warn("brain", "dropping an oversized line from the Claude CLI");
      pending.clear();
      overflow = true;
    }
  }
  closed_ = true;
  std::vector<std::shared_ptr<Pending>> ps;
  {
    std::scoped_lock lk(pending_mu_);
    for (auto& [id, p] : pending_) ps.push_back(p);
  }
  for (auto& p : ps) {
    {
      std::scoped_lock lk(p->mu);
      if (!p->done) {
        p->done = true;
        p->ok = false;
        p->error = "connection closed";
      }
    }
    p->cv.notify_all();
  }
  {
    std::scoped_lock lk(gate_mu_);
  }
  gate_cv_.notify_all();
  ev_cv_.notify_all();
}

void ClaudeSession::stderr_loop() {
  std::vector<char> buf(4096);
  for (;;) {
    size_t n = proc_->read_stderr(buf.data(), buf.size());
    if (n == 0) break;
    std::scoped_lock lk(err_mu_);
    err_tail_.append(buf.data(), n);
    if (err_tail_.size() > 4096) err_tail_.erase(0, err_tail_.size() - 4096);
  }
}

std::string ClaudeSession::stderr_tail() const {
  std::scoped_lock lk(err_mu_);
  return err_tail_;
}

void ClaudeSession::route_line(std::string_view line) {
  while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1);
  while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
  if (line.empty() || line.front() != '{') return;  // not JSON (some builds print diagnostics to stdout)
  // ordered_json: the key order of the CLI's control requests reaches the risk gate unchanged (see authorizer.hpp).
  ordered_json j = ordered_json::parse(line.begin(), line.end(), nullptr, false);
  if (!j.is_object()) {
    log_warn("brain", "unparseable line from the Claude CLI ({} bytes)", line.size());
    // A control request we cannot read (e.g. a tool input with a lone-surrogate escape) must never be left waiting for its
    // timeout, and must never be judged on a damaged copy: answer it with an error, which blocks the tool (fail closed).
    if (line.find("\"control_request\"") != std::string_view::npos) {
      const size_t k = line.find("\"request_id\"");
      if (k != std::string_view::npos) {
        const size_t colon = line.find(':', k);
        const size_t a = colon == std::string_view::npos ? colon : line.find('"', colon + 1);
        const size_t b = a == std::string_view::npos ? a : line.find('"', a + 1);
        if (b != std::string_view::npos) {
          const std::string id(line.substr(a + 1, b - a - 1));
          if (id.find('\\') == std::string::npos)
            write_json(ordered_json{{"type", "control_response"},
                                    {"response", {{"subtype", "error"}, {"request_id", id}, {"error", "unreadable request"}}}});
        }
      }
    }
    return;
  }
  const std::string type = str_or(j, "type");
  if (type == "control_response") {
    const json resp = j.contains("response") && j["response"].is_object() ? json(j["response"]) : json::object();
    const std::string id = str_or(resp, "request_id");
    std::shared_ptr<Pending> p;
    {
      std::scoped_lock lk(pending_mu_);
      auto it = pending_.find(id);
      if (it != pending_.end()) p = it->second;
    }
    if (!p) return;
    {
      std::scoped_lock lk(p->mu);
      if (str_or(resp, "subtype") == "error") {
        p->ok = false;
        p->error = str_or(resp, "error", "Unknown error");
      } else {
        p->ok = true;
        p->payload = resp.contains("response") && resp["response"].is_object() ? resp["response"] : json::object();
      }
      p->done = true;
    }
    p->cv.notify_all();
    return;
  }
  if (type == "control_request") {
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    auto done = std::make_shared<std::atomic<bool>>(false);
    const std::string id = str_or(j, "request_id");
    const std::string subtype = j.contains("request") && j["request"].is_object() ? str_or(j["request"], "subtype") : std::string();
    // Model speech is held from the moment an authorization is requested (before the worker thread even starts).
    const bool hold = subtype == "hook_callback" || subtype == "can_use_tool";
    // The hold is released by this guard unless the worker thread took it over (a std::thread that cannot be created throws).
    struct Hold {
      ClaudeSession* s;
      bool active;
      ~Hold() {
        if (active) s->release_gate();
      }
    } held{this, hold};
    if (hold) ++gate_pending_;
    std::scoped_lock lk(work_mu_);
    if (closing_) return;
    reap_workers();
    inflight_[id] = cancelled;
    std::thread worker;
    try {
      workers_.reserve(workers_.size() + 1);  // so that the push_back below cannot throw once the thread runs
      worker = std::thread([this, j, cancelled, done, id, hold] {
        handle_control_request(j, cancelled);
        if (hold) release_gate();
        {
          std::scoped_lock l2(work_mu_);
          inflight_.erase(id);
        }
        *done = true;
      });
    } catch (...) {
      inflight_.erase(id);
      throw;  // the guard gives the hold back; reader_loop logs it
    }
    workers_.push_back(Worker{std::move(worker), done});
    held.active = false;  // the worker owns the hold now
    return;
  }
  if (type == "control_cancel_request") {
    const std::string id = str_or(j, "request_id");
    std::scoped_lock lk(work_mu_);
    auto it = inflight_.find(id);
    if (it != inflight_.end()) *it->second = true;
    return;
  }
  if (type == "transcript_mirror") return;
  {
    std::scoped_lock lk(ev_mu_);
    events_.push_back(json(j));
    if (events_.size() > kMaxQueuedEvents) events_.pop_front();
  }
  ev_cv_.notify_all();
}

void ClaudeSession::release_gate() {
  if (--gate_pending_ <= 0) {
    {
      std::scoped_lock lk(gate_mu_);
    }
    gate_cv_.notify_all();
  }
}

void ClaudeSession::reap_workers() {  // work_mu_ held
  for (size_t i = 0; i < workers_.size();) {
    if (*workers_[i].done && workers_[i].thread.joinable()) {
      workers_[i].thread.join();
      workers_.erase(workers_.begin() + static_cast<std::ptrdiff_t>(i));
    } else ++i;
  }
}

EventStatus ClaudeSession::next_event(json& out, double timeout_s) {
  std::unique_lock lk(ev_mu_);
  auto deadline = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                          std::chrono::duration<double>(timeout_s));
  while (events_.empty()) {
    if (closed_) return EventStatus::Closed;
    if (ev_cv_.wait_until(lk, deadline) == std::cv_status::timeout && events_.empty())
      return closed_ ? EventStatus::Closed : EventStatus::Timeout;
  }
  out = std::move(events_.front());
  events_.pop_front();
  return EventStatus::Message;
}

void ClaudeSession::discard_events() {
  std::scoped_lock lk(ev_mu_);
  events_.clear();
}

// ------------------------------------------------------------------------------------------ writing

bool ClaudeSession::write_json(const ordered_json& j) {
  std::string line = j.dump(-1, ' ', false, ordered_json::error_handler_t::replace);
  line.push_back('\n');
  std::scoped_lock lk(write_mu_);
  return proc_ && proc_->write(line);
}

json ClaudeSession::send_control_request(const json& request, double timeout_s) {
  const std::string id = next_request_id();
  auto p = std::make_shared<Pending>();
  {
    std::scoped_lock lk(pending_mu_);
    pending_[id] = p;
  }
  struct Cleanup {
    ClaudeSession* s;
    std::string id;
    ~Cleanup() {
      std::scoped_lock lk(s->pending_mu_);
      s->pending_.erase(id);
    }
  } cleanup{this, id};
  if (!write_json({{"type", "control_request"}, {"request_id", id}, {"request", request}}))
    throw ConnectionLost("write to the Claude CLI failed");
  std::unique_lock lk(p->mu);
  if (!p->cv.wait_for(lk, std::chrono::duration<double>(timeout_s), [&] { return p->done; }))
    throw std::runtime_error("control request timeout: " + request.value("subtype", std::string()));
  if (!p->ok) throw ConnectionLost("control request failed: " + p->error);
  return p->payload;
}

void ClaudeSession::send_user(const std::string& text) {
  json msg = {{"type", "user"},
              {"message", {{"role", "user"}, {"content", text}}},
              {"parent_tool_use_id", nullptr},
              {"session_id", "default"},
              {"client_composed", true}};
  if (!write_json(msg)) throw ConnectionLost("write to the Claude CLI failed");
}

void ClaudeSession::interrupt() {
  if (closed_) return;
  const std::string id = next_request_id();
  write_json({{"type", "control_request"}, {"request_id", id}, {"request", {{"subtype", "interrupt"}}}});
}

bool ClaudeSession::set_model(const std::string& model, double timeout_s) {
  try {
    send_control_request({{"subtype", "set_model"}, {"model", model}}, timeout_s);
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool ClaudeSession::interrupt_sync(double timeout_s) {
  try {
    send_control_request({{"subtype", "interrupt"}}, timeout_s);
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

void ClaudeSession::wait_gate_idle() {
  std::unique_lock lk(gate_mu_);
  gate_cv_.wait(lk, [&] { return gate_pending_.load() == 0 || closed_.load(); });
}

// ------------------------------------------------------------------------------------------ control requests from the CLI

void ClaudeSession::handle_control_request(const ordered_json& msg, const std::shared_ptr<std::atomic<bool>>& cancelled) {
  const std::string id = str_or(msg, "request_id");
  ordered_json response;
  try {
    const ordered_json req = msg.contains("request") && msg["request"].is_object() ? msg["request"] : ordered_json::object();
    const std::string subtype = str_or(req, "subtype");
    ordered_json data;
    // A speculative turn (the owner may still be talking): a tool request waits here, before the risk gate and before any
    // tool, until the turn is confirmed (then it goes on unchanged) or thrown away (then it is denied).
    const bool is_tool_request =
        subtype == "hook_callback" || subtype == "can_use_tool" ||
        (subtype == "mcp_message" && req.contains("message") && req["message"].is_object() &&
         req["message"].value("method", std::string()) == "tools/call");
    const auto t_start = std::chrono::steady_clock::now();
    auto ms_since_start = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_start).count(); };
    double held_ms = 0;
    if (opts_.hold && is_tool_request && !opts_.hold->wait_allowed(closing_)) {
      data = held_denial(subtype, req);
    } else {
      held_ms = ms_since_start();  // time spent waiting in the speculative / continuation hold
      if (subtype == "hook_callback") data = handle_hook_callback(req, cancelled);
      else if (subtype == "can_use_tool") data = handle_can_use_tool(req, cancelled);
      else if (subtype == "mcp_message") data = handle_mcp_message(req);
      else throw std::runtime_error("Unsupported control request subtype: " + subtype);
    }
    if (is_tool_request) log_debug("brain", "tool request {}: held {:.0f} ms, handled {:.0f} ms", subtype, held_ms, ms_since_start() - held_ms);
    response = {{"type", "control_response"}, {"response", {{"subtype", "success"}, {"request_id", id}, {"response", data}}}};
  } catch (const std::exception& e) {
    response = {{"type", "control_response"}, {"response", {{"subtype", "error"}, {"request_id", id}, {"error", e.what()}}}};
  }
  if (*cancelled) return;  // the CLI abandoned this request
  write_json(response);
}

ordered_json ClaudeSession::held_denial(const std::string& subtype, const ordered_json& req) {
  const std::string why = "Not run: the request was still being heard and was set aside.";
  if (subtype == "hook_callback")
    return {{"hookSpecificOutput", {{"hookEventName", "PreToolUse"}, {"permissionDecision", "deny"}, {"permissionDecisionReason", why}}}};
  if (subtype == "can_use_tool") return {{"behavior", "deny"}, {"message", why}};
  ordered_json id = nullptr;
  if (req.contains("message") && req["message"].is_object() && req["message"].contains("id")) id = req["message"]["id"];
  ordered_json content = ordered_json::array();
  content.push_back({{"type", "text"}, {"text", why}});
  return {{"mcp_response", {{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"content", content}, {"isError", true}}}}}};
}

AuthDecision ClaudeSession::authorize_fail_closed(const std::string& name, const ordered_json& input,
                                                  const std::shared_ptr<std::atomic<bool>>& cancelled) {
  struct State {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false, failed = false;
    AuthDecision decision;
  };
  auto st = std::make_shared<State>();
  std::thread([st, a = authorizer_, name, input] {
    AuthDecision d;
    bool failed = false;
    try {
      d = a->authorize(name, input);
    } catch (...) {
      failed = true;
    }
    {
      std::scoped_lock lk(st->mu);
      st->decision = std::move(d);
      st->failed = failed;
      st->done = true;
    }
    st->cv.notify_all();
  }).detach();

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                                std::chrono::duration<double>(opts_.gate_timeout_s));
  std::unique_lock lk(st->mu);
  while (!st->done) {
    const bool gone = closing_ || (cancelled && *cancelled);
    if (gone || std::chrono::steady_clock::now() >= deadline) {
      log_error("brain", "risk gate did not answer in time (or the request was cancelled / the session closed); denying {}", name);
      // The detached authorization may be in the middle of a spoken confirmation nobody waits for any more: end it now.
      try {
        authorizer_->cancel_pending();
      } catch (...) {
      }
      return AuthDecision{false, kMsgGateError, std::nullopt};
    }
    st->cv.wait_for(lk, 200ms);
  }
  if (st->failed) {
    log_error("brain", "risk gate raised an exception for tool {}; denying", name);
    return AuthDecision{false, kMsgGateError, std::nullopt};
  }
  AuthDecision d = st->decision;
  if (!d.allow && d.message.empty()) d.message = kMsgGateDenied;
  return d;
}

std::optional<ordered_json> ClaudeSession::pinned_input(const std::string& name, const ordered_json& original, const AuthDecision& d) {
  const std::string lname = lower_ascii(name);
  ordered_json base = d.updated_input.value_or(original);
  if ((lname == "bash" || lname == "powershell") && base.is_object() && base.contains("command") && base["command"].is_string()) {
    std::string command = base["command"].get<std::string>();
    if (command.find_first_not_of(" \t\r\n\f\v") != std::string::npos) {
      std::string home = authorizer_->home_dir();
      if (home.empty()) home = opts_.pin_home;
      if (!home.empty()) {
        base["command"] = pin_command(name, command, home);
        return base;
      }
    }
  }
  return d.updated_input;
}

ordered_json ClaudeSession::handle_hook_callback(const ordered_json& req, const std::shared_ptr<std::atomic<bool>>& cancelled) {
  const std::string cb = req.value("callback_id", std::string());
  if (cb != "hook_0") throw std::runtime_error("No hook callback found for ID: " + cb);
  const ordered_json input = req.contains("input") && req["input"].is_object() ? req["input"] : ordered_json::object();
  const std::string name = input.value("tool_name", std::string());
  ordered_json tool_input = input.contains("tool_input") && input["tool_input"].is_object() ? input["tool_input"] : ordered_json::object();
  AuthDecision d = authorize_fail_closed(name, tool_input, cancelled);
  ordered_json out = {{"hookEventName", "PreToolUse"}, {"permissionDecision", d.allow ? "allow" : "deny"}};
  if (!d.message.empty()) out["permissionDecisionReason"] = d.message;
  if (d.allow) {
    if (auto pinned = pinned_input(name, tool_input, d)) out["updatedInput"] = *pinned;
  }
  return {{"hookSpecificOutput", out}};
}

ordered_json ClaudeSession::handle_can_use_tool(const ordered_json& req, const std::shared_ptr<std::atomic<bool>>& cancelled) {
  const std::string name = req.value("tool_name", std::string());
  ordered_json input = req.contains("input") && req["input"].is_object() ? req["input"] : ordered_json::object();
  AuthDecision d = authorize_fail_closed(name, input, cancelled);
  if (d.allow) {
    auto pinned = pinned_input(name, input, d);
    return {{"behavior", "allow"}, {"updatedInput", pinned ? *pinned : input}};
  }
  return {{"behavior", "deny"}, {"message", d.message.empty() ? std::string(kMsgGateDenied) : d.message}};
}

ordered_json ClaudeSession::handle_mcp_message(const ordered_json& req) {
  const std::string server = req.value("server_name", std::string());
  if (server.empty() || !req.contains("message") || !req["message"].is_object())
    throw std::runtime_error("Missing server_name or message for MCP request");
  const json message = req["message"];  // MCP tool arguments: key order does not matter here
  json id = message.contains("id") ? message["id"] : json(nullptr);
  if (server != opts_.mcp_server_name)
    return {{"mcp_response", jsonrpc_error(id, -32601, "Server '" + server + "' not found")}};
  json resp;
  try {
    resp = mcp_dispatch(message);
  } catch (const std::exception& e) {
    resp = jsonrpc_error(id, -32603, e.what());
  }
  if (resp.is_null()) resp = {{"jsonrpc", "2.0"}, {"result", json::object()}};  // notification: just acknowledge
  return {{"mcp_response", resp}};
}

json ClaudeSession::mcp_dispatch(const json& message) {
  const std::string method = message.value("method", std::string());
  const bool has_id = message.contains("id");
  const json id = has_id ? message["id"] : json(nullptr);
  auto ok = [&](json result) { return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}}; };
  if (!has_id) return nullptr;  // notifications (notifications/initialized, notifications/cancelled, ...) and responses
  if (method == "initialize") {
    std::string version = "2025-06-18";
    if (message.contains("params") && message["params"].is_object() && message["params"].contains("protocolVersion") &&
        message["params"]["protocolVersion"].is_string())
      version = message["params"]["protocolVersion"].get<std::string>();
    return ok({{"protocolVersion", version},
               {"capabilities", {{"tools", {{"listChanged", false}}}}},
               {"serverInfo", {{"name", opts_.mcp_server_name}, {"version", "1.0.0"}}}});
  }
  if (method == "ping") return ok(json::object());
  if (method == "tools/list") {
    json list = json::array();
    for (const auto& t : tools_->list())
      list.push_back({{"name", t.name}, {"description", t.description}, {"inputSchema", t.input_schema}});
    return ok({{"tools", list}});
  }
  if (method == "tools/call") {
    const json params = message.contains("params") && message["params"].is_object() ? message["params"] : json::object();
    const std::string name = params.value("name", std::string());
    json args = params.contains("arguments") && params["arguments"].is_object() ? params["arguments"] : json::object();
    ToolResult r;
    try {
      r = tools_->call(name, args);
    } catch (const std::exception&) {
      r = ToolResult{"The tool failed.", true};
    }
    json content = json::array({{{"type", "text"}, {"text", r.text}}});
    for (const auto& im : r.images)
      content.push_back({{"type", "image"}, {"data", im.data_base64}, {"mimeType", im.mime_type}});
    return ok({{"content", content}, {"isError", r.is_error}});
  }
  return jsonrpc_error(id, -32601, "Method not found");
}

}  // namespace max::brain
