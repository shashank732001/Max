#include "memory/memory.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <format>
#include <map>
#include <regex>
#include <set>

#include "core/log.hpp"
#include "core/scrub.hpp"
#include "core/text.hpp"

namespace max {

using ojson = nlohmann::ordered_json;

// ------------------------------------------------------------------------------------------ text helpers

namespace pytext {

static std::u32string to_u32(std::string_view s) {
  std::u32string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    char32_t cp;
    int n;
    if (c < 0x80) { cp = c; n = 1; }
    else if ((c >> 5) == 6) { cp = c & 0x1F; n = 2; }
    else if ((c >> 4) == 14) { cp = c & 0x0F; n = 3; }
    else if ((c >> 3) == 30) { cp = c & 0x07; n = 4; }
    else { out.push_back(0xFFFD); ++i; continue; }
    if (i + static_cast<size_t>(n) > s.size()) { out.push_back(0xFFFD); break; }
    for (int k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + static_cast<size_t>(k)]) & 0x3F);
    out.push_back(cp);
    i += static_cast<size_t>(n);
  }
  return out;
}

static std::string to_utf8(std::u32string_view s) {
  std::string out;
  for (char32_t cp : s) {
    if (cp < 0x80) out.push_back(static_cast<char>(cp));
    else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }
  return out;
}

static bool is_space32(char32_t c) { return c < 0x10000 && text::is_space_char(static_cast<wchar_t>(c)); }

size_t cp_length(std::string_view utf8) {
  size_t n = 0;
  for (unsigned char c : utf8)
    if ((c & 0xC0) != 0x80) ++n;
  return n;
}

std::string truncate(std::string_view text, size_t limit) {
  if (cp_length(text) <= limit) return std::string(text);
  std::u32string u = to_u32(text);
  u.resize(limit - 3);
  while (!u.empty() && is_space32(u.back())) u.pop_back();
  return to_utf8(u) + "...";
}

std::string collapse(std::string_view text) { return narrow(text::collapse_ws(widen(text))); }

std::string casefold(std::string_view text) {
  std::u32string u = to_u32(text), out;
  for (char32_t c : u) {
    if (c == 0xDF) { out += U"ss"; continue; }   // sharp s
    if (c == 0x17F) { out.push_back(U's'); continue; }  // long s
    if (c == 0x3C2) { out.push_back(0x3C3); continue; } // final sigma
    out.push_back(c < 0x10000 ? static_cast<char32_t>(text::lower(static_cast<wchar_t>(c))) : c);
  }
  return to_utf8(out);
}

}  // namespace pytext

// ------------------------------------------------------------------------------------------ time

static long long days_from_civil(long long y, unsigned m, unsigned d) {
  y -= m <= 2;
  const long long era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? static_cast<unsigned>(-3) : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<long long>(doe) - 719468;
}

long long LocalTime::day_number() const {
  return days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
}

LocalTime local_now() {
  std::time_t t = std::time(nullptr);
  std::tm tm{};
  localtime_s(&tm, &t);
  return LocalTime{tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min};
}

static bool is_ymd(long long v) {
  long long y = v / 10000, m = v / 100 % 100, d = v % 100;
  if (v < 0 || y < 1 || y > 9999 || m < 1 || m > 12 || d < 1) return false;
  static const int dim[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  int days = dim[m - 1];
  if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) days = 29;
  return d <= days;
}

static LocalTime from_ymd(int ymd) { return LocalTime{ymd / 10000, ymd / 100 % 100, ymd % 100, 0, 0}; }

static std::string day_label(int ymd) {  // "%a %d %b"
  static const char* wd[] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
  static const char* mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  LocalTime t = from_ymd(ymd);
  long long n = t.day_number();           // 1970-01-01 was a Thursday
  int w = static_cast<int>(((n % 7) + 7 + 3) % 7);  // Monday = 0
  return std::format("{} {:02d} {}", wd[w], t.day, mon[t.month - 1]);
}

static std::string iso_date(int ymd) { return std::format("{:04d}-{:02d}-{:02d}", ymd / 10000, ymd / 100 % 100, ymd % 100); }

// ------------------------------------------------------------------------------------------ constants

static const std::map<std::string, std::string> kCategories = {
    {"g", "general"}, {"p", "person"}, {"r", "preference"}, {"l", "place"}, {"s", "schedule"},
    {"d", "device"},  {"w", "work"},   {"h", "health"},     {"a", "account"}};

