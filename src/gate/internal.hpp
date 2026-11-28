// maxgate: internal declarations shared by the rule-family files (mirrors the section order of riskgate.py).
#pragma once
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "gate/pylib.hpp"
#include "gate/pyre.hpp"
#include "gate/types.hpp"

namespace max::gate {

// ---------------------------------------------------------------- paths.cpp  (B2 path normalisation, B3 path classes)
struct Roots {
  std::string home, max_root, data, tests, models, python_base, appdata, localappdata, programdata, windir, pf, pf86,
      sysdrive, temp;
  std::vector<std::string> self_roots;  // C++ only: PolicyContext::self_roots, normalised
  bool deny_audit_read = false;         // C++ only: PolicyContext::deny_audit_read
  bool deny_data_reach = false;         // C++ only: PolicyContext::deny_data_reach
  bool operator==(const Roots&) const = default;
};

std::string n(std::string_view path);                       // _n
bool under(std::string_view p, std::string_view root);      // _under
Roots roots_of(const PolicyContext& ctx);                   // _roots

struct NormPath {
  std::optional<std::string> path;
  std::set<std::string> flags;
  std::optional<std::string> cls;   // "P-DEVICE" | "P-UNC"
  std::optional<std::string> wild;
  bool operator==(const NormPath&) const = default;
};

std::pair<std::string, std::set<std::string>> expand(const std::string& s, const PolicyContext& ctx);   // _expand
std::pair<std::string, std::set<std::string>> clean_components(const std::string& path, bool keep_wild);  // _clean_components
std::vector<NormPath> norm_paths(const std::string& raw, const PolicyContext& ctx, const std::vector<std::string>* cwds = nullptr);
NormPath norm_path(const std::string& raw, const PolicyContext& ctx, const std::vector<std::string>* cwds = nullptr);

std::pair<int, std::string> classify_one(const std::string& p, const std::optional<std::string>& cls_flag, const std::string& mode,
                                         const Roots& r, bool shell, std::optional<bool> exists, bool edit);
const std::vector<std::string>& wild_reps(const Roots& r);
const std::vector<std::string>& denied_reps(const Roots& r);
/// C++ only (deny_data_reach): the protected files inside Max's data folder(s) (what a wildcard / recursive search could reach).
std::vector<std::string> data_file_reps(const Roots& r);
/// C++ only (deny_data_reach): `$d\vault.key`-style text (a `$` somewhere, ends in a protected file name).
bool var_path_names_vault(const std::string& raw);
bool wild_match(const std::string& pattern, const std::string& path, bool cross);
bool is_download_dir(const std::string& p, const Roots& r);

struct FactTables {
  std::map<std::string, std::string> real;
  std::map<std::string, bool> exists;
};
FactTables real_lookup(const Json* facts);

struct Result {
  int tier = ALLOW;
  std::string cls = "P-OTHER";
  std::optional<std::string> shown;
  std::vector<std::string> rules;
};
Result classify_raw(const std::string& raw, const std::string& mode, const PolicyContext& ctx, const Roots& r,
                    const std::vector<std::string>* cwds, const Json* facts, bool shell, bool edit = false,
                    std::vector<std::string>* seen = nullptr, bool cross = false, bool reps = true);

extern const std::map<std::string, std::string> CLASS_TEXT;

// ---------------------------------------------------------------- text.cpp  (spoken helpers, URL rule, answers, audit)
/// vault.scrub: registered secrets (maxcore registry) followed by the pattern rules, applied with the PCRE2 engine.
std::string scrub(const std::string& text);
std::string strip_ctl(const std::string& text);
std::string speak_path(const std::optional<std::string>& path, const PolicyContext& ctx);
std::string shorten(const std::string& text, size_t limit = 60);
std::string limit_words(const std::string& text, size_t max_words = 25, size_t max_chars = 160);
std::vector<Hit> url_hits(const std::string& url);
std::optional<std::string> url_problem(const std::string& url, const std::string& scheme, const std::string& host, bool userinfo,
                                       const std::string& path, const std::string& query);
bool exfil_url(const std::string& url);

std::vector<std::string> normalise_answer(const std::string& answer);       // _normalise
bool has_no_term(const std::vector<std::string>& words);                      // _has_no_term
std::string classify_answer(const std::string& answer, const std::string& prompt = "", const std::string& retry_prompt = "");
bool challenge_matches(const std::string& answer, const std::string& challenge, const std::string& prompt = "",
                       const std::string& retry_prompt = "");
/// C++ only (GateCallbacks::lenient_answers): called when classify_answer / challenge_matches found nothing clear.
std::string classify_answer_lenient(const std::string& answer, const std::string& prompt = "", const std::string& retry_prompt = "");
bool challenge_matches_lenient(const std::string& answer, const std::string& challenge, const std::string& prompt = "",
                               const std::string& retry_prompt = "");
std::string prompt_key(const std::string& prompt);
std::string declined_message(const std::string& reply);   // RiskGate._declined_message
bool tok_match(const std::string& tok, const std::string& word);

std::string canonical(const std::string& tool, const Json& inp);              // _canonical
std::string placeholder_challenge(const std::string& tool, const Json& inp);  // _placeholder_challenge
Json redact_input(const std::string& tool, const Json& value, const std::string& key = "", int depth = 0);
std::string hash_text(const Json& value);
std::string sha256_hex(std::string_view data);
std::string json_dumps_sorted(const Json& v);                                 // json.dumps(sort_keys=True)
std::string json_dumps(const Json& v);  // json.dumps(v): ASCII-only, insertion order; lone surrogates survive as \udXXX (use this, not nlohmann dump(), for gate Json)
/// json.loads for tool inputs: like nlohmann parse, but an integer literal outside 64 bits is kept exactly (as a binary
/// value with subtype 0x42 holding the digits) because Python ints are unbounded and the audit hash prints them.
Json parse_python_json(std::string_view text);

extern const std::vector<std::string> WORDS;
extern const char* const MSG_DENY;
extern const char* const MSG_DECLINED;
extern const char* const MSG_TIMEOUT;
extern const char* const MSG_ERROR;


// ---------------------------------------------------------------- tokenizer.cpp  (B5 shell vocabulary: views, tokens)
struct Tok {
  std::string text;
  bool quoted = false;
  int gid = 0;
  std::optional<std::string> whole;  // a quoted token that held whitespace: the unsplit text (set on its first word only)
  bool operator==(const Tok&) const = default;
};

struct Views { std::string a, b; bool hidden = false; };
Views views(const std::string& cmd);                 // _views     (lower-cased)
Views views_raw(const std::string& cmd);             // _views_raw (case preserved)
std::string strip_inner_backslash(const std::string& text);
bool quotes_balanced(const std::string& text);
std::vector<Tok> tokenize(const std::string& seg);
std::vector<Tok> split_glued(std::vector<Tok> toks);
std::vector<Tok> drop_commit_message(const std::vector<Tok>& toks);
std::string canon(const std::string& tok);
bool is_flag(const std::string& tok, const std::string& cmd = "");
bool path_like(const std::string& tok);
std::optional<std::string> flag_value(const std::string& tok);
bool is_relative(const std::string& raw);
std::vector<std::string> pieces(const std::string& tok);

// ---------------------------------------------------------------- vocab.cpp  (the frozensets of the shell vocabulary, B5)
using StrSet = std::set<std::string>;
namespace vocab {
extern const StrSet kDelete, kWrite, kMkdir, kKill, kReg, kDl, kExecdyn, kInterp, kLolbin, kStart, kTaskcmd, kSvcCmds, kPowerCmds, kCd,
    kShellCFlags, kData, kDataReaders, kUnixCmds, kSlashCmds, kAllowlist, kForeachCmds, kEnumCmds, kReaders, kListing, kArchivers,
    kFileReaders, kFileCmds, kCopyEnum, kAlwaysRecursive, kPipeMeta, kKnownExtra, kFamilyWords, kPsValueFlags, kStartValueFlags,
    kScSubs, kSensitiveProcs, kKnown;
}  // namespace vocab
extern const char* const RECURSE_RX;   // _RECURSE_RX
extern const char* const DEPTH_RX;     // _DEPTH_RX
extern const char* const FORCE_RX;     // _FORCE_RX
extern const char* const MEMBERNAME_RX;  // _MEMBERNAME

}  // namespace max::gate
