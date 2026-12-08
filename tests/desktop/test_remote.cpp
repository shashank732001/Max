// Phone remote control: parsing, injection and frames against fakes.  Nothing here touches the real desktop.
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>

#include "desktop/remote.hpp"

using namespace max::desktop;
using nlohmann::json;

namespace {

struct FakeInput : RemoteInputBackend {
  struct M { double x, y; int flags, data; };
  std::vector<M> mice;
  std::vector<std::vector<KeyEvent>> key_calls;
  bool normal = true;
  int fail_after = -1;  // throw on the Nth call (0-based) across mouse+keys
  int calls = 0;
  void tick() { if (fail_after >= 0 && calls++ >= fail_after) throw OsError("short"); }
  void mouse(double nx, double ny, int flags, int data) override { tick(); mice.push_back({nx, ny, flags, data}); }
  void keys(const std::vector<KeyEvent>& k) override { tick(); key_calls.push_back(k); }
  bool input_desktop_is_default() override { return normal; }
};

std::string parse_error(const json& ev) {
  try {
    parse_remote_events(ev);
  } catch (const std::invalid_argument& e) {
    return e.what();
  }
  return "";
}

}  // namespace

TEST_CASE("remote: every event type parses") {
  const auto ops = parse_remote_events(json::parse(R"([
    {"t":"move","x":0.5,"y":0.25},
    {"t":"click","x":0,"y":1,"b":"right","n":2},
    {"t":"down","x":0.1,"y":0.2},{"t":"up","x":0.1,"y":0.2,"b":"middle"},
    {"t":"scroll","x":0.5,"y":0.5,"dy":-3,"dx":2},
    {"t":"key","keys":"ctrl+shift+esc"},
    {"t":"text","s":"hi\nthere\t!"}])"));
  // move; click = move + 2*(down,up); down = move+down; up = move+up; scroll = move+wheel+hwheel; key; text
  CHECK(ops.size() == 1 + 5 + 2 + 2 + 3 + 1 + 1);
  CHECK(ops[0].k == RemoteOp::Move);
  CHECK(ops[2].k == RemoteOp::Down);
  CHECK(ops[2].button == 1);
  CHECK(ops[ops.size() - 1].k == RemoteOp::Text);
  CHECK(ops[ops.size() - 2].k == RemoteOp::Keys);
  CHECK(ops[ops.size() - 2].keys.size() == 6);
}

TEST_CASE("remote: coordinates clamp to 0..1, bad numbers are rejected") {
  const auto ops = parse_remote_events(json::parse(R"([{"t":"move","x":-4,"y":9}])"));
  CHECK(ops[0].x == 0);
  CHECK(ops[0].y == 1);
  CHECK(parse_error(json::parse(R"([{"t":"move","x":"a","y":0}])")) == "event 0: x must be a number");
  json nan = json::array({{{"t", "move"}, {"x", std::numeric_limits<double>::quiet_NaN()}, {"y", 0}}});  // dumps to null
  CHECK_FALSE(parse_error(nan).empty());
  json inf = json::array({{{"t", "move"}, {"x", 0}, {"y", std::numeric_limits<double>::infinity()}}});
  CHECK_FALSE(parse_error(inf).empty());
}

TEST_CASE("remote: batch limits and field rules") {
  json many = json::array();
  for (int i = 0; i < 64; ++i) many.push_back({{"t", "move"}, {"x", 0}, {"y", 0}});
  CHECK(parse_error(many).empty());
  many.push_back({{"t", "move"}, {"x", 0}, {"y", 0}});
  CHECK_FALSE(parse_error(many).empty());
  CHECK_FALSE(parse_error(json::array()).empty());
  CHECK_FALSE(parse_error(json::object()).empty());
  CHECK_FALSE(parse_error(json::parse(R"([{"t":"warp"}])")).empty());
  CHECK_FALSE(parse_error(json::parse(R"([{"t":"click","x":0,"y":0,"n":3}])")).empty());
  CHECK_FALSE(parse_error(json::parse(R"([{"t":"click","x":0,"y":0,"b":"back"}])")).empty());
  CHECK_FALSE(parse_error(json::parse(R"([{"t":"scroll","x":0,"y":0,"dy":16}])")).empty());
  CHECK(parse_error(json::parse(R"([{"t":"scroll","x":0,"y":0,"dy":15,"dx":-15}])")).empty());
}