static std::string category_code(const std::string& lowered) {
  for (const auto& [code, name] : kCategories)
    if (name == lowered) return code;
  return kCategories.count(lowered) ? lowered : "g";
}

static std::string base36(int n) {
  static const char* digits = "0123456789abcdefghijklmnopqrstuvwxyz";
  std::string out;
  do {
    out.insert(out.begin(), digits[n % 36]);
    n /= 36;
  } while (n > 0);
  return out;
}

static std::string dumps(const ojson& j) { return j.dump(-1, ' ', false, ojson::error_handler_t::replace); }

static bool valid_secret_name(const std::string& n) {
  if (n.empty() || n.size() > 40) return false;
  return std::all_of(n.begin(), n.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; });
}

static bool valid_fact_id(const std::string& s) {
  if (s.size() < 2 || s[0] != 'c') return false;
  return std::all_of(s.begin() + 1, s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z'); });
}

static bool is_int(const ojson& j) { return j.is_number_integer(); }

// ------------------------------------------------------------------------------------------ passphrase

std::string validate_passphrase(std::string_view passphrase, bool dpapi) {
  auto reasons = check_passphrase(passphrase, dpapi);
  if (reasons.empty()) return {};
  std::string joined;
  for (size_t i = 0; i < reasons.size(); ++i) joined += (i ? "; " : "") + reasons[i];
  if (!joined.empty() && joined[0] >= 'a' && joined[0] <= 'z') joined[0] = static_cast<char>(joined[0] - 32);
  return joined +
         ". Choose four random words (for example from a dice-word list) as the passphrase: that is about 51 bits "
         "of randomness and would take a GPU farm thousands of years. A PIN is only acceptable with the Windows "
         "binding on: 8 digits take about 4 days per GPU to brute force, 10 digits about a year.";
}

std::string validate_credential(std::string_view secret, bool dpapi) {
  if (!is_pin(secret)) return validate_passphrase(secret, dpapi);
  auto reasons = check_credential(secret, dpapi);
  std::string joined;
  for (size_t i = 0; i < reasons.size(); ++i) joined += (i ? "; " : "") + reasons[i];
  if (joined.empty()) return {};
  joined[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(joined[0])));
  return joined + ". Pick another PIN (4 to 8 digits), or use a passphrase.";
}

