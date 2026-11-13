// Parity of the C++ desktop tools with maxbot/desktop.py, using tests/desktop/fixtures/desktop_cases.json (made by
// tools/desktop_export.py from the Python implementation).  All backends here are fakes with a virtual clock.
#include <doctest/doctest.h>

#include <fstream>
#include <set>
#include <limits>
#include <sstream>

#include "desktop/desktop.hpp"

using nlohmann::json;
using namespace max::desktop;

namespace {

const json& fixtures() {
  static const json j = [] {
    std::ifstream f(std::string(MAXCPP_SOURCE_DIR) + "/tests/desktop/fixtures/desktop_cases.json", std::ios::binary);
    REQUIRE_MESSAGE(f.good(), "run tools\\desktop_build.bat with DESKTOP_TEST=1 (or tools\\desktop_export.py) first");
    return json::parse(f);
  }();
  return j;
}

json from_fixture(const json& v) {  // {"$float": "inf"} spellings
  if (v.is_object() && v.contains("$float")) {
    const double inf = std::numeric_limits<double>::infinity();
    return v["$float"] == "inf" ? inf : -inf;
  }
  return v;
}

Win to_win(const json& w) {
  Win o;
  o.hwnd = w["hwnd"];
  o.title = w["title"];
  o.process = w["process"];
  o.pid = w["pid"];
  o.minimized = w.value("minimized", false);
  o.maximized = w.value("maximized", false);
  return o;
}

std::vector<Win> base_windows() {
  std::vector<Win> v;
  for (const auto& w : fixtures()["base"]) v.push_back(to_win(w));
  return v;
}

// ---------------------------------------------------------------- fakes

struct FakeBackend final : Backend {
  json windows_cfg;
  std::optional<Foreground> fg;
  std::set<int64_t> stubborn;
  bool focus_works = true, send_fail = false, show_ignored = false;
  std::optional<std::pair<size_t, int64_t>> send_fg_change;
  std::vector<json> sent, shown;
  std::vector<int64_t> raised, closed;
  int64_t t = 0;

