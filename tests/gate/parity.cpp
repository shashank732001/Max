#include "parity.hpp"

#include <algorithm>
#include <fstream>
#include <functional>
#include <sstream>

#include "gate/assess.hpp"
#include "gate/gate.hpp"
#include "gate/internal.hpp"
#include "gate/relaxed.hpp"
#include "gate/shell.hpp"

namespace max::gate::parity {

namespace {

using Handler = std::function<Json(const Json& a, const std::map<std::string, Json>& ctxs)>;

PolicyContext make_ctx(const Json& d) {
  PolicyContext c;
  c.home = d["home"].get<std::string>();
  c.max_root = d["max_root"].get<std::string>();
  c.cwd = d["cwd"].get<std::string>();
  c.python_base = d["python_base"].get<std::string>();
  for (auto it = d["env"].begin(); it != d["env"].end(); ++it) c.env.emplace_back(it.key(), it->get<std::string>());
  for (const auto& t : d["extra_confirm_tools"]) c.extra_confirm_tools.push_back(t.get<std::string>());
  c.profile = d["profile"].get<std::string>();
  c.allow_security_changes = d["allow_security_changes"].get<bool>();
  return c;
}

PolicyContext ctx_of(const Json& id, const std::map<std::string, Json>& ctxs) { return make_ctx(ctxs.at(id.get<std::string>())); }

Json opt(const std::optional<std::string>& s) { return s ? Json(*s) : Json(nullptr); }
Json strs(const std::vector<std::string>& v) { Json a = Json::array(); for (auto& s : v) a.push_back(s); return a; }
Json strs(const std::set<std::string>& v) { Json a = Json::array(); for (auto& s : v) a.push_back(s); return a; }
std::string S(const Json& j) { return j.get<std::string>(); }

Json hit_json(const Hit& h) {
  return Json::array({h.tier, h.rule, h.summary, h.seg, h.cls, h.mode, opt(h.path), h.tag});
}

Json tok_json(const Tok& t) { return Json::array({t.text, t.quoted, t.gid, opt(t.whole)}); }

std::vector<std::string> cwds_of(const Json& j, bool& present) {
  present = !j.is_null();
  std::vector<std::string> v;
  if (present) for (const auto& c : j) v.push_back(S(c));
  return v;
}

Json ranges_json(const std::function<bool(char32_t)>& pred) {
  Json out = Json::array();
  long long start = -1, prev = -1;
  for (char32_t c = 0; c < 0x110000; ++c) {
    if (c >= 0xD800 && c <= 0xDFFF) continue;
    if (pred(c)) {
      if (start < 0) start = static_cast<long long>(c);
      else if (static_cast<long long>(c) != prev + 1) { out.push_back(Json::array({start, prev})); start = static_cast<long long>(c); }
      prev = static_cast<long long>(c);
    } else if (start >= 0) { out.push_back(Json::array({start, prev})); start = -1; }
  }
  if (start >= 0) out.push_back(Json::array({start, prev}));
  return out;
}

Json diff_json(const std::function<std::string(const std::string&)>& fn) {
  Json out = Json::array();
  for (char32_t c = 0; c < 0x110000; ++c) {
    if (c >= 0xD800 && c <= 0xDFFF) continue;
    std::string ch = py::chr(c), r = fn(ch);
    if (r != ch) out.push_back(Json::array({static_cast<long long>(c), r}));
  }
  return out;
}

bool re_cp(const char* pat, char32_t c) { return py::Regex::get(pat).fullmatch(py::chr(c)).has_value(); }

const std::map<std::string, Handler>& handlers() {
  static const std::map<std::string, Handler> h = [] {
    std::map<std::string, Handler> m;
    // ------------------------------------------------ library behaviours (lib.jsonl)
    m["difflib_ratio"] = [](const Json& a, auto&) { return Json(py::difflib_ratio(S(a[0]), S(a[1]))); };
    m["fnmatchcase"] = [](const Json& a, auto&) { return Json(py::fnmatchcase(S(a[0]), S(a[1]))); };
    m["ntpath_normpath"] = [](const Json& a, auto&) { return Json(py::ntpath::normpath(S(a[0]))); };
    m["ntpath_splitdrive"] = [](const Json& a, auto&) { auto r = py::ntpath::splitdrive(S(a[0])); return Json::array({r.first, r.second}); };
    m["ntpath_dirname"] = [](const Json& a, auto&) { return Json(py::ntpath::dirname(S(a[0]))); };
    m["ntpath_join"] = [](const Json& a, auto&) { return Json(py::ntpath::join(S(a[0]), S(a[1]))); };
    m["ipaddress_private"] = [](const Json& a, auto&) {
      auto ip = py::ip_address(S(a[0]));
      if (!ip) throw py::ValueError("ValueError");
      bool any = false;
      for (const char* b : {"127.0.0.0/8", "10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "169.254.0.0/16", "0.0.0.0/8", "::1/128", "fc00::/7", "fe80::/10"})
        any = any || py::ip_in_network(*ip, b);
      return Json::array({ip->version, any});
    };
    m["urlsplit"] = [](const Json& a, auto&) {
      py::SplitResult r = py::urlsplit(S(a[0]));
      auto host = r.hostname();
      return Json::array({r.scheme, r.netloc, r.path, r.query, r.fragment, opt(host)});
    };
    m["unquote"] = [](const Json& a, auto&) { return Json(py::unquote(S(a[0]))); };
    m["str_lower"] = [](const Json& a, auto&) { return Json(py::lower(S(a[0]))); };
    m["str_upper"] = [](const Json& a, auto&) { return Json(py::upper(S(a[0]))); };
    m["str_casefold"] = [](const Json& a, auto&) { return Json(py::casefold(S(a[0]))); };
    m["nfkc"] = [](const Json& a, auto&) { return Json(py::nfkc(S(a[0]))); };
    m["split"] = [](const Json& a, auto&) { return strs(py::split_ws(S(a[0]))); };
    m["strip"] = [](const Json& a, auto&) { return Json(py::strip(S(a[0]))); };
    m["isprintable"] = [](const Json& a, auto&) { return Json(py::isprintable(S(a[0]))); };
    m["json_dumps_sorted"] = [](const Json& a, auto&) { return Json(json_dumps_sorted(a[0])); };
    m["re_i_match"] = [](const Json& a, auto&) {
      const py::Regex rx(py::re_escape(S(a[0])), py::RE_I);
      std::string out;
      for (char32_t q : py::decode(S(a[1]))) out += rx.fullmatch(py::chr(q)) ? '1' : '0';
      return Json(out);
    };
    m["cp_isprintable"] = [](const Json&, auto&) { return ranges_json([](char32_t c) { return py::isprintable(py::chr(c)); }); };
    m["cp_isspace"] = [](const Json&, auto&) { return ranges_json([](char32_t c) { return py::isspace_cp(c); }); };
    m["cp_re_w"] = [](const Json&, auto&) { return ranges_json([](char32_t c) { return re_cp(R"(\w)", c); }); };
    m["cp_re_d"] = [](const Json&, auto&) { return ranges_json([](char32_t c) { return re_cp(R"(\d)", c); }); };
    m["cp_re_s"] = [](const Json&, auto&) { return ranges_json([](char32_t c) { return re_cp(R"(\s)", c); }); };
    m["cp_lower_diff"] = [](const Json&, auto&) { return diff_json([](const std::string& s) { return py::lower(s); }); };
    m["cp_casefold_diff"] = [](const Json&, auto&) { return diff_json([](const std::string& s) { return py::casefold(s); }); };
    m["cp_nfkc_diff"] = [](const Json&, auto&) { return diff_json([](const std::string& s) { return py::nfkc(s); }); };

    // ------------------------------------------------ path layer
    m["n"] = [](const Json& a, auto&) { return Json(n(S(a[0]))); };
    m["under"] = [](const Json& a, auto&) { return Json(under(S(a[0]), S(a[1]))); };
    m["roots"] = [](const Json& a, auto& c) {
      Roots r = roots_of(ctx_of(a[0], c));
      return strs(std::vector<std::string>{r.home, r.max_root, r.data, r.tests, r.models, r.python_base, r.appdata, r.localappdata,
                                           r.programdata, r.windir, r.pf, r.pf86, r.sysdrive, r.temp});
    };
    m["expand"] = [](const Json& a, auto& c) { auto r = expand(S(a[0]), ctx_of(a[1], c)); return Json::array({r.first, strs(r.second)}); };
    m["clean_components"] = [](const Json& a, auto&) {
      auto r = clean_components(S(a[0]), a[1].get<bool>());
      return Json::array({r.first, strs(r.second)});
    };
    m["norm_paths"] = [](const Json& a, auto& c) {
      bool present;
      auto cw = cwds_of(a[2], present);
      Json out = Json::array();
      for (const NormPath& np : norm_paths(S(a[0]), ctx_of(a[1], c), present ? &cw : nullptr))
        out.push_back(Json::array({opt(np.path), strs(np.flags), opt(np.cls), opt(np.wild)}));
      return out;
    };
    m["classify_one"] = [](const Json& a, auto& c) {
      Roots r = roots_of(ctx_of(a[3], c));
      std::optional<std::string> flag = a[1].is_null() ? std::nullopt : std::optional<std::string>(S(a[1]));
      std::optional<bool> ex = a[5].is_null() ? std::nullopt : std::optional<bool>(a[5].get<bool>());
      auto res = classify_one(S(a[0]), flag, S(a[2]), r, a[4].get<bool>(), ex, a[6].get<bool>());
      return Json::array({res.first, res.second});
    };
    m["classify_raw"] = [](const Json& a, auto& c) {
      PolicyContext ctx = ctx_of(a[2], c);
      bool present;
      auto cw = cwds_of(a[3], present);
      std::vector<std::string> seen;
      Result res = classify_raw(S(a[0]), S(a[1]), ctx, roots_of(ctx), present ? &cw : nullptr, a[4].is_null() ? nullptr : &a[4],
                                a[5].get<bool>(), a[6].get<bool>(), &seen, a[7].get<bool>(), a[8].get<bool>());
      return Json::array({res.tier, res.cls, opt(res.shown), strs(res.rules), strs(seen)});
    };
    m["wild_match"] = [](const Json& a, auto&) { return Json(wild_match(S(a[0]), S(a[1]), a[2].get<bool>())); };
    m["speak_path"] = [](const Json& a, auto& c) {
      return Json(speak_path(a[0].is_null() ? std::nullopt : std::optional<std::string>(S(a[0])), ctx_of(a[1], c)));
    };
    m["strip_ctl"] = [](const Json& a, auto&) { return Json(strip_ctl(S(a[0]))); };
    m["shorten"] = [](const Json& a, auto&) { return Json(shorten(S(a[0]), a[1].get<size_t>())); };
    m["limit_words"] = [](const Json& a, auto&) { return Json(limit_words(S(a[0]))); };

    // ------------------------------------------------ tokenizer layer
    m["views"] = [](const Json& a, auto&) { auto v = views(S(a[0])); return Json::array({v.a, v.b, v.hidden}); };
    m["views_raw"] = [](const Json& a, auto&) { auto v = views_raw(S(a[0])); return Json::array({v.a, v.b, v.hidden}); };
    m["quotes_balanced"] = [](const Json& a, auto&) { return Json(quotes_balanced(S(a[0]))); };
    m["strip_inner_backslash"] = [](const Json& a, auto&) { return Json(strip_inner_backslash(S(a[0]))); };
    m["tokenize"] = [](const Json& a, auto&) { Json o = Json::array(); for (auto& t : tokenize(S(a[0]))) o.push_back(tok_json(t)); return o; };
    m["drop_commit_message"] = [](const Json& a, auto&) {
      Json o = Json::array();
      for (auto& t : drop_commit_message(tokenize(S(a[0])))) o.push_back(tok_json(t));
      return o;
    };
    m["canon"] = [](const Json& a, auto&) { return Json(canon(S(a[0]))); };
    m["path_like"] = [](const Json& a, auto&) { return Json(path_like(S(a[0]))); };
    m["flag_value"] = [](const Json& a, auto&) { return opt(flag_value(S(a[0]))); };
    m["is_relative"] = [](const Json& a, auto&) { return Json(is_relative(S(a[0]))); };
    m["pieces"] = [](const Json& a, auto&) { return strs(pieces(S(a[0]))); };
    m["is_flag"] = [](const Json& a, auto&) { return Json(is_flag(S(a[0]), S(a[1]))); };
    m["fullmatch_rx"] = [](const Json& a, auto&) {
      const std::string name = S(a[0]);
      const char* pat = name == "_RECURSE_RX" ? RECURSE_RX : name == "_DEPTH_RX" ? DEPTH_RX : name == "_FORCE_RX" ? FORCE_RX : MEMBERNAME_RX;
      return Json(py::Regex::get(pat).fullmatch(S(a[1])).has_value());
    };

    // ------------------------------------------------ URL / answers / audit
    m["url_hits"] = [](const Json& a, auto&) { Json o = Json::array(); for (auto& h : url_hits(S(a[0]))) o.push_back(hit_json(h)); return o; };
    m["exfil_url"] = [](const Json& a, auto&) { return Json(exfil_url(S(a[0]))); };
    m["url_problem"] = [](const Json& a, auto&) {
      auto r = url_problem(S(a[0]), S(a[1]), S(a[2]), a[3].get<bool>(), S(a[4]), S(a[5]));
      return opt(r);
    };
    m["normalise"] = [](const Json& a, auto&) { return strs(normalise_answer(S(a[0]))); };
    m["has_no_term"] = [](const Json& a, auto&) { return Json(has_no_term(normalise_answer(S(a[0])))); };
    m["classify_answer"] = [](const Json& a, auto&) { return Json(classify_answer(S(a[0]), S(a[1]), S(a[2]))); };
    m["challenge_matches"] = [](const Json& a, auto&) { return Json(challenge_matches(S(a[0]), S(a[1]), S(a[2]), S(a[3]))); };
    m["prompt_key"] = [](const Json& a, auto&) { return Json(prompt_key(S(a[0]))); };
    m["tok_match"] = [](const Json& a, auto&) { return Json(tok_match(S(a[0]), S(a[1]))); };
    m["canonical"] = [](const Json& a, auto&) { return Json(canonical(S(a[0]), a[1])); };
    m["placeholder_challenge"] = [](const Json& a, auto&) { return Json(placeholder_challenge(S(a[0]), a[1])); };
    m["redact_input"] = [](const Json& a, auto&) { return redact_input(S(a[0]), a[1]); };
    m["hash_text"] = [](const Json& a, auto&) { return Json(hash_text(a[0])); };
    // ------------------------------------------------ shell layer / assess pieces
    m["segments"] = [](const Json& a, auto& c) {
      PolicyContext ctx = ctx_of(a[1], c);
      Roots r = roots_of(ctx);
      Shell sh(ctx, r, nullptr, "");
      static const py::Regex& redir = py::Regex::get(R"(>&\d)");
      std::string text = py::replace(redir.sub(views(S(a[0])).a, " "), "&>", ">");
      std::vector<Seg> segs = sh.segments(text);
      Json js = Json::array();
      for (const Seg& s : segs) {
        Json toks = Json::array();
        for (const Tok& t : s.toks) toks.push_back(tok_json(t));
        js.push_back(Json::array({s.text, s.sep, s.own, s.cmd ? Json(*s.cmd) : Json(nullptr), toks, s.data, s.raw_sep, s.next_sep}));
      }
      Json out = Json::object();
      out["segs"] = js;
      out["tail"] = sh.tail;
      out["cwds"] = strs(sh.cwds);
      out["unknown_cwd"] = sh.unknown_cwd;
      return out;
    };
    m["shell_hits"] = [](const Json& a, auto& c) {
      PolicyContext ctx = ctx_of(a[1], c);
      std::vector<std::string> seen;
      auto hits = shell_hits(S(a[0]), ctx, roots_of(ctx), nullptr, &seen);
      Json hs = Json::array();
      for (const Hit& h : hits) hs.push_back(hit_json(h));
      return Json::array({hs, strs(seen)});
    };
    m["extract_paths"] = [](const Json& a, auto& c) { return strs(extract_paths(S(a[0]), a[1], ctx_of(a[2], c))); };
    m["scrub"] = [](const Json& a, auto&) { return Json(scrub(S(a[0]))); };
    m["declined_message"] = [](const Json& a, auto&) { return Json(declined_message(S(a[0]))); };
    m["key_combos"] = [](const Json& a, auto&) {
      Json out = Json::array();
      for (const auto& [mods, key] : key_combos(S(a[0]))) out.push_back(Json::array({strs(mods), key}));
      return out;
    };
    m["encoded_commands"] = [](const Json& a, auto&) { return strs(encoded_commands(S(a[0]))); };
    m["profile_from_config"] = [](const Json& a, auto&) { return Json(profile_from_config(a[0], a[1].get<bool>())); };
    m["taint_source"] = [](const Json& a, auto& c) { return Json(taint_source(S(a[0]), a[1], ctx_of(a[2], c))); };
    m["mcp_words"] = [](const Json& a, auto&) { return strs(mcp_words(S(a[0]))); };
    // json.dumps(json.loads(text)) -- the gate's parser/serialiser against CPython's json module ("ERR" when loads raises)
    m["json_roundtrip"] = [](const Json& a, auto&) {
      try { return Json(json_dumps(parse_python_json(S(a[0])))); } catch (const std::exception&) { return Json("ERR"); }
    };
    return m;
  }();
  return h;
}

std::map<std::string, Json> load_ctxs(const std::filesystem::path& file) {
  std::map<std::string, Json> out;
  std::ifstream in(file, std::ios::binary);
  if (!in) throw std::runtime_error("missing " + file.string());
  Json j = Json::parse(in);
  for (auto it = j.begin(); it != j.end(); ++it) out[it.key()] = *it;
  return out;
}

void note(Report& r, const std::string& fn, const Json& args, const Json& exp, const Json& act, size_t keep, bool unimpl) {
  FnStats& s = r.by_fn[fn];
  ++s.rows;
  ++r.rows;
  if (unimpl) { ++s.unimplemented; ++r.unimplemented; }
  else { ++s.mismatches; ++r.mismatches; }
  if (r.first.size() < keep) r.first.push_back({r.corpus, fn, args, exp, act});
}

}  // namespace

namespace {

Report run_assess(const std::string& corpus, const std::filesystem::path& dir, size_t keep) {
  Report rep;
  rep.corpus = corpus;
  std::map<std::string, Json> ctxs = load_ctxs(dir / "contexts.json");
  std::ifstream in(dir / (corpus + ".jsonl"), std::ios::binary);
  if (!in) throw std::runtime_error("missing corpus file " + (dir / (corpus + ".jsonl")).string());
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    Json row = parse_python_json(line);
    PolicyContext ctx = row.contains("cx") ? make_ctx(row["cx"]) : ctx_of(row["c"], ctxs);  // fuzz/regress rows carry the context inline
    const std::string key = ctx.profile + (ctx.profile == "relaxed" ? (ctx.allow_security_changes ? "+sec" : "") : "");
    const std::string tool = S(row["t"]);
    const Json* facts = row["f"].is_null() ? nullptr : &row["f"];
    std::optional<RelaxState> state;
    if (!row["st"].is_null()) {
      const Json& sj = row["st"];
      RelaxState st;
      st.tainted = sj["tainted"].get<bool>();
      st.taint_src = S(sj["taint_src"]);
      for (const auto& c : sj["created"]) st.created.insert(S(c));
      if (!sj["last_input"].is_null()) st.last_input = std::make_pair(S(sj["last_input"][0]), sj["last_input"][1].get<int64_t>());
      if (!sj["fg"].is_null()) {
        const Json& f = sj["fg"];
        st.fg = Fg{f["hwnd"].get<int64_t>(), S(f["process"]), S(f["title"]), S(f["cls"]), f["pid"].get<int64_t>()};
      }
      for (const auto& d : sj["downloaded"]) st.downloaded.insert(S(d));
      state = st;
    }
    Json act, exp;
    bool unimpl = false, threw = false;
    try {
      if (corpus != "hits") {
        exp = row["e"];
        Verdict v = assess(tool, row["i"], ctx, facts, state ? &*state : nullptr);
        act = Json::array({decision_name(v.decision), strs(v.rules), v.reason, v.spoken_summary, opt(v.challenge)});
      } else {
        exp = row["h"];
        Json hs = Json::array();
        for (const Hit& h : ctx.profile == "relaxed" ? assess_relaxed(tool, row["i"], ctx, facts, state ? &*state : nullptr) : assess_hits(tool, row["i"], ctx, facts)) hs.push_back(hit_json(h));
        act = hs;
      }
    } catch (const NotPorted&) {
      unimpl = true;
    } catch (const std::exception& e) {
      threw = true;
      act = Json::object({{"exc", e.what()}});
    }
    FnStats& st = rep.by_fn[key];
    ++st.rows;
    ++rep.rows;
    if (unimpl) { ++st.unimplemented; ++rep.unimplemented; if (rep.first.size() < keep) rep.first.push_back({corpus, key, row["i"], exp, Json("<not implemented>")}); continue; }
    bool expect_exc = exp.is_string() && py::starts_with(exp.get<std::string>(), "EXC:");
    if (expect_exc ? threw : (!threw && act == exp)) continue;
    ++st.mismatches;
    ++rep.mismatches;
    if (rep.first.size() < keep) rep.first.push_back({corpus, key + " " + tool + " [" + S(row["s"]) + "]", row["i"], exp, act});
  }
  return rep;
}


struct Script {
  double now = 1000.0;
  std::vector<std::string> said, chimes, consoles;
  std::vector<double> listens;
  std::vector<Json> audits, replies;
  bool say_fail = false, audit_fail = false, console_answer = false;
  std::set<std::string> chime_fail;
  Json fg, fs;
  std::vector<std::string> challenge;
  size_t challenge_pos = 0;
};

Json snapshot(const RiskGate& g) {
  const RelaxState& st = g.state();
  Json o = Json::object();
  o["tainted"] = st.tainted;
  o["taint_src"] = st.taint_src;
  o["created"] = strs(st.created);
  o["last_input"] = st.last_input ? Json::array({st.last_input->first, st.last_input->second}) : Json(nullptr);
  o["downloaded"] = strs(st.downloaded);
  o["grants"] = g.grant_count();
  o["approved"] = g.approved_count();
  return o;
}

void run_trace(const Json& tr, Report& rep, size_t keep, Json* acts_out = nullptr) {
  Script sc;
  PolicyContext ctx = make_ctx(tr["ctx"]);
  const Json& cfg = tr["cfg"];
  GateCallbacks cb;
  cb.say = [&](const std::string& t) { if (sc.say_fail) throw std::runtime_error("tts down"); sc.said.push_back(t); };
  cb.listen = [&](double to) -> std::optional<std::string> {
    sc.listens.push_back(to);
    if (sc.replies.empty()) return std::nullopt;
    Json r = sc.replies.front();
    sc.replies.erase(sc.replies.begin());
    if (r.is_object()) {
      if (S(r["raise"]) == "TimeoutError") throw DialogTimeout("timeout");
      throw std::runtime_error("listen failed");
    }
    if (r.is_null()) return std::nullopt;
    return S(r);
  };
  cb.audit = [&](const Json& rec) { if (sc.audit_fail) throw std::runtime_error("disk full"); sc.audits.push_back(rec); };
  if (cfg.value("chime", true)) cb.chime = [&](const std::string& k) { if (sc.chime_fail.count(k)) throw std::runtime_error("unknown chime"); sc.chimes.push_back(k); };
  if (cfg.value("console", false)) cb.console_confirm = [&](const std::string& t) { sc.consoles.push_back(t); return sc.console_answer; };
  if (cfg.value("foreground", false)) cb.foreground = [&]() -> std::optional<Fg> {
    if (sc.fg.is_string()) throw std::runtime_error("no window");
    if (!sc.fg.is_object()) return std::nullopt;
    return Fg{sc.fg["hwnd"].get<int64_t>(), S(sc.fg["process"]), S(sc.fg["title"]), S(sc.fg["cls"]), sc.fg["pid"].get<int64_t>()};
  };
  cb.clock = [&]() { return sc.now; };
  cb.choice = [&]() { if (sc.challenge_pos >= sc.challenge.size()) throw std::runtime_error("StopIteration"); return sc.challenge[sc.challenge_pos++]; };
  cb.resolve_paths = [&](const std::vector<std::string>& paths) {
    Json real = Json::object(), ex = Json::object();
    for (const auto& p : paths) {
      std::string r = p;
      if (sc.fs.contains("real") && sc.fs["real"].contains(p)) r = S(sc.fs["real"][p]);
      real[p] = n(r);
      ex[p] = (sc.fs.contains("exists") && sc.fs["exists"].contains(p)) ? sc.fs["exists"][p].get<bool>() : sc.fs.value("default_exists", true);
    }
    Json out = Json::object();
    out["real"] = real;
    out["exists"] = ex;
    return out;
  };
  RiskGate gate(cb, ctx, cfg.value("timeout", 8.0));
  size_t idx = 0;
  for (const Json& step : tr["steps"]) {
    ++idx;
    const std::string op = S(step["op"]);
    const Json& exp = step["exp"];
    Json act = Json::object();
    try {
      if (op == "set_clock") sc.now = step["t"].get<double>();
      else if (op == "begin_turn") gate.begin_turn();
      else if (op == "clear_grants") gate.clear_grants();
      else if (op == "approved_hwnd") { auto h = gate.approved_hwnd(S(step["tool"]), step["input"]); act["hwnd"] = h ? Json(*h) : Json(nullptr); }
      else if (op == "auth") {
        sc.now += step.value("advance", 0.0);
        sc.replies.assign(step["replies"].begin(), step["replies"].end());
        sc.say_fail = step.value("say_fail", false);
        sc.audit_fail = step.value("audit_fail", false);
        sc.chime_fail.clear();
        if (step.contains("chime_fail")) for (const auto& c : step["chime_fail"]) sc.chime_fail.insert(S(c));
        {  // Python truthiness of the scripted console answer (bool(x))
          const Json cv = step.contains("console") ? step["console"] : Json(nullptr);
          sc.console_answer = cv.is_boolean() ? cv.get<bool>() : cv.is_string() ? !cv.get<std::string>().empty() : cv.is_number() ? cv.get<double>() != 0 : (cv.is_array() || cv.is_object()) ? !cv.empty() : false;
        }
        sc.fg = step.contains("fg") ? step["fg"] : Json(nullptr);
        sc.fs = step.contains("fs") ? step["fs"] : Json::object();
        sc.challenge.clear();
        sc.challenge_pos = 0;
        if (step.contains("challenge")) for (const auto& w : step["challenge"]) sc.challenge.push_back(S(w));
        else sc.challenge = {"falcon", "maple"};
        sc.said.clear(); sc.listens.clear(); sc.audits.clear(); sc.chimes.clear(); sc.consoles.clear();
        auto res = gate.authorize(S(step["tool"]), step["input"]);
        act["allowed"] = res.first;
        act["message"] = res.second;
        act["said"] = strs(sc.said);
        Json ls = Json::array();
        for (double d : sc.listens) ls.push_back(d);
        act["listens"] = ls;
        act["chimes"] = strs(sc.chimes);
        act["consoles"] = strs(sc.consoles);
        Json au = Json::array();
        for (Json a : sc.audits) { a.erase("ts"); au.push_back(a); }
        act["audits"] = au;
      }
    } catch (const std::exception& e) {
      act = Json::object({{"exc", e.what()}});
    }
    act["state"] = snapshot(gate);
    if (acts_out) { acts_out->push_back(act); continue; }
    FnStats& st = rep.by_fn[S(tr["src"])];
    ++st.rows;
    ++rep.rows;
    if (json_dumps_sorted(act) == json_dumps_sorted(exp)) continue;  // gate serialiser: lone surrogates survive, key order irrelevant
    ++st.mismatches;
    ++rep.mismatches;
    if (rep.first.size() < keep) rep.first.push_back({"stateful", S(tr["id"]) + " step " + std::to_string(idx), step, exp, act});
  }
}

Report run_stateful(const std::filesystem::path& dir, size_t keep, const std::string& name = "stateful") {
  Report rep;
  rep.corpus = name;
  std::ifstream in(dir / (name + ".jsonl"), std::ios::binary);
  if (!in) throw std::runtime_error("missing " + name + ".jsonl");
  std::string line;
  while (std::getline(in, line)) if (!line.empty()) run_trace(parse_python_json(line), rep, keep);
  return rep;
}

}  // namespace

Json trace_acts(const Json& trace) {
  Report rep;
  Json acts = Json::array();
  run_trace(trace, rep, 0, &acts);
  return acts;
}

Json assess_row(const Json& row) {
  try {
    PolicyContext ctx = make_ctx(row["cx"]);
    const Json* facts = row["f"].is_null() ? nullptr : &row["f"];
    std::optional<RelaxState> state;
    if (!row["st"].is_null()) {
      const Json& sj = row["st"];
      RelaxState st;
      st.tainted = sj["tainted"].get<bool>();
      st.taint_src = S(sj["taint_src"]);
      for (const auto& c : sj["created"]) st.created.insert(S(c));
      if (!sj["last_input"].is_null()) st.last_input = std::make_pair(S(sj["last_input"][0]), sj["last_input"][1].get<int64_t>());
      if (!sj["fg"].is_null()) {
        const Json& f = sj["fg"];
        st.fg = Fg{f["hwnd"].get<int64_t>(), S(f["process"]), S(f["title"]), S(f["cls"]), f["pid"].get<int64_t>()};
      }
      for (const auto& d : sj["downloaded"]) st.downloaded.insert(S(d));
      state = st;
    }
    Verdict v = assess(S(row["t"]), row["i"], ctx, facts, state ? &*state : nullptr);
    return Json::array({decision_name(v.decision), strs(v.rules), v.reason, v.spoken_summary, opt(v.challenge)});
  } catch (const std::exception& e) {
    return Json::object({{"exc", e.what()}});
  }
}

Report run(const std::string& corpus, const std::filesystem::path& dir, size_t keep) {
  if (corpus == "assess" || corpus == "hits" || corpus == "regress" || corpus == "fuzz") return run_assess(corpus, dir, keep);
  if (corpus == "stateful" || corpus == "regress_traces" || corpus == "fuzz_traces") return run_stateful(dir, keep, corpus);
  Report rep;
  rep.corpus = corpus;
  std::map<std::string, Json> ctxs;
  std::string file = corpus == "lib" ? "lib.jsonl" : corpus == "json" ? "json.jsonl" : "helpers.jsonl";
  if (corpus == "helpers") ctxs = load_ctxs(dir / "helper_contexts.json");
  else if (corpus != "lib" && corpus != "json") throw std::runtime_error("corpus not implemented yet: " + corpus);
  std::ifstream in(dir / file, std::ios::binary);
  if (!in) throw std::runtime_error("missing corpus file " + (dir / file).string());
  const auto& hs = handlers();
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    Json row = parse_python_json(line);
    const std::string fn = row["fn"].get<std::string>();
    const Json& args = row["a"];
    const Json& exp = row["e"];
    auto it = hs.find(fn);
    if (it == hs.end()) { FnStats& s = rep.by_fn[fn]; (void)s; note(rep, fn, args, exp, Json("<not implemented>"), keep, true); continue; }
    Json act;
    bool threw = false;
    try { act = it->second(args, ctxs); } catch (const std::exception& e) { threw = true; act = Json::object({{"exc", e.what()}}); }
    bool expect_exc = exp.is_object() && exp.contains("exc");
    bool ok = expect_exc ? threw : (!threw && act == exp);
    ++rep.by_fn[fn].rows;
    ++rep.rows;
    if (!ok) {
      ++rep.by_fn[fn].mismatches;
      ++rep.mismatches;
      if (rep.first.size() < keep) rep.first.push_back({corpus, fn, args, exp, act});
    }
  }
  return rep;
}

std::string format(const Report& r, size_t max_funcs) {
  std::ostringstream o;
  o << "corpus " << r.corpus << ": rows=" << r.rows << " mismatches=" << r.mismatches << " not-implemented=" << r.unimplemented << "\n";
  size_t shown = 0;
  for (const auto& kv : r.by_fn) {
    if (++shown > max_funcs) break;
    o << "  " << kv.first << ": rows=" << kv.second.rows << " mismatches=" << kv.second.mismatches
      << " not-implemented=" << kv.second.unimplemented << "\n";
  }
  for (const auto& m : r.first) {
    auto cut = [](const Json& j) { std::string s = j.dump(); return s.size() > 400 ? s.substr(0, 400) + "..." : s; };
    o << "MISMATCH " << m.corpus << "/" << m.fn << "\n  args:     " << cut(m.args) << "\n  expected: " << cut(m.expected)
      << "\n  actual:   " << cut(m.actual) << "\n";
  }
  return o.str();
}

}  // namespace max::gate::parity