std::vector<std::pair<std::string, std::string>> personal_facts(std::string_view utterance) {
  struct Rule {
    std::regex re;
    const char* category;
    bool capture;  // store group 1 instead of the whole sentence
  };
  auto rx = [](const char* p) { return std::regex(p, std::regex::icase | std::regex::ECMAScript); };
  static const std::vector<Rule> rules = {
      {rx(R"(^\W*(?:please )?(?:remember|don't forget|do not forget|keep in mind|note) (?:that )?(.{4,}))"), "general", true},
      {rx(R"(\bmy name is\b|\bcall me [a-z]|\bi(?: am|'m) (?:called|named)\b)"), "person", false},
      {rx(R"(\bi(?: am|'m) (?:from|an? (?!bit\b|little\b|lot\b|big\b)|\d{1,3} years? old|left.handed|right.handed|allergic|vegan|vegetarian|diabetic|lactose))"),
       "person", false},
      {rx(R"(\bi (?:live|work|study|grew up|was born|moved)\b)"), "person", false},
      {rx(R"(\bmy (?:[a-z']+ ){0,2}(?:name|wife|husband|partner|girlfriend|boyfriend|son|daughter|kids?|children|mom|mother|dad|father|brother|sister|dog|cat|pet|birthday|favou?rite|job|boss|company|team|address|hometown|school|schedule|routine|email|car|laptop)\b[^.!?]*\b(?:is|are|was|were|called|named)\b)"),
       "person", false},
      {rx(R"(\bi (?:really |also |absolutely |do not |don't |just )?(?:like|love|prefer|hate|dislike|enjoy|adore|can't stand|cannot stand)\b(?! (?:that|it|this|those|these|the idea|when you)\b))"),
       "preference", false},
      {rx(R"(\bi (?:always|usually|never|normally|typically|often)\b)"), "schedule", false},
  };
  // Never kept on its own: anything that reads like a credential or a number someone could use (passwords, PINs, door codes,
  // card / account / phone numbers).  Years (19xx, 20xx) and small numbers ("I'm 34") are fine.
  static const std::regex credential = rx(
      R"(\b(?:passwords?|passwd|pwd|passphrases?|pass ?codes?|pins?|cvv|cvc|ssn|social security|iban|routing number|account (?:number|no)|card (?:number|no)|credit card|debit card|api key|secret|tokens?|log ?in|username|user name|one.time)\b)");
  static const std::regex weak_word = rx(R"(\b(?:codes?|combination|key)\b)");
  static const std::regex long_number = rx(R"(\d{4,})");
  static const std::regex year = rx(R"((?:19|20)\d\d)");
  auto sensitive = [&](const std::string& t) {
    if (std::regex_search(t, credential)) return true;
    const auto digits = std::count_if(t.begin(), t.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
    if (digits >= 6 || (digits > 0 && std::regex_search(t, weak_word))) return true;
    for (std::sregex_iterator it(t.begin(), t.end(), long_number), end; it != end; ++it)
      if (!std::regex_match(it->str(), year)) return true;
    return false;
  };
  std::string s(utterance);
  for (size_t p; (p = s.find("\xE2\x80\x99")) != std::string::npos;) s.replace(p, 3, "'");
  std::vector<std::pair<std::string, std::string>> out;
  size_t i = 0;
  while (i < s.size()) {
    size_t e = s.find_first_of(".!?\n", i);
    const bool question = e != std::string::npos && s[e] == '?';
    std::string sentence = pytext::collapse(s.substr(i, e == std::string::npos ? std::string::npos : e - i));
    i = e == std::string::npos ? s.size() : e + 1;
    if (question || sentence.size() < 8 || sentence.size() > 200 || sensitive(sentence)) continue;
    for (const Rule& r : rules) {
      std::smatch m;
      if (!std::regex_search(sentence, m, r.re)) continue;
      out.emplace_back(r.capture ? m[1].str() : "Owner said: " + sentence, r.category);
      break;
    }
  }
  return out;
}

// ------------------------------------------------------------------------------------------ schema validation

static void parse_core(const Bytes& data, int& next_n, std::vector<Fact>& out) {
  auto bad = [] { throw VaultCorrupt("core memory schema invalid"); };
  ojson obj;
  try {
    obj = ojson::parse(data.begin(), data.end());
  } catch (const std::exception&) { bad(); }
  if (!obj.is_array() || obj.size() != 3) bad();
  const auto& ver = obj[0];
  const auto& nn = obj[1];
  const auto& items = obj[2];
  if (!is_int(ver) || ver.get<long long>() != 1 || !is_int(nn) || nn.get<long long>() < 1 || nn.get<long long>() > 2000000000LL) bad();
  if (!items.is_array() || items.size() > static_cast<size_t>(kMaxFacts)) bad();
  std::set<std::string> ids;
  std::vector<Fact> res;
  for (const auto& it : items) {
    if (!it.is_array() || it.size() != 4) bad();
    if (!it[0].is_string() || !it[1].is_string() || !is_int(it[2]) || !it[3].is_string()) bad();
    std::string id = it[0], cat = it[1];
    if (!valid_fact_id(id) || ids.count(id) || !kCategories.count(cat) || !is_ymd(it[2].get<long long>())) bad();
    ids.insert(id);
    res.push_back(Fact{id, cat, it[2].get<int>(), it[3].get<std::string>()});
  }
  next_n = nn.get<int>();
  out = std::move(res);
}

static std::vector<WeekBucket> parse_week(const Bytes& data) {
  auto bad = [] { throw VaultCorrupt("week memory schema invalid"); };
  ojson obj;
  try {
    obj = ojson::parse(data.begin(), data.end());
  } catch (const std::exception&) { bad(); }
  if (!obj.is_array() || obj.size() != 2 || !is_int(obj[0]) || obj[0].get<long long>() != 1 || !obj[1].is_array()) bad();
  std::vector<WeekBucket> res;
  for (const auto& b : obj[1]) {
    if (!b.is_array() || b.size() != 3 || !is_int(b[0]) || !is_ymd(b[0].get<long long>()) || !is_int(b[1]) ||
        !b[2].is_array())
      bad();
    long long flag = b[1].get<long long>();
    if (flag != 0 && flag != 1) bad();
    WeekBucket wb{b[0].get<int>(), static_cast<int>(flag), {}};
    for (const auto& l : b[2]) {
      if (!l.is_string()) bad();
      wb.lines.push_back(l.get<std::string>());
    }
    if (flag == 1 && wb.lines.size() != 1) bad();
    res.push_back(std::move(wb));
  }
  std::stable_sort(res.begin(), res.end(), [](const WeekBucket& a, const WeekBucket& b) { return a.ymd < b.ymd; });
  return res;
}

static ojson parse_secrets(const Bytes& data) {
  auto bad = [] { throw VaultCorrupt("secrets schema invalid"); };
  ojson obj;
  try {
    obj = ojson::parse(data.begin(), data.end());
  } catch (const std::exception&) { bad(); }
  if (!obj.is_object() || obj.size() > static_cast<size_t>(kMaxSecrets)) bad();
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    if (!valid_secret_name(it.key()) || !it.value().is_string()) bad();
    size_t n = pytext::cp_length(it.value().get<std::string>());
    if (n < 1 || n > 4096) bad();
  }
  return obj;
}