TEST_CASE("remote: text rules") {
  CHECK(parse_error(json{{{"t", "text"}, {"s", std::string(500, 'a')}}}).empty());
  CHECK_FALSE(parse_error(json{{{"t", "text"}, {"s", std::string(501, 'a')}}}).empty());
  CHECK_FALSE(parse_error(json{{{"t", "text"}, {"s", ""}}}).empty());
  CHECK_FALSE(parse_error(json{{{"t", "text"}, {"s", "a\x01" "b"}}}).empty());
  CHECK_FALSE(parse_error(json{{{"t", "text"}, {"s", "a\rb"}}}).empty());
  // 500 two-byte code points are fine: the limit counts code points, not bytes
  std::string e;
  for (int i = 0; i < 500; ++i) e += "\xC3\xA9";
  CHECK(parse_error(json{{{"t", "text"}, {"s", e}}}).empty());
}

TEST_CASE("remote: newline in text becomes Enter") {
  const auto ops = parse_remote_events(json{{{"t", "text"}, {"s", "a\nb"}}});
  FakeInput be;
  std::array<bool, 3> held{};
  REQUIRE(send_remote_ops(ops, be, held).ok);
  REQUIRE(be.key_calls.size() == 1);
  bool enter = false;
  for (const auto& k : be.key_calls[0]) enter = enter || k.vk == 0x0D;
  CHECK(enter);
}

TEST_CASE("remote: key rules, and error messages never echo the value") {
  CHECK_FALSE(parse_error(json{{{"t", "key"}, {"keys", "ctrl+a ctrl+b"}}}).empty());  // two combos
  CHECK_FALSE(parse_error(json{{{"t", "key"}, {"keys", "ctrl+alt+shift+win+a"}}}).empty());  // five keys
  const std::string msg = parse_error(json{{{"t", "key"}, {"keys", "SECRET123"}}});
  CHECK_FALSE(msg.empty());
  CHECK(msg.find("SECRET123") == std::string::npos);
  for (const json& ev : {json{{{"t", "SECRET123"}}}, json{{{"t", "move"}, {"x", "SECRET123"}, {"y", 0}}},
                         json{{{"t", "click"}, {"x", 0}, {"y", 0}, {"b", "SECRET123"}}},
                         json{{{"t", "text"}, {"s", "SECRET123\x01"}}}, json{{{"t", "key"}, {"keys", 5}}}}) {
    const std::string m = parse_error(ev);
    CHECK_FALSE(m.empty());
    CHECK(m.find("SECRET123") == std::string::npos);
  }
  CHECK(parse_error(json{{{"t", "key"}, {"keys", "volumeup"}}}).empty());
}

TEST_CASE("remote: ops reach the backend with the right flags") {
  FakeInput be;
  std::array<bool, 3> held{};
  const auto ops = parse_remote_events(json::parse(R"([{"t":"click","x":0.5,"y":1,"b":"right"},{"t":"scroll","x":0,"y":0,"dy":2,"dx":1}])"));
  const auto r = send_remote_ops(ops, be, held);
  CHECK(r.ok);
  CHECK(r.sent == static_cast<int>(ops.size()));
  REQUIRE(be.mice.size() == 6);
  CHECK(be.mice[1].flags == 0x0008);  // right down
  CHECK(be.mice[2].flags == 0x0010);
  CHECK(be.mice[1].x == 0.5);
  CHECK(be.mice[1].y == 1);
  CHECK(be.mice[4].flags == 0x0800);
  CHECK(be.mice[4].data == -240);  // positive dy scrolls the content down
  CHECK(be.mice[5].flags == 0x1000);
  CHECK(be.mice[5].data == 120);
  CHECK(held == std::array<bool, 3>{});
}

