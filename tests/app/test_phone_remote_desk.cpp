// maxapp: DesktopRemote (the PC side of the phone Remote screen) with fake backends: nothing is injected for real.
#include <doctest/doctest.h>

#include <cstdlib>
#include <thread>

#include "app/phone_remote.hpp"

using namespace max;

namespace {
struct FakeIn : desktop::RemoteInputBackend {
  int mice = 0, key_calls = 0, down = 0;
  bool secure = false;
  void mouse(double, double, int flags, int) override {
    ++mice;
    if (flags & MOUSEEVENTF_LEFTDOWN) ++down;
    if (flags & MOUSEEVENTF_LEFTUP) --down;
  }
  void keys(const std::vector<desktop::KeyEvent>&) override { ++key_calls; }
  bool input_desktop_is_default() override { return !secure; }
};
struct FakeClip : desktop::ClipboardBackend {
  std::string v;
  std::string get() override { return v; }
  void set(const std::string& s) override { v = s; }
};
}  // namespace

TEST_CASE("DesktopRemote: a bad batch gives the static reason and sends nothing") {
  auto in = std::make_shared<FakeIn>();
  auto d = app::make_desktop_remote(in, std::make_shared<FakeClip>(), {}, [] { return true; });
  std::string bad;
  const auto r = d->input(nlohmann::json::parse(R"([{"t":"move","x":"SECRET123","y":0}])"), bad);
  CHECK_FALSE(r.ok);
  CHECK_FALSE(bad.empty());
  CHECK(bad.find("SECRET123") == std::string::npos);
  CHECK(in->mice == 0);
}

TEST_CASE("DesktopRemote: release_all lets go of a held button") {
  auto in = std::make_shared<FakeIn>();
  auto d = app::make_desktop_remote(in, std::make_shared<FakeClip>(), {}, [] { return true; });
  std::string bad;
  const auto r = d->input(nlohmann::json::parse(R"([{"t":"down","x":0.5,"y":0.5}])"), bad);
  CHECK(r.ok);
  CHECK(in->down == 1);
  d->release_all();
  CHECK(in->down == 0);
}

TEST_CASE("DesktopRemote: clipboard, lock and the secure desktop") {
  auto in = std::make_shared<FakeIn>();
  auto clip = std::make_shared<FakeClip>();
  bool locked = false;
  auto d = app::make_desktop_remote(in, clip, {}, [&] { return locked = true; });
  CHECK(d->clipboard_set("abc"));
  std::string code;
  CHECK(d->clipboard_get(code).value() == "abc");
  CHECK(d->lock());
  CHECK(locked);
  in->secure = true;
  CHECK_FALSE(d->clipboard_get(code).has_value());
  CHECK(code == "secure_desktop");
}

// Opt-in (MAX_DESKTOP_LIVE=1): the REAL capture + WIC encoder, called from a plain worker thread like the phone server's.  Capture only:
// nothing is injected and the frame is not kept.
TEST_CASE("DesktopRemote: live frame from a worker thread is a real JPEG" * doctest::skip(!std::getenv("MAX_DESKTOP_LIVE"))) {
  auto d = app::make_desktop_remote();
  std::string code;
  std::optional<ask::RemoteDesktop::Frame> f;
  std::thread([&] { f = d->frame(1600, 0, code); }).join();
  INFO("code=" << code);
  REQUIRE(f.has_value());
  CHECK(f->w > 0);
  CHECK(f->h > 0);
  REQUIRE(f->jpeg.size() > 1000);
  CHECK(f->jpeg[0] == 0xFF);
  CHECK(f->jpeg[1] == 0xD8);
  CHECK(f->jpeg[f->jpeg.size() - 2] == 0xFF);
  CHECK(f->jpeg.back() == 0xD9);
  MESSAGE("frame " << f->w << "x" << f->h << ", " << f->jpeg.size() << " bytes");
}