  explicit FakeBackend(const json& st, const json& defaults) {
    windows_cfg = st.contains("windows") ? st["windows"] : defaults;
    if (st.contains("fg")) {
      if (!st["fg"].is_null()) fg = Foreground{st["fg"]["hwnd"], st["fg"]["process"], st["fg"]["title"], "", 1};
    } else {
      fg = Foreground{10, "chrome.exe", "Inbox - Google Chrome", "", 1};
    }
    for (const auto& h : st.value("stubborn", json::array())) stubborn.insert(h.get<int64_t>());
    focus_works = st.value("focus_works", true);
    send_fail = st.value("send_fail", false);
    show_ignored = st.value("show_ignored", false);
    if (st.contains("send_fg_change") && !st["send_fg_change"].is_null())
      send_fg_change = std::pair<size_t, int64_t>{st["send_fg_change"]["after"].get<size_t>(), st["send_fg_change"]["to"].get<int64_t>()};
  }
  std::vector<Win> windows() override {
    std::vector<Win> out;
    for (const auto& w : windows_cfg) {
      Win x = to_win(w);
      x.foreground = fg && fg->hwnd == x.hwnd;
      out.push_back(x);
    }
    return out;
  }
  std::optional<Foreground> foreground() override { return fg; }
  void send(const std::vector<KeyEvent>& ev) override {
    if (send_fail) throw OsError("blocked");
    json a = json::array();
    for (const auto& e : ev) a.push_back({e.vk, e.scan, e.flags});
    sent.push_back(a);
    if (send_fg_change && sent.size() == send_fg_change->first) fg = Foreground{send_fg_change->second, "notepad.exe", "t", "", 1};
  }
  void show(int64_t hwnd, int cmd) override {
    shown.push_back(json::array({hwnd, cmd}));
    if (show_ignored) return;
    for (auto& w : windows_cfg)
      if (w["hwnd"] == hwnd) {
        w["minimized"] = cmd == 6;
        w["maximized"] = cmd == 3;
      }
  }
  void restore(int64_t hwnd) override { show(hwnd, 9); }
  void raise_window(int64_t hwnd) override {
    raised.push_back(hwnd);
    if (!focus_works) return;
    Foreground f{hwnd, "x.exe", "t", "", 1};
    for (const auto& w : windows_cfg)
      if (w["hwnd"] == hwnd) f = Foreground{hwnd, w["process"], w["title"], "", 1};
    fg = f;
  }
  void close(int64_t hwnd) override {
    closed.push_back(hwnd);
    if (stubborn.count(hwnd)) return;
    json keep = json::array();
    for (const auto& w : windows_cfg)
      if (w["hwnd"] != hwnd) keep.push_back(w);
    windows_cfg = keep;
  }
  int64_t now_ms() override { return t; }
  void sleep_ms(int ms) override { t += ms; }
};

struct FakeVolume final : VolumeBackend {
  int level = 50;
  bool muted = false;
  std::pair<int, bool> get() override { return {level, muted}; }
  void set_level(int v) override { level = v; }
  void set_mute(bool m) override { muted = m; }
};

struct FakeClipboard final : ClipboardBackend {
  std::string text;
  std::string get() override { return text; }
  void set(const std::string& t) override { text = t; }
};

/// Width/height from a JPEG's SOF marker.
std::pair<int, int> jpeg_size(const std::string& b64) {
  static const std::string chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::vector<uint8_t> raw;
  uint32_t acc = 0;
  int bits = 0;
  for (char c : b64) {
    auto p = chars.find(c);
    if (p == std::string::npos) continue;
    acc = (acc << 6) | static_cast<uint32_t>(p);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      raw.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
    }
  }
  REQUIRE(raw.size() > 4);
  REQUIRE(raw[0] == 0xFF);
  REQUIRE(raw[1] == 0xD8);
  for (size_t i = 2; i + 9 < raw.size();) {
    if (raw[i] != 0xFF) { ++i; continue; }
    const uint8_t m = raw[i + 1];
    if (m == 0xC0 || m == 0xC2) return {raw[i + 7] * 256 + raw[i + 8], raw[i + 5] * 256 + raw[i + 6]};
    i += 2 + static_cast<size_t>(raw[i + 2]) * 256 + raw[i + 3];
  }
  FAIL("no SOF marker");
  return {0, 0};
}

}  // namespace

TEST_CASE("desktop: tool definitions equal the Python ones") {
  max::brain::SimpleToolRegistry reg;
  register_desktop_tools(reg, DesktopDeps{.backend = std::make_shared<FakeBackend>(json::object(), json::array()),
                                          .volume = std::make_shared<FakeVolume>(),
                                          .clipboard = std::make_shared<FakeClipboard>()});
  const auto defs = reg.list();
  const auto& want = fixtures()["defs"];
  // The first ten are the Python tools.  Three of them (screenshot, type_text, press_keys) now point the model at the
  // desktop_ui_* tools first, so their Python text must be the start of ours, and the rest must match exactly.
  REQUIRE(defs.size() >= want.size() + 6);
  const std::set<std::string> extended = {"desktop_screenshot", "desktop_type_text", "desktop_press_keys"};
  for (size_t i = 0; i < want.size(); ++i) {
    CAPTURE(defs[i].name);
    const std::string py = want[i]["description"].get<std::string>();
    CHECK(defs[i].name == want[i]["name"].get<std::string>());
    if (extended.count(defs[i].name))
      CHECK(defs[i].description.rfind(py, 0) == 0);
    else
      CHECK(defs[i].description == py);
    CHECK(defs[i].input_schema == want[i]["input_schema"]);
  }
  const std::set<std::string> ui = {"desktop_ui_tree", "desktop_ui_find", "desktop_ui_click",
                                    "desktop_ui_set_text", "desktop_ui_read", "desktop_ui_select"};
  std::set<std::string> seen;
  for (const auto& d : defs)
    if (ui.count(d.name)) {
      seen.insert(d.name);
      CHECK(d.input_schema["type"] == "object");
    }
  CHECK(seen == ui);
}