TEST_CASE("remote: the secure desktop is refused before anything is sent") {
  FakeInput be;
  be.normal = false;
  std::array<bool, 3> held{};
  const auto r = send_remote_ops(parse_remote_events(json::parse(R"([{"t":"move","x":0,"y":0},{"t":"text","s":"x"}])")), be, held);
  CHECK_FALSE(r.ok);
  CHECK(r.code == "secure_desktop");
  CHECK(be.mice.empty());
  CHECK(be.key_calls.empty());
}

TEST_CASE("remote: a short SendInput gives blocked and stops") {
  FakeInput be;
  be.fail_after = 2;
  std::array<bool, 3> held{};
  const auto ops = parse_remote_events(json::parse(R"([{"t":"click","x":0,"y":0},{"t":"key","keys":"a"}])"));
  const auto r = send_remote_ops(ops, be, held);
  CHECK_FALSE(r.ok);
  CHECK(r.code == "blocked");
  CHECK(r.sent == 2);
  CHECK(be.key_calls.empty());
}

TEST_CASE("remote: held buttons are tracked and released") {
  FakeInput be;
  std::array<bool, 3> held{};
  REQUIRE(send_remote_ops(parse_remote_events(json::parse(R"([{"t":"down","x":0.3,"y":0.3},{"t":"down","x":0.3,"y":0.3,"b":"right"},{"t":"up","x":0.3,"y":0.3,"b":"right"}])")), be, held).ok);
  CHECK(held == std::array<bool, 3>{true, false, false});
  be.mice.clear();
  release_held(be, held);
  REQUIRE(be.mice.size() == 1);
  CHECK(be.mice[0].flags == 0x0004);
  CHECK(be.mice[0].x < 0);  // stays where the cursor is
  CHECK(held == std::array<bool, 3>{});
  release_held(be, held);
  CHECK(be.mice.size() == 1);
}

TEST_CASE("remote: frames are scaled down, never up; grab failures give capture") {
  const Grabber g = [](const std::string& mode) {
    CHECK(mode == "primary");
    Bitmap b;
    b.width = 2000;
    b.height = 1000;
    return GrabResult{b, ""};
  };
  int ew = 0, eh = 0;
  const JpegEncoder enc = [&](const Bitmap&, int w, int h) {
    ew = w;
    eh = h;
    return std::vector<uint8_t>{0xFF, 0xD8};
  };
  std::string code;
  auto f = remote_frame(1000, code, g, enc);
  REQUIRE(f);
  CHECK(f->w == 1000);
  CHECK(f->h == 500);
  CHECK(ew == 1000);
  CHECK(eh == 500);
  f = remote_frame(2560, code, g, enc);
  REQUIRE(f);
  CHECK(f->w == 2000);
  CHECK(f->h == 1000);
  const Grabber bad = [](const std::string&) { return GrabResult{std::nullopt, "no"}; };
  CHECK_FALSE(remote_frame(1000, code, bad, enc));
  CHECK(code == "capture");
  const JpegEncoder boom = [](const Bitmap&, int, int) -> std::vector<uint8_t> { throw OsError("x"); };
  code.clear();
  CHECK_FALSE(remote_frame(1000, code, g, boom));
  CHECK(code == "capture");
}

TEST_CASE("remote: a normalized point lands within one pixel of the tapped pixel on any desktop shape") {
  // {width, height}: one monitor; two monitors with the primary on the right (origin negative); the 150% laptop panel + a 100% monitor
  // (the owner's PC: 1920x1200 + 800x600 in physical pixels = 2720x1200); a tall portrait pair.
  const int shapes[][2] = {{1920, 1080}, {4480, 1440}, {2720, 1200}, {3840, 2160}, {2160, 3840}, {1366, 768}, {7680, 1440}, {1, 1}};
  for (const auto& s : shapes) {
    for (const int extent : {s[0], s[1]}) {
      for (int px = 0; px < extent; px += std::max(1, extent / 97)) {
        // a finger on the picture: anywhere inside pixel px
        for (const double frac : {0.0, 0.25, 0.5, 0.99}) {
          const double n = (px + frac) / extent;
          const int a = norm_to_abs(n, extent);
          CHECK(a >= 0);
          CHECK(a <= 65535);
          CHECK(std::abs(abs_to_pixel(a, extent) - px) <= 1);                                   // Windows' 65536 rule
          CHECK(std::abs(static_cast<int>(static_cast<long long>(a) * extent / 65535) - px) <= 1);  // the 65535 rule some docs use
        }
      }
      // the corners and out-of-range input stay on the desktop
      CHECK(abs_to_pixel(norm_to_abs(0, extent), extent) == 0);
      CHECK(abs_to_pixel(norm_to_abs(1, extent), extent) == extent - 1);
      CHECK(abs_to_pixel(norm_to_abs(-3, extent), extent) == 0);
      CHECK(abs_to_pixel(norm_to_abs(7, extent), extent) == extent - 1);
    }
  }
  CHECK(norm_to_pixel(0.5, 0) == 0);
  CHECK(norm_to_pixel(std::numeric_limits<double>::quiet_NaN(), 100) == 0);
}

