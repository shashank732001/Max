// maxgate: the shell classifier (riskgate.py "_Shell", handlers, text rules, _shell_hits).  Declarations.
#pragma once
#include "gate/internal.hpp"

namespace max::gate {

using DelCand = std::vector<std::pair<std::optional<std::string>, std::optional<std::string>>>;  // (path, wildcard path) candidates
using DelGroup = std::vector<DelCand>;                                                            // one delete command

/// Side data collected for the relaxed profile (Python: the `info` dict with keys "del", "git", "gh").
struct ShellInfo {
  std::vector<DelGroup> del;
  std::vector<std::pair<std::string, std::vector<std::string>>> git;
  std::vector<std::vector<std::string>> gh;
  bool operator==(const ShellInfo&) const = default;
};

struct Seg {
  std::string text, sep;
  bool own = false;
  std::optional<std::string> cmd;
  std::vector<Tok> toks;
  bool data = false;
  std::set<int> handled;
  std::string raw_sep;
  std::string next_sep;
  bool mask = false;
  std::string cmd_or_empty() const { return cmd.value_or(""); }
};

class Shell {
 public:
  Shell(const PolicyContext& ctx, const Roots& roots, const Json* facts, std::string danger_text);

  std::vector<Hit> run(const std::string& text);
  std::vector<Seg> segments(const std::string& text);  // _segments (also updates cwds / unknown_cwd / tail)

  // state (public: handlers are free functions, like the Python module-level handlers)
  const PolicyContext& ctx;
  const Roots& r;
  const Json* facts;
  std::string danger;
  std::vector<Hit> hits;
  std::vector<std::string> cwds;
  bool unknown_cwd = false, listing = false, readers = false, cross = false;
  std::vector<std::string> seen;
  bool interp_inline = false, has_dl = false, exec_seen = false, reg_write = false;
  int cur = -1;
  std::string tail;
  ShellInfo info;

  void add(int tier, const std::string& rule, const std::string& summary, const std::string& cls = "", const std::string& mode = "",
           const std::optional<std::string>& path = std::nullopt, const std::string& tag = "");
  Result classify(const std::string& raw, const std::string& mode);
  void path_hit(const Result& res, const std::string& verb, const char* rule = "SH-PATH");
  void classify_tok(const std::string& raw, const std::string& mode, const std::string& verb);

 private:
  static bool is_own(const std::string& body, const std::string& sep);
  static std::optional<std::string> command_word(const std::vector<Tok>& toks, bool strip_assign = false);
  void note_cd(const Seg& seg);
  void apply_cd(const Seg& seg, size_t i, const std::string& word);
  std::string scan_segments(std::vector<Seg>& segs);
  void enum_pipelines(std::vector<Seg>& segs);
  void enum_one(std::vector<Seg>& segs, size_t index, size_t i, const std::string& word, bool readers_);
  static bool reader_follows(const std::vector<Seg>& segs, size_t index);
  void extra_paths(const Seg& seg);
  void data_paths(const Seg& seg);
  void cd_target(const Seg& seg);
  void indirect_read(const Seg& seg);
  void generic_paths(Seg& seg);
  void floor_(const Seg& seg);
  void scan_tokens(Seg& seg);
  void allowlist_conditions(const Seg& seg, const std::string& cmd);
  void scan_text(const std::string& masked);
  void lolbin(const std::string& masked);
  void shutdown(const std::string& masked);
  void net_static(const std::string& masked);
  void redirections(const std::string& text);
};

// helpers shared with the handlers / relaxed profile
std::vector<std::string> joined_texts(const std::vector<Tok>& toks);   // _joined_texts
size_t cmd_index(const Seg& seg);                                       // _cmd_index
std::string reg_text(const std::string& text);                          // _reg_text
std::string T(const std::string& words);                                // _T
extern const std::string REG_SENS_RX, INLINE_DANGER_RX;

struct ShellResult {
  std::vector<Hit> hits;
};
/// _shell_hits: both views, merged, with the OBF-HIDDEN / OBF-DISGUISED bump.
std::vector<Hit> shell_hits(const std::string& command, const PolicyContext& ctx, const Roots& r, const Json* facts,
                            std::vector<std::string>* seen = nullptr, ShellInfo* info = nullptr);

// handlers (shell_rules.cpp)
using Handler = void (*)(Shell&, Seg&, size_t, const std::string&);
Handler find_handler(const std::string& canon_word);
struct TextRule { std::string rule; int tier; const py::Regex* rx; std::string summary; };
const std::vector<TextRule>& text_rules();

}  // namespace max::gate