TEST_CASE("desktop: parse_key_sequence parity") {
  for (const auto& c : fixtures()["keys"]) {
    CAPTURE(c["spec"].dump());
    if (c.contains("ok")) {
      auto got = parse_key_sequence(c["spec"]);
      CHECK(json(got) == c["ok"]);
    } else {
      try {
        parse_key_sequence(c["spec"]);
        FAIL("expected an error");
      } catch (const std::invalid_argument& e) {
        CHECK(std::string(e.what()) == c["err"].get<std::string>());
      }
    }
  }
}

TEST_CASE("desktop: match_window parity") {
  std::vector<Win> wins = base_windows();
  REQUIRE(!wins.empty());
  wins[0].foreground = true;
  for (const auto& c : fixtures()["match"]) {
    CAPTURE(c.dump());
    std::optional<std::string> q;
    if (c["query"].is_string()) q = c["query"].get<std::string>();
    auto [w, why] = match_window(wins, q, c["handle"]);
    if (c["hwnd"].is_null()) {
      CHECK(!w.has_value());
      CHECK(why == c["why"].get<std::string>());
    } else {
      REQUIRE(w.has_value());
      CHECK(w->hwnd == c["hwnd"].get<int64_t>());
    }
  }
  CHECK(!match_window({}, std::optional<std::string>("x")).first.has_value());
  CHECK(match_window({}, std::optional<std::string>("x")).second == fixtures()["match_empty"].get<std::string>());
}

TEST_CASE("desktop: clamp_volume parity") {
  for (const auto& c : fixtures()["clamp"]) {
    CAPTURE(c.dump());
    const json in = from_fixture(c["in"]);
    if (c.contains("ok")) {
      CHECK(clamp_volume(in) == c["ok"].get<int>());
    } else {
      try {
        clamp_volume(in);
        FAIL("expected an error");
      } catch (const std::invalid_argument& e) {
        CHECK(std::string(e.what()) == c["err"].get<std::string>());
      }
    }
  }
}

TEST_CASE("desktop: key events, text chunks and scaled sizes") {
  const auto& ev = fixtures()["events"];
  auto flat = [](const std::vector<KeyEvent>& v) {
    json a = json::array();
    for (const auto& e : v) a.push_back({e.vk, e.scan, e.flags});
    return a;
  };
  for (const auto& c : ev["combo"]) CHECK(flat(combo_events(c["vks"].get<std::vector<int>>())) == c["events"]);
  for (const auto& c : ev["chunks"]) {
    CAPTURE(c["text"].dump());
    json got = json::array();
    for (const auto& ch : text_chunks(c["text"].get<std::string>(), c["size"].get<int>())) got.push_back(flat(ch));
    CHECK(got == c["chunks"]);
  }
  for (const auto& c : ev["scaled"]) {
    auto [w, h] = scaled_size(c["w"].get<int>(), c["h"].get<int>());
    CHECK(json::array({w, h}) == c["out"]);
  }
}