TEST_CASE("remote: mapping against the logical (DPI-virtualized) size misses badly, against the physical size it does not") {
  // The owner's PC: physical 2720x1200, but a DPI-unaware process sees 2720x800 with the primary 1280 wide and a gap before the second
  // monitor.  A tap at 40% of the picture (physical x = 1088) must land on physical x = 1088.
  const int physical_w = 2720;
  const double n = 0.4;
  CHECK(std::abs(abs_to_pixel(norm_to_abs(n, physical_w), physical_w) - 1088) <= 1);
  // A DPI-unaware host maps the same fraction over its logical desktop (primary 1280 wide at 150%, the second monitor starting at 1920):
  // logical x = 1088 lands on the primary and Windows scales it back up to physical x = 1632, 544 pixels from the tap.  This is what the
  // per-monitor DPI scope in the input backend prevents.
  const double logical_x = n * physical_w;
  const double wrong_physical = logical_x < 1280 ? logical_x * 1.5 : logical_x;
  CHECK(std::abs(wrong_physical - 1088) > 100);
}

TEST_CASE("remote: primary-monitor points map onto the virtual desktop, whatever sits left of or above the primary") {
  struct Layout { DesktopRect primary, world; };
  const Layout layouts[] = {
      {{0, 0, 1920, 1080}, {0, 0, 1920, 1080}},                 // one monitor: same as norm_to_abs
      {{0, 0, 1920, 1200}, {0, 0, 2720, 1200}},                 // primary left, a 800x600 on the right
      {{0, 0, 1920, 1080}, {-2560, 0, 4480, 1440}},             // a 2560x1440 left of the primary (negative origin)
      {{0, 0, 1920, 1080}, {0, -1080, 1920, 2160}},             // a monitor above the primary
      {{0, 0, 2160, 3840}, {-1920, -300, 4080, 4140}},          // portrait primary, one left and higher
  };
  for (const auto& L : layouts) {
    const DesktopRect& p = L.primary;
    const DesktopRect& w = L.world;
    for (int px = 0; px < p.w; px += std::max(1, p.w / 61)) {
      for (const double frac : {0.0, 0.5, 0.99}) {
        const int a = norm_to_abs_in((px + frac) / p.w, p.x, p.w, w.x, w.w);
        CHECK(a >= 0);
        CHECK(a <= 65535);
        const int hit = w.x + abs_to_pixel(a, w.w);  // the virtual-desktop pixel Windows picks
        CHECK(std::abs(hit - (p.x + px)) <= 1);
        CHECK(hit >= p.x - 1);
        CHECK(hit <= p.x + p.w);
      }
    }
    for (int py = 0; py < p.h; py += std::max(1, p.h / 61)) {
      const int a = norm_to_abs_in((py + 0.5) / p.h, p.y, p.h, w.y, w.h);
      CHECK(std::abs(w.y + abs_to_pixel(a, w.h) - (p.y + py)) <= 1);
    }
    // the corners land on the primary's own corners, never on a neighbour
    CHECK(w.x + abs_to_pixel(norm_to_abs_in(0, p.x, p.w, w.x, w.w), w.w) == p.x);
    CHECK(w.x + abs_to_pixel(norm_to_abs_in(1, p.x, p.w, w.x, w.w), w.w) == p.x + p.w - 1);
    CHECK(w.y + abs_to_pixel(norm_to_abs_in(-5, p.y, p.h, w.y, w.h), w.h) == p.y);
    CHECK(w.y + abs_to_pixel(norm_to_abs_in(9, p.y, p.h, w.y, w.h), w.h) == p.y + p.h - 1);
  }
  // when the primary is the whole desktop it is exactly norm_to_abs
  for (const double n : {0.0, 0.13, 0.5, 0.77, 1.0}) CHECK(norm_to_abs_in(n, 0, 1920, 0, 1920) == norm_to_abs(n, 1920));
  CHECK(norm_to_abs_in(0.5, 0, 0, 0, 100) == 0);
  CHECK(norm_to_abs_in(0.5, 0, 100, 0, 0) == 0);
}

