// maxapp: DesktopRemote (the PC side of the phone Remote screen) with fake backends: nothing is injected for real.
#include <doctest/doctest.h>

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