TEST_CASE("desktop: every tool scenario gives the Python result text, error flag, image size and side effects") {
  const auto& all = fixtures()["scenarios"];
  const json base = fixtures()["base"];
  int index = 0;
  for (const auto& sc : all) {
    const json& st = sc["state"];
    CAPTURE(index++);
    CAPTURE(sc["tool"].get<std::string>());
    CAPTURE(sc["args"].dump());
    CAPTURE(st.dump());
    auto be = std::make_shared<FakeBackend>(st, base);
    auto vol = std::make_shared<FakeVolume>();
    if (st.contains("volume")) {
      vol->level = st["volume"]["level"];
      vol->muted = st["volume"]["muted"];
    }
    auto clip = std::make_shared<FakeClipboard>();
    clip->text = st.value("clipboard", "");
    json opened = json::array(), approved_calls = json::array();

    DesktopDeps deps;
    deps.backend = be;
    deps.volume = vol;
    deps.clipboard = clip;
    deps.opener = [&](const std::string& target, const std::optional<std::string>& args) -> std::optional<std::string> {
      opened.push_back(json::array({target, args ? json(*args) : json(nullptr)}));
      if (st.contains("open_error") && !st["open_error"].is_null()) return st["open_error"].get<std::string>();
      if (st.contains("open_add") && !st["open_add"].is_null()) {
        be->windows_cfg.push_back(st["open_add"]);
        if (st.value("open_add_fg", false))
          be->fg = Foreground{st["open_add"]["hwnd"], st["open_add"]["process"], st["open_add"]["title"], "", 1};
      }
      return std::nullopt;
    };
    deps.grabber = [&](const std::string&) -> GrabResult {
      const json g = st.contains("grab") ? st["grab"] : json{{"w", 3200}, {"h", 1800}};
      if (g.contains("error")) return {std::nullopt, g["error"].get<std::string>()};
      Bitmap b;
      b.width = g["w"];
      b.height = g["h"];
      b.bgra.assign(static_cast<size_t>(b.width) * static_cast<size_t>(b.height) * 4, 0x40);
      return {std::move(b), ""};
    };
    if (st.contains("approved")) {
      const json ap = st["approved"];
      deps.approved = [&, ap](const std::string& name, const json& args) -> std::optional<intptr_t> {
        approved_calls.push_back(json::array({name, args}));
        if (ap.is_string()) throw std::runtime_error("boom");
        if (ap.is_null()) return std::nullopt;
        return ap.get<intptr_t>();
      };
    }
    if (st.contains("foreground_provider")) {
      const json fp = st["foreground_provider"];
      deps.foreground = [fp]() -> std::optional<Foreground> {
        if (fp.is_null()) return std::nullopt;
        return Foreground{fp["hwnd"], fp["process"], fp["title"], "", 1};
      };
    }
    max::brain::SimpleToolRegistry reg;
    register_desktop_tools(reg, deps);
    const auto r = reg.call(sc["tool"].get<std::string>(), sc["args"]);

    CHECK(r.text == sc["text"].get<std::string>());
    CHECK(r.is_error == sc["is_error"].get<bool>());
    REQUIRE(r.images.size() == sc["images"].size());
    for (size_t i = 0; i < r.images.size(); ++i) {
      CHECK(r.images[i].mime_type == sc["images"][i]["mime"].get<std::string>());
      auto [w, h] = jpeg_size(r.images[i].data_base64);
      CHECK(w == sc["images"][i]["w"].get<int>());
      CHECK(h == sc["images"][i]["h"].get<int>());
    }
    const auto& seen = sc["seen"];
    CHECK(json(be->sent) == seen["sent"]);
    CHECK(json(be->raised) == seen["raised"]);
    CHECK(json(be->closed) == seen["closed"]);
    CHECK(json(be->shown) == seen["shown"]);
    CHECK(opened == seen["opened"]);
    CHECK(clip->text == seen["clipboard"].get<std::string>());
    CHECK(json::array({vol->level, vol->muted}) == seen["volume"]);
    CHECK(approved_calls == seen["approved_calls"]);
  }
}

TEST_CASE("desktop: tools never throw and never echo input text") {
  auto be = std::make_shared<FakeBackend>(json{{"send_fail", true}, {"fg", {{"hwnd", 9}, {"process", "n.exe"}, {"title", "t"}}}}, json::array());
  max::brain::SimpleToolRegistry reg;
  register_desktop_tools(reg, DesktopDeps{.backend = be, .volume = std::make_shared<FakeVolume>(), .clipboard = std::make_shared<FakeClipboard>()});
  auto r = reg.call("desktop_type_text", {{"text", "SECRET-TEXT"}});
  CHECK(r.is_error);
  CHECK(r.text.find("SECRET-TEXT") == std::string::npos);
  CHECK(reg.call("desktop_type_text", json("not an object")).is_error);
  CHECK(reg.call("desktop_nope", json::object()).is_error);
}

TEST_CASE("desktop: Python-style string helpers count code points") {
  CHECK(cp_length("h\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80") == 4);
  CHECK(cp_prefix("h\xC3\xA9\xE2\x82\xAC", 2) == "h\xC3\xA9");
  CHECK(cp_prefix("abc", 10) == "abc");
}