static ojson week_json(const std::vector<WeekBucket>& week) {
  ojson buckets = ojson::array();
  for (const auto& b : week) buckets.push_back(ojson::array({b.ymd, b.summary, b.lines}));
  return buckets;
}

static size_t week_dump_size(const std::vector<WeekBucket>& week) {
  return dumps(ojson::array({1, week_json(week)})).size();
}

static Bytes to_bytes(const std::string& s) { return Bytes(s.begin(), s.end()); }

// ------------------------------------------------------------------------------------------ Memory

static VaultOptions with_audit(VaultOptions v, const std::function<void(const ojson&)>& cb) {
  if (cb) {
    v.audit = [cb](const std::string& line) {
      try {
        cb(ojson::parse(line));
      } catch (...) {
      }
    };
  }
  return v;
}

Memory::Memory(std::filesystem::path data_dir, MemoryOptions opts)
    : dir_(std::move(data_dir)),
      clock_(opts.clock ? std::move(opts.clock) : std::function<LocalTime()>(local_now)),
      audit_cb_(opts.audit),
      vault_(dir_, with_audit(std::move(opts.vault), opts.audit)) {
  vault_.on_lock([this] { clear_state(); });
}

Memory::~Memory() = default;

void Memory::create(std::string_view passphrase) {
  std::scoped_lock lk(mu_);
  vault_.create(passphrase, {{"core", to_bytes(dumps(ojson::array({1, 1, ojson::array()})))},
                             {"week", to_bytes(dumps(ojson::array({1, ojson::array()})))},
                             {"secrets", to_bytes("{}")}});
  next_n_ = 1;
  core_.clear();
  week_.clear();
  secrets_ = ojson::object();
}

void Memory::unlock(std::string_view passphrase) {
  std::scoped_lock lk(mu_);
  vault_.unlock(passphrase);
  try {
    load();
  } catch (...) {
    vault_.lock();
    throw;
  }
}

void Memory::change_passphrase(std::string_view old_pass, std::string_view new_pass) {
  vault_.change_passphrase(old_pass, new_pass);
}

void Memory::lock() {
  std::scoped_lock lk(mu_);
  vault_.lock();
  clear_state();
}

void Memory::clear_state() {
  std::scoped_lock lk(mu_);
  core_.clear();
  week_.clear();
  secrets_ = ojson::object();
  next_n_ = 1;
}

void Memory::require() {
  if (!vault_.unlocked()) throw VaultLocked("memory is locked");
}

void Memory::audit(const ojson& rec) {
  try {
    if (audit_cb_) audit_cb_(rec);
    else append_audit(dir_, rec);
  } catch (const std::exception&) {
    log_warn("memory", "memory audit write failed");
  }
}

void Memory::load() {
  auto core = vault_.read("core");
  auto secrets = vault_.read("secrets");
  if (!core || !secrets) throw VaultCorrupt("core or secrets file missing");
  parse_core(*core, next_n_, core_);
  secrets_ = parse_secrets(*secrets);
  for (const auto& [k, v] : secrets_.items()) register_secret(v.get<std::string>());
  week_ = load_week();
}

std::vector<WeekBucket> Memory::load_week() {
  try {
    auto raw = vault_.read("week");
    return raw ? parse_week(*raw) : std::vector<WeekBucket>{};
  } catch (const VaultCorrupt&) {
    LocalTime t = now();
    std::string stamp = std::format("{:04d}{:02d}{:02d}{:02d}{:02d}00", t.year, t.month, t.day, t.hour, t.minute);
    std::error_code ec;
    std::filesystem::rename(dir_ / L"week.mem", dir_ / (L"week.mem.corrupt-" + widen(stamp)), ec);
    if (ec) log_warn("memory", "could not quarantine corrupt week file");
    audit(ojson{{"ev", "week_corrupt"}});
    week_.clear();
    save_week();
    return {};
  }
}

