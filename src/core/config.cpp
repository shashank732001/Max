#include "core/config.hpp"

#include <cstdlib>
#include <fstream>
#include <sstream>

#include <toml++/toml.hpp>

#include "core/util.hpp"

namespace max {

Json config_defaults() {
  Json j = Json::parse(R"({
    "audio": {}, "wake": {}, "stt": {}, "tts": {},
    "brain": {
      "model": "claude-sonnet-5-5", "cheap_model": "claude-haiku-5-5", "cwd": "", "cli_path": "",
      "turn_timeout_s": 240.0, "summarize_timeout_s": 90.0, "max_turns": 30, "effort": "low", "thinking": "disabled",
      "tools": ["Bash","PowerShell","Read","Write","Edit","MultiEdit","NotebookEdit","Glob","Grep","WebSearch","WebFetch","TodoWrite"],
      "require_subscription": true, "gate_timeout_s": 300.0
    },
    "memory": {"data_dir": "data"},
    "gate": {"profile": "relaxed", "allow_security_changes": false, "extra_confirm_tools": [], "require_console_for_repeat": false},
    "app": {
      "followup_window_s": 20.0, "listen_timeout_s": 8.0,
      "ack_phrases": ["Yeah?", "Mm-hm?", "What's up?", "Yes?", "I'm here."],
      "progress_phrases": ["One sec, on it.", "On it, give me a moment.", "Working on it.", "Hang on, almost there."],
      "progress_after_s": 4.0, "chimes": false, "log_file": "data/max.log", "log_max_bytes": 1000000, "log_backups": 3,
      "log_level": "INFO", "log_turn_chars": 120, "barge_in": true, "barge_in_sensitivity": "normal", "ack_chime": true
    }
  })");
  return j;
}

Json deep_merge(const Json& base, const Json& over) {
  Json merged = base;
  for (auto it = over.begin(); it != over.end(); ++it) {
    if (it->is_object() && merged.contains(it.key()) && merged[it.key()].is_object())
      merged[it.key()] = deep_merge(merged[it.key()], *it);
    else
      merged[it.key()] = *it;
  }
  return merged;
}

namespace {
Json node_to_json(const toml::node& n) {
  switch (n.type()) {
    case toml::node_type::table: {
      Json o = Json::object();
      for (auto&& [k, v] : *n.as_table()) o[std::string(k.str())] = node_to_json(v);
      return o;
    }
    case toml::node_type::array: {
      Json a = Json::array();
      for (auto&& v : *n.as_array()) a.push_back(node_to_json(v));
      return a;
    }
    case toml::node_type::string: return n.as_string()->get();
    case toml::node_type::integer: return n.as_integer()->get();
    case toml::node_type::floating_point: return n.as_floating_point()->get();
    case toml::node_type::boolean: return n.as_boolean()->get();
    default: {
      std::ostringstream os;
      os << toml::default_formatter{n};
      return os.str();
    }
  }
}
}  // namespace

Json toml_to_json(std::string_view text) {
  try {
    toml::table t = toml::parse(text);
    return node_to_json(t);
  } catch (const toml::parse_error& e) {
    throw ConfigError(std::string("config file is not valid TOML: ") + std::string(e.description()));
  }
}

Json load_config(const std::filesystem::path& path, const std::filesystem::path& default_root) {
  Json user = Json::object();
  std::error_code ec;
  bool exists = !path.empty() && std::filesystem::is_regular_file(path, ec);
  if (exists) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    try {
      user = toml_to_json(ss.str());
    } catch (const ConfigError& e) {
      throw ConfigError("config file " + narrow(path.wstring()) + ": " + e.what());
    }
  }
  Json cfg = deep_merge(config_defaults(), user);
  std::filesystem::path root = exists ? std::filesystem::weakly_canonical(path, ec).parent_path() : default_root;
  cfg["_root"] = narrow(root.wstring());
  return cfg;
}

std::filesystem::path config_root(const Json& cfg) {
  if (cfg.contains("_root") && cfg["_root"].is_string() && !cfg["_root"].get<std::string>().empty())
    return std::filesystem::path(widen(cfg["_root"].get<std::string>()));
  return std::filesystem::current_path();
}

std::filesystem::path resolve_path(const Json& cfg, std::string_view value) {
  std::wstring w = widen(value);
  if (!w.empty() && w[0] == L'~') {
    const wchar_t* home = _wgetenv(L"USERPROFILE");
    if (home && (w.size() == 1 || w[1] == L'\\' || w[1] == L'/')) w = std::wstring(home) + w.substr(1);
  }
  std::filesystem::path p(w);
  if (p.is_absolute()) return p;
  std::error_code ec;
  auto full = config_root(cfg) / p;
  auto canon = std::filesystem::weakly_canonical(full, ec);
  return ec ? full : canon;
}

std::filesystem::path data_dir(const Json& cfg) {
  return resolve_path(cfg, cfg.at("memory").at("data_dir").get<std::string>());
}

Json section(const Json& cfg, const char* name) {
  if (cfg.is_object() && cfg.contains(name) && cfg[name].is_object()) return cfg[name];
  return Json::object();
}

}  // namespace max
