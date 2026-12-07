// Opt-in (MAX_DESKTOP_LIVE=1) harness for the phone Remote screen: where the time goes (capture, encode) and the end-to-end frames/s
// through the REAL PhoneServer over HTTPS on loopback, with a temp data dir and a throw-away test certificate (never the owner's server,
// token, pairing file or data folder).  CAPTURE ONLY: the input backend is a fake, nothing is injected, no frame is kept.
#include <doctest/doctest.h>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <thread>

#include "app/phone_remote.hpp"
#include "ask/phone_cert.hpp"
#include "ask/phone_server.hpp"
#include "ask/tls.hpp"

using namespace max;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {
double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

struct NullIn : desktop::RemoteInputBackend {
  void mouse(double, double, int, int) override {}
  void keys(const std::vector<desktop::KeyEvent>&) override {}
  bool input_desktop_is_default() override { return true; }
};
struct NullClip : desktop::ClipboardBackend {
  std::string get() override { return {}; }
  void set(const std::string&) override {}
};
struct NullBridge : ask::PhoneBridge {
  std::optional<std::string> submit(const std::string&, const std::string&, std::string& why) override { why = "no"; return std::nullopt; }
  ask::PhoneTurnView poll(const std::string&, uint64_t, int, uint64_t& v) override { v = 0; return {}; }
  bool confirm(const std::string&, const std::string&, bool) override { return false; }
  void cancel(const std::string&) override {}
  std::optional<std::vector<uint8_t>> answer_audio(const std::string&) override { return std::nullopt; }
  std::string transcribe(const std::vector<float>&) override { return {}; }
};

struct Resp {
  int status = 0;
  std::string head;
  std::string body;
  std::string header(const std::string& n) const {
    const std::string k = "\r\n" + n + ": ";
    const size_t p = head.find(k);
    if (p == std::string::npos) return {};
    const size_t s = p + k.size();
    return head.substr(s, head.find("\r\n", s) - s);
  }
};

Resp https(uint16_t port, const std::string& pin, const std::string& raw) {
  Resp out;
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  DWORD tmo = 8000;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof tmo);
  if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { closesocket(s); return out; }
  std::string all;
  {
    ask::TlsStream tls(static_cast<uintptr_t>(s));
    std::string err;
    if (tls.connect(pin, 10, err)) {
      tls.write(raw);
      char buf[16384];
      for (;;) {
        const int n = tls.read(buf, sizeof buf, 10);
        if (n <= 0) break;
        all.append(buf, static_cast<size_t>(n));
      }
    }
    tls.shutdown();
  }
  closesocket(s);
  if (all.rfind("HTTP/1.1 ", 0) == 0) out.status = std::stoi(all.substr(9, 3));
  const size_t p = all.find("\r\n\r\n");
  if (p != std::string::npos) { out.head = all.substr(0, p + 2); out.body = all.substr(p + 4); }
  return out;
}
}  // namespace

TEST_CASE("remote live: display geometry (evidence for the pointer mapping)" * doctest::skip(!std::getenv("MAX_DESKTOP_LIVE"))) {
  struct Probe { DPI_AWARENESS_CONTEXT ctx; const char* name; };
  const Probe probes[] = {{DPI_AWARENESS_CONTEXT_UNAWARE, "unaware"}, {DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2, "per-monitor v2"}};
  std::printf("test process default awareness: %d (1=system, 2=per-monitor, 0=unaware)\n",
              static_cast<int>(GetAwarenessFromDpiAwarenessContext(GetThreadDpiAwarenessContext())));
  for (const auto& p : probes) {
    const auto old = SetThreadDpiAwarenessContext(p.ctx);
    std::printf("[%s] virtual screen x=%d y=%d w=%d h=%d  primary %dx%d  system dpi %u  monitors:", p.name, GetSystemMetrics(SM_XVIRTUALSCREEN),
                GetSystemMetrics(SM_YVIRTUALSCREEN), GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN),
                GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), GetDpiForSystem());
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM) -> BOOL {
      MONITORINFO mi{sizeof mi};
      GetMonitorInfoW(m, &mi);
      std::printf(" [%ld,%ld %ldx%ld]", mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top);
      return TRUE;
    }, 0);
    std::printf("\n");
    SetThreadDpiAwarenessContext(old);
  }
  std::fflush(stdout);
  CHECK(GetSystemMetrics(SM_CXVIRTUALSCREEN) > 0);
}

TEST_CASE("remote live: capture and encode timings" * doctest::skip(!std::getenv("MAX_DESKTOP_LIVE"))) {
  const auto grab = desktop::make_win32_grabber();
  const auto enc = desktop::make_wic_jpeg_encoder(0.72f, true);
  double g = 0, e = 0;
  size_t bytes = 0;
  int w = 0, h = 0, n = 0;
  for (int i = 0; i < 12; ++i) {
    auto t = Clock::now();
    const auto r = grab("screen");
    REQUIRE(r.image);
    const double gm = ms_since(t);
    const auto [sw, sh] = desktop::scaled_size(r.image->width, r.image->height, 1600);
    t = Clock::now();
    const auto jpg = enc(*r.image, sw, sh);
    const double em = ms_since(t);
    if (i == 0) continue;  // warm-up
    g += gm; e += em; bytes += jpg.size(); w = sw; h = sh; ++n;
  }
  std::printf("capture -> %dx%d: grab %.1f ms, scale+encode %.1f ms, %zu bytes per frame (averages of %d)\n", w, h, g / n, e / n, bytes / n, n);
  std::fflush(stdout);
  CHECK(n > 0);
}