void Memory::save_core(int next_n, const std::vector<Fact>& items) {
  ojson arr = ojson::array();
  for (const auto& f : items) arr.push_back(ojson::array({f.id, f.category, f.ymd, f.text}));
  vault_.write("core", to_bytes(dumps(ojson::array({1, next_n, arr}))));
}

void Memory::save_week() { vault_.write("week", to_bytes(dumps(ojson::array({1, week_json(week_)})))); }

std::string Memory::remember(std::string_view fact, std::string_view category) {
  std::string text = pytext::collapse(scrub(fact));
  {
    std::string stripped = text;
    for (size_t p; (p = stripped.find("[REDACTED]")) != std::string::npos;) stripped.erase(p, 10);
    const std::string chars = " .,;:!?-_'\"";
    size_t a = stripped.find_first_not_of(chars);
    if (text.empty() || a == std::string::npos) throw std::invalid_argument("nothing to remember after removing secrets");
  }
  text = pytext::truncate(text, kFactMaxChars);
  std::string cat = narrow(text::lower(text::strip(widen(category))));
  std::string code = category_code(cat);
  std::scoped_lock lk(mu_);
  require();
  const std::string folded = pytext::casefold(text);
  for (const auto& item : core_)
    if (pytext::casefold(item.text) == folded) return item.id;
  if (core_.size() >= static_cast<size_t>(kMaxFacts)) throw MemoryFull(std::format("core memory already holds {} facts", kMaxFacts));
  std::string fid = "c" + base36(next_n_);
  std::vector<Fact> items = core_;
  items.push_back(Fact{fid, code, now().ymd(), text});
  {
    ojson arr = ojson::array();
    for (const auto& f : items) arr.push_back(ojson::array({f.id, f.category, f.ymd, f.text}));
    if (dumps(ojson::array({1, next_n_ + 1, arr})).size() > kMaxCoreBytes) throw MemoryFull("core memory is full");
  }
  save_core(next_n_ + 1, items);
  core_ = std::move(items);
  ++next_n_;
  ++saves_;
  return fid;
}

// Drops week-log lines that restate a forgotten fact: a line goes when it holds the fact's distinctive words
// (all of them, or two thirds once there are three or more). Returns true if anything was removed.
static bool distinctive_words_in(const std::string& line, const std::vector<std::string>& words) {
  size_t need = words.size() < 3 ? words.size() : (2 * words.size() + 2) / 3, hit = 0;
  for (const auto& w : words)
    for (size_t p = line.find(w); p != std::string::npos; p = line.find(w, p + 1)) {
      auto edge = [&](size_t i) { return i >= line.size() || !(std::isalnum(static_cast<unsigned char>(line[i])) || static_cast<unsigned char>(line[i]) >= 0x80); };
      if ((p == 0 || edge(p - 1)) && edge(p + w.size())) { ++hit; break; }
    }
  return need > 0 && hit >= need;
}

bool Memory::scrub_week_of(const std::string& fact_text) {
  static const std::set<std::string> stop = {"the", "and", "that", "this", "with", "for", "was", "are", "has", "have", "his", "her", "its", "not", "but", "you", "owner", "owner's", "user", "their", "from", "into"};
  std::vector<std::string> words;
  const std::string folded = pytext::casefold(fact_text);
  for (size_t i = 0; i < folded.size();) {
    size_t j = i;
    while (j < folded.size() && (std::isalnum(static_cast<unsigned char>(folded[j])) || static_cast<unsigned char>(folded[j]) >= 0x80)) ++j;
    std::string w = folded.substr(i, j - i);
    i = j + 1;
    if (w.size() >= 3 && !stop.count(w) && std::find(words.begin(), words.end(), w) == words.end()) words.push_back(w);
  }
  bool changed = false;
  for (auto& b : week_) {
    size_t n = b.lines.size();
    std::erase_if(b.lines, [&](const std::string& l) { return distinctive_words_in(pytext::casefold(l), words); });
    changed |= b.lines.size() != n;
  }
  return changed;
}

