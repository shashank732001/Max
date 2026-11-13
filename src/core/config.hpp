// maxcore: configuration compatible with the Python config.py / config.toml (TOML deep-merged over defaults).
#pragma once
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace max {

using Json = nlohmann::json;

struct ConfigError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

/// The built-in defaults (identical to config.py DEFAULTS).
Json config_defaults();
/// Recursive merge of `over` onto `base` (objects merge, everything else replaces).
Json deep_merge(const Json& base, const Json& over);
/// Parse a TOML document into JSON (dates become strings).  Throws ConfigError on malformed input.
Json toml_to_json(std::string_view toml_text);

/// Load `path` over the defaults.  A missing file yields the defaults.  The result carries "_root", the folder
/// that relative paths are resolved against (the file's folder).  `default_root` is used when the file is missing.
Json load_config(const std::filesystem::path& path, const std::filesystem::path& default_root = {});

std::filesystem::path config_root(const Json& cfg);
/// Resolve `value` against the config root ("~" expands to the user profile; absolute paths pass through).
std::filesystem::path resolve_path(const Json& cfg, std::string_view value);
std::filesystem::path data_dir(const Json& cfg);

/// cfg[name] if it is an object, else an empty object (like audio_io.section).
Json section(const Json& cfg, const char* name);

}  // namespace max