TEST_CASE("remote live: end-to-end frames per second through the real phone server" * doctest::skip(!std::getenv("MAX_DESKTOP_LIVE"))) {
  const fs::path dir = fs::temp_directory_path() / ("max_remote_fps_" + std::to_string(GetCurrentProcessId()));
  fs::create_directories(dir);
  WSADATA wd;
  WSAStartup(MAKEWORD(2, 2), &wd);
  ask::PhoneCertOptions co;
  co.dir = dir;
  const std::wstring pid = std::to_wstring(GetCurrentProcessId());
  co.ca_key_name = L"Max-Phone-CA-TEST-fps-" + pid;
  co.leaf_key_name = L"Max-Phone-Leaf-TEST-fps-" + pid;
  co.ca_friendly = L"Max phone TEST CA (safe to delete) fps" + pid;
  co.leaf_friendly = L"Max phone TEST leaf (safe to delete) fps" + pid;
  co.ips = std::vector<uint32_t>{0xC0A80107u};
  co.host = L"MAXTEST";
  std::string err;
  auto cert = ask::PhoneCert::load_or_create(co, err);
  REQUIRE_MESSAGE(cert, err);
  {
    ask::PhonePairing pairing(dir);
    auto pin = std::make_shared<ask::ControlPin>(dir);
    REQUIRE(pin->set("482916"));
    auto desk = app::make_desktop_remote(std::make_shared<NullIn>(), std::make_shared<NullClip>(), {}, [] { return true; });
    ask::RemoteSessions::Opts ro;
    ro.enabled = true;
    auto rs = std::make_shared<ask::RemoteSessions>(ro, pin, desk);
    NullBridge bridge;
    ask::PhoneServerOptions o;
    o.port = 0;
    o.bind_ip = 0x7F000001;
    o.allow = {*ask::parse_cidr("127.0.0.0/8")};
    o.loopback_ok = true;
    o.remote = rs;
    ask::PhoneServer server(bridge, pairing, cert, o);
    REQUIRE_MESSAGE(server.start(err), err);
    const auto paired = pairing.redeem(pairing.new_code(), "Harness");
    REQUIRE(paired.ok);
    const std::string leaf = cert->leaf_sha256();
    const std::string auth = "Authorization: Bearer " + paired.token + "\r\n";
    const std::string pbody = R"({"pin":"482916"})";
    const Resp st = https(server.port(), leaf, "POST /api/remote/start HTTP/1.1\r\nHost: max\r\n" + auth + "Content-Type: application/json\r\nContent-Length: " + std::to_string(pbody.size()) + "\r\n\r\n" + pbody);
    REQUIRE(st.status == 200);
    const auto j = nlohmann::json::parse(st.body, nullptr, false);
    REQUIRE(j.is_object());
    const std::string sess = j["session"];
    const char* q_env = std::getenv("MAX_FPS_QUERY");  // e.g. "w=1170"
    const std::string query = q_env ? q_env : "w=1600";
    for (int mode = 0; mode < 6; ++mode) {
      const int depth = mode % 3 + 1;
      const bool use_etag = mode < 3;  // the first three: a quiet desktop (empty answers); the last three: every frame encoded
      Clock::time_point next = Clock::now();
      std::atomic<int> ok{0}, same{0}, other{0};
      std::atomic<long long> bytes{0};
      std::mutex mu;
      double lat = 0;
      std::string last_etag, rect;
      const auto t0 = Clock::now();
      std::vector<std::thread> th;
      for (int d = 0; d < depth; ++d)
        th.emplace_back([&] {
          while (ms_since(t0) < 6000) {
            std::string etag;
            {
              std::lock_guard lk(mu);
              if (use_etag) etag = last_etag;
              const auto at = std::max(next, Clock::now());  // the phone starts a request at most every 90 ms
              next = at + std::chrono::milliseconds(90);
              const auto wait = at - Clock::now();
              if (wait > std::chrono::milliseconds(0)) {
                mu.unlock();
                std::this_thread::sleep_for(wait);
                mu.lock();
              }
            }
            const auto t = Clock::now();
            const Resp r = https(server.port(), leaf, "GET /api/remote/frame?" + query + (etag.empty() ? "" : "&e=" + etag) + " HTTP/1.1\r\nHost: max\r\n" + auth + "X-Max-Session: " + sess + "\r\n\r\n");
            const double m = ms_since(t);
            std::lock_guard lk(mu);
            lat += m;
            if (r.status == 200) {
              ++ok;
              bytes += static_cast<long long>(r.body.size());
              last_etag = r.header("X-Max-Etag");
              rect = r.header("X-Max-Rect");
            } else if (r.status == 204) {
              ++same;
            } else {
              ++other;
            }
          }
        });
      for (auto& t : th) t.join();
      const double secs = ms_since(t0) / 1000.0;
      const int total = ok + same + other;
      std::printf("pipeline depth %d, %s (%s): %.1f frames/s (%d new, %d unchanged, %d other), avg %.0f ms/request, %lld KB/frame, rect=%s\n", depth, use_etag ? "quiet desktop" : "every frame encoded", query.c_str(),
                  total / secs, ok.load(), same.load(), other.load(), total ? lat / total : 0.0, ok ? bytes / ok / 1024 : 0LL, rect.c_str());
      std::fflush(stdout);
      std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    }
    rs->end_all("harness");
    server.stop();
  }
  cert.reset();
  ask::PhoneCert::destroy(co);
  WSACleanup();
  std::error_code ec;
  fs::remove_all(dir, ec);
}