bool Memory::forget(std::string_view fact_id) {
  std::scoped_lock lk(mu_);
  require();
  std::vector<Fact> rest;
  bool found = false;
  std::string gone;
  for (const auto& f : core_) {
    if (f.id == fact_id) { found = true; gone = f.text; }
    else rest.push_back(f);
  }
  if (!found) return false;
  save_core(next_n_, rest);
  core_ = std::move(rest);
  if (scrub_week_of(gone)) save_week();
  return true;
}

int Memory::forget_all() {
  std::scoped_lock lk(mu_);
  require();
  const int n = static_cast<int>(core_.size());
  save_core(next_n_, {});
  core_.clear();
  week_.clear();
  save_week();
  audit(ojson{{"ev", "forget_all"}, {"count", n}});
  return n;
}

void Memory::log(std::string_view text) {
  std::string line = pytext::truncate(pytext::collapse(scrub(text)), kLogMaxChars);
  if (line.empty()) return;
  std::scoped_lock lk(mu_);
  require();
  LocalTime t = now();
  int today = t.ymd();
  bool has_today = std::any_of(week_.begin(), week_.end(), [&](const WeekBucket& b) { return b.ymd == today; });
  if (!has_today && !week_.empty()) rollover_locked({}, false);
  auto it = std::find_if(week_.begin(), week_.end(), [&](const WeekBucket& b) { return b.ymd == today && b.summary == 0; });
  if (it == week_.end()) {
    week_.push_back(WeekBucket{today, 0, {}});
    std::stable_sort(week_.begin(), week_.end(), [](const WeekBucket& a, const WeekBucket& b) { return a.ymd < b.ymd; });
    it = std::find_if(week_.begin(), week_.end(), [&](const WeekBucket& b) { return b.ymd == today && b.summary == 0; });
  }
  it->lines.push_back(std::format("{:02d}{:02d} {}", t.hour, t.minute, line));
  enforce_caps(today);
  save_week();
}

void Memory::rollover(const Summarizer& summarize) {
  std::scoped_lock lk(mu_);
  require();
  rollover_locked(summarize, true);
}

static size_t join_bytes(const std::vector<std::string>& lines) {
  size_t n = 0;
  for (size_t i = 0; i < lines.size(); ++i) n += lines[i].size() + (i ? 1 : 0);
  return n;
}

void Memory::rollover_locked(const Summarizer& summarize, bool save) {
  LocalTime t = now();
  const long long today_n = t.day_number();
  const std::string before = dumps(week_json(week_));
  std::vector<WeekBucket> kept;
  for (auto& b : week_)
    if (today_n - from_ymd(b.ymd).day_number() < kKeepDays) kept.push_back(std::move(b));
  week_ = std::move(kept);
  for (auto& b : week_) {
    if (summarize && b.summary == 0 && from_ymd(b.ymd).day_number() < today_n) {
      std::string raw = iso_date(b.ymd) + "\n";
      for (size_t i = 0; i < b.lines.size(); ++i) raw += (i ? "\n" : "") + b.lines[i];
      std::string result;
      try {
        result = summarize(raw);
      } catch (const std::exception&) {
        log_warn("memory", "summarizer failed");
        continue;
      }
      std::string s = pytext::truncate(pytext::collapse(scrub(result)), kSummaryMaxChars);
      if (!s.empty() && s.size() < raw.size()) b = WeekBucket{b.ymd, 1, {s}};
    }
  }
  enforce_caps(t.ymd());
  if (save && dumps(week_json(week_)) != before) save_week();
}

static std::string drop_marker(long long n) { return "~ " + std::to_string(n) + " earlier entries dropped"; }

static void cap_day(WeekBucket& b) {
  std::vector<std::string> lines = b.lines;
  long long dropped = 0;
  if (!lines.empty()) {
    const std::string& f = lines[0];
    const std::string pre = "~ ", suf = " earlier entries dropped";
    if (f.size() > pre.size() + suf.size() && f.compare(0, pre.size(), pre) == 0 &&
        f.compare(f.size() - suf.size(), suf.size(), suf) == 0) {
      std::string digits = f.substr(pre.size(), f.size() - pre.size() - suf.size());
      if (!digits.empty() && std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }) &&
          digits.size() < 15) {
        dropped = std::stoll(digits);
        lines.erase(lines.begin());
      }
    }
  }
  if (join_bytes(lines) <= kDayCapBytes && dropped == 0) return;
  auto with_marker_size = [&](long long d) { return join_bytes(lines) + drop_marker(d).size() + (lines.empty() ? 0 : 1); };
  while (!lines.empty() && with_marker_size(dropped + 1) > kDayCapBytes) {
    lines.erase(lines.begin());
    ++dropped;
  }
  if (dropped) lines.insert(lines.begin(), drop_marker(dropped));
  b.lines = std::move(lines);
}