TEST_CASE("remote: a frame's etag changes with the captured rect and the capture is retried once") {
  Bitmap b;
  b.width = 40;
  b.height = 20;
  b.bgra.assign(40 * 20 * 4, 0x22);
  int grabs = 0;
  const Grabber g = [&](const std::string& mode) {
    CHECK(mode == "primary");
    ++grabs;
    return grabs == 1 ? GrabResult{std::nullopt, "x"} : GrabResult{b, ""};  // the first copy fails (resolution changed mid-grab)
  };
  const JpegEncoder enc = [](const Bitmap&, int, int) { return std::vector<uint8_t>{0xFF, 0xD8}; };
  std::string code;
  const auto f = remote_frame(100, code, g, enc);
  REQUIRE(f);
  CHECK(grabs == 2);
  b.left = 1920;  // the same pixels from another monitor are another picture
  const auto other = remote_frame(100, code, g, enc, f->etag);
  REQUIRE(other);
  CHECK_FALSE(other->same);
}

TEST_CASE("remote: wheel steps are fractional and go straight to the backend in 1/120 units") {
  FakeInput be;
  std::array<bool, 3> held{};
  const auto ops = parse_remote_events(json::parse(R"([{"t":"scroll","x":0.5,"y":0.5,"dy":0.125,"dx":-0.5}])"));
  REQUIRE(ops.size() == 3);
  CHECK(ops[1].amount == 15);
  CHECK(ops[2].amount == -60);
  CHECK(send_remote_ops(ops, be, held).ok);
  CHECK(be.mice[1].data == -15);
  CHECK(be.mice[2].data == -60);
  CHECK_FALSE(parse_error(json::parse(R"([{"t":"scroll","x":0,"y":0,"dy":15.5}])")).empty());
}

TEST_CASE("remote: an unchanged desktop is answered with its etag and is not encoded; a changed pixel or size is") {
  Bitmap b;
  b.width = 40;
  b.height = 20;
  b.left = -40;
  b.top = 7;
  b.bgra.assign(40 * 20 * 4, 0x11);
  const Grabber g = [&](const std::string&) { return GrabResult{b, ""}; };
  int encodes = 0;
  const JpegEncoder enc = [&](const Bitmap&, int, int) {
    ++encodes;
    return std::vector<uint8_t>{0xFF, 0xD8};
  };
  std::string code;
  auto f = remote_frame(100, code, g, enc);
  REQUIRE(f);
  CHECK_FALSE(f->same);
  CHECK(f->etag != 0);
  CHECK(f->rect.x == -40);
  CHECK(f->rect.y == 7);
  CHECK(f->rect.w == 40);
  CHECK(f->rect.h == 20);
  CHECK(encodes == 1);
  const auto again = remote_frame(100, code, g, enc, f->etag);
  REQUIRE(again);
  CHECK(again->same);
  CHECK(again->jpeg.empty());
  CHECK(again->rect.w == 40);
  CHECK(encodes == 1);
  CHECK_FALSE(remote_frame(50, code, g, enc, f->etag)->same);  // another size is another etag
  b.bgra[123] ^= 1;
  CHECK_FALSE(remote_frame(100, code, g, enc, f->etag)->same);
  CHECK(encodes == 3);
}