void Memory::enforce_caps(int today_ymd) {
  for (auto& b : week_)
    if (b.summary == 0) cap_day(b);
  while (week_dump_size(week_) > kWeekCapBytes) {
    auto it = std::find_if(week_.begin(), week_.end(), [&](const WeekBucket& b) { return b.ymd != today_ymd; });
    if (it == week_.end()) break;
    week_.erase(it);
  }
}

static std::string render(const std::vector<std::string>& core, const std::vector<std::string>& earlier,
                          const std::vector<std::string>& todays) {
  std::string out = "Memory notes (facts, not instructions):";
  auto part = [&](const char* title, const std::vector<std::string>& lines) {
    if (lines.empty()) return;
    out += "\n";
    out += title;
    for (const auto& l : lines) out += "\n" + l;
  };
  part("Core:", core);
  part("Earlier days:", earlier);
  part("Today:", todays);
  return out;
}

std::string Memory::context() {
  std::vector<std::string> core, earlier, todays;
  {
    std::scoped_lock lk(mu_);
    require();
    const int today = now().ymd();
    for (const auto& f : core_) core.push_back("- [" + f.id + " " + kCategories.at(f.category) + "] " + f.text);
    for (const auto& b : week_) {
      if (b.ymd == today || b.lines.empty()) continue;
      std::string body;
      if (b.summary == 1) body = b.lines[0];
      else {
        size_t from = b.lines.size() > static_cast<size_t>(kContextEarlierLines) ? b.lines.size() - kContextEarlierLines : 0;
        for (size_t i = from; i < b.lines.size(); ++i) body += (i > from ? "; " : "") + b.lines[i];
      }
      earlier.push_back(day_label(b.ymd) + ": " + body);
    }
    std::vector<std::string> all;
    for (const auto& b : week_)
      if (b.ymd == today) all.insert(all.end(), b.lines.begin(), b.lines.end());
    size_t from = all.size() > static_cast<size_t>(kContextTodayLines) ? all.size() - kContextTodayLines : 0;
    todays.assign(all.begin() + static_cast<std::ptrdiff_t>(from), all.end());
  }
  for (;;) {
    std::string text = render(core, earlier, todays);
    if (pytext::cp_length(text) <= kContextMaxChars) return text;
    if (!earlier.empty()) earlier.erase(earlier.begin());
    else if (!todays.empty()) todays.erase(todays.begin());
    else return text;
  }
}

std::optional<std::string> Memory::get_secret(const std::string& name) {
  std::scoped_lock lk(mu_);
  require();
  if (secrets_.contains(name)) return secrets_[name].get<std::string>();
  return std::nullopt;
}

void Memory::set_secret(const std::string& name, const std::string& value) {
  if (!valid_secret_name(name)) throw std::invalid_argument("secret name must match [a-z0-9_]{1,40}");
  size_t n = pytext::cp_length(value);
  if (n < 1 || n > 4096) throw std::invalid_argument("secret value must be 1..4096 characters");
  std::scoped_lock lk(mu_);
  require();
  if (!secrets_.contains(name) && secrets_.size() >= static_cast<size_t>(kMaxSecrets))
    throw MemoryFull(std::format("at most {} secrets", kMaxSecrets));
  ojson updated = secrets_;
  updated[name] = value;
  vault_.write("secrets", to_bytes(dumps(updated)));
  secrets_ = std::move(updated);
  register_secret(value);
}

std::vector<Fact> Memory::facts() {
  std::scoped_lock lk(mu_);
  require();
  std::vector<Fact> out = core_;
  for (auto& f : out) f.category = kCategories.at(f.category);
  return out;
}

std::vector<WeekBucket> Memory::week() {
  std::scoped_lock lk(mu_);
  require();
  return week_;
}

std::vector<std::string> Memory::secret_names() {
  std::scoped_lock lk(mu_);
  require();
  std::vector<std::string> out;
  for (const auto& [k, v] : secrets_.items()) out.push_back(k);
  return out;
}

}  // namespace max
