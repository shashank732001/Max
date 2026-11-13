// WinHttpTransport and Voice over real sockets against a tiny local HTTP server (plain http on 127.0.0.1: no
// internet, no TLS, no ElevenLabs).
#include <doctest/doctest.h>

#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "fakes.hpp"
#include "tts/winhttp_transport.hpp"

using namespace max::tts;

namespace {

class Server {
 public:
  struct Req {
    std::string head, body;
    int index = 0;
  };
  using Handler = std::function<void(SOCKET, const Req&, Server&)>;

  explicit Server(Handler h) : handler_(std::move(h)) {
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
    listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof a);
    int len = sizeof a;
    getsockname(listen_, reinterpret_cast<sockaddr*>(&a), &len);
    port = ntohs(a.sin_port);
    listen(listen_, 8);
    acceptor_ = std::thread([this] {
      while (!stopping) {
        SOCKET c = accept(listen_, nullptr, nullptr);
        if (c == INVALID_SOCKET) break;
        ++connections;
        std::lock_guard lk(mu_);
        conns_.push_back(c);
        workers_.emplace_back([this, c] { serve(c); });
      }
    });
  }
  ~Server() {
    stopping = true;
    closesocket(listen_);
    {
      std::lock_guard lk(mu_);
      for (SOCKET c : conns_) shutdown(c, SD_BOTH);
    }
    acceptor_.join();
    for (auto& t : workers_) t.join();
    for (SOCKET c : conns_) closesocket(c);
    WSACleanup();
  }

  static void send_all(SOCKET s, const std::string& d) {
    size_t at = 0;
    while (at < d.size()) {
      const int n = send(s, d.data() + at, static_cast<int>(d.size() - at), 0);
      if (n <= 0) return;
      at += static_cast<size_t>(n);
    }
  }
  static void send_chunked_headers(SOCKET s) {
    send_all(s, "HTTP/1.1 200 OK\r\nContent-Type: audio/pcm\r\nTransfer-Encoding: chunked\r\n\r\n");
  }
  static void send_chunk(SOCKET s, const std::string& d) {
    char h[32];
    std::snprintf(h, sizeof h, "%zx\r\n", d.size());
    send_all(s, std::string(h) + d + "\r\n");
  }

  int port = 0;
  std::atomic<int> connections{0}, requests{0};
  std::atomic<bool> stopping{false};
  std::mutex log_mu;
  std::vector<Req> seen;

 private:
  void serve(SOCKET c) {
    std::string buf;
    char tmp[4096];
    for (;;) {
      size_t end;
      while ((end = buf.find("\r\n\r\n")) == std::string::npos) {
        const int n = recv(c, tmp, sizeof tmp, 0);
        if (n <= 0) return;
        buf.append(tmp, static_cast<size_t>(n));
      }
      Req r;
      r.head = buf.substr(0, end);
      buf.erase(0, end + 4);
      size_t cl = 0;
      if (auto p = r.head.find("Content-Length: "); p != std::string::npos) cl = std::stoul(r.head.substr(p + 16));
      while (buf.size() < cl) {
        const int n = recv(c, tmp, sizeof tmp, 0);
        if (n <= 0) return;
        buf.append(tmp, static_cast<size_t>(n));
      }
      r.body = buf.substr(0, cl);
      buf.erase(0, cl);
      r.index = requests++;
      {
        std::lock_guard lk(log_mu);
        seen.push_back(r);
      }
      handler_(c, r, *this);
      if (stopping) return;
    }
  }

  Handler handler_;
  SOCKET listen_ = INVALID_SOCKET;
  std::thread acceptor_;
  std::mutex mu_;
  std::vector<SOCKET> conns_;
  std::vector<std::thread> workers_;
};

std::string pcm_string(size_t samples) {
  auto v = fake::ramp(samples);
  return std::string(reinterpret_cast<const char*>(v.data()), v.size() * 2);
}

void send_status(SOCKET s, int status, const std::string& body) {
  Server::send_all(s, "HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Type: application/json\r\nContent-Length: " +
                          std::to_string(body.size()) + "\r\n\r\n" + body);
}

HttpRequest post(const std::string& body = "{}", std::shared_ptr<CancelToken> tok = nullptr) {
  HttpRequest r;
  r.target = "/v1/text-to-speech/voice/stream?output_format=pcm_24000";
  r.headers = {{"xi-api-key", "KEY-123"}, {"Content-Type", "application/json"}};
  r.body = body;
  r.cancel = std::move(tok);
  return r;
}

}  // namespace

TEST_CASE("winhttp: chunked PCM streams through, odd splits intact; request is well formed; connection is reused") {
  const std::string data = pcm_string(9001);
  Server srv([&](SOCKET s, const Server::Req&, Server&) {
    Server::send_chunked_headers(s);
    size_t at = 0, i = 0;
    const size_t sizes[] = {1, 3, 4095, 7, 2000, 13};
    while (at < data.size()) {
      const size_t n = std::min(sizes[i++ % 6], data.size() - at);
      Server::send_chunk(s, data.substr(at, n));
      at += n;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    Server::send_all(s, "0\r\n\r\n");
  });
  WinHttpTransport t("http://127.0.0.1:" + std::to_string(srv.port), 2.0, 5.0);
  for (int round = 0; round < 3; ++round) {
    std::string got;
    size_t pieces = 0;
    auto res = t.request(post(R"({"text":"hi"})"), [&](const uint8_t* p, size_t n) {
      got.append(reinterpret_cast<const char*>(p), n);
      ++pieces;
      return true;
    });
    CHECK(res.error == NetError::None);
    CHECK(res.status == 200);
    CHECK(got == data);
    CHECK(pieces > 1);
  }
  CHECK(srv.connections.load() == 1);  // keep-alive: one connection for three sentences
  REQUIRE(srv.seen.size() == 3);
  const auto& h = srv.seen[0].head;
  CHECK(h.starts_with("POST /v1/text-to-speech/voice/stream?output_format=pcm_24000 HTTP/1.1"));
  CHECK(h.find("xi-api-key: KEY-123") != std::string::npos);
  CHECK(h.find("Content-Type: application/json") != std::string::npos);
  CHECK(srv.seen[0].body == R"({"text":"hi"})");
}

TEST_CASE("winhttp: a non-200 answer returns its status and body, not chunks") {
  for (int status : {401, 402, 429, 400, 500}) {
    Server srv([&](SOCKET s, const Server::Req&, Server&) { send_status(s, status, R"({"detail":{"status":"s","message":"m"}})"); });
    WinHttpTransport t("http://127.0.0.1:" + std::to_string(srv.port), 2.0, 5.0);
    int chunks = 0;
    auto res = t.request(post(), [&](const uint8_t*, size_t) {
      ++chunks;
      return true;
    });
    CHECK(res.status == status);
    CHECK(res.error == NetError::None);
    CHECK(res.body == R"({"detail":{"status":"s","message":"m"}})");
    CHECK(chunks == 0);
  }
}

TEST_CASE("winhttp: a stalled stream hits the read timeout") {
  Server srv([&](SOCKET s, const Server::Req&, Server& self) {
    Server::send_chunked_headers(s);
    Server::send_chunk(s, pcm_string(100));
    while (!self.stopping) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  });
  WinHttpTransport t("http://127.0.0.1:" + std::to_string(srv.port), 2.0, 0.5);
  size_t got = 0;
  const auto t0 = std::chrono::steady_clock::now();
  auto res = t.request(post(), [&](const uint8_t*, size_t n) {
    got += n;
    return true;
  });
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  CHECK(res.error == NetError::Timeout);
  CHECK(got == 200);
  CHECK(secs < 4.0);
}

TEST_CASE("winhttp: cancelling from another thread aborts a stalled request at once") {
  Server srv([&](SOCKET s, const Server::Req&, Server& self) {
    Server::send_chunked_headers(s);
    Server::send_chunk(s, pcm_string(100));
    while (!self.stopping) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  });
  WinHttpTransport t("http://127.0.0.1:" + std::to_string(srv.port), 2.0, 20.0);
  auto tok = std::make_shared<CancelToken>();
  std::thread canceller([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    tok->cancel();
  });
  const auto t0 = std::chrono::steady_clock::now();
  auto res = t.request(post("{}", tok), [](const uint8_t*, size_t) { return true; });
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  canceller.join();
  CHECK(secs < 3.0);
  CHECK(res.error == NetError::None);  // abandoned on purpose: not a failure
}

TEST_CASE("winhttp: a dropped connection and an unreachable port are network errors") {
  {
    Server srv([&](SOCKET s, const Server::Req&, Server&) { closesocket(s); });
    WinHttpTransport t("http://127.0.0.1:" + std::to_string(srv.port), 2.0, 2.0);
    auto res = t.request(post(), [](const uint8_t*, size_t) { return true; });
    CHECK(res.error != NetError::None);
    CHECK(res.status == 0);
  }
  WinHttpTransport t("http://127.0.0.1:1", 1.0, 1.0);
  auto res = t.request(post(), [](const uint8_t*, size_t) { return true; });
  CHECK(res.error != NetError::None);
}

TEST_CASE("winhttp + voice: sentences stream from a local server, errors fall back, the breaker holds") {
  const auto pcm = fake::ramp(24000);
  const std::string data(reinterpret_cast<const char*>(pcm.data()), pcm.size() * 2);
  std::atomic<int> mode{200};
  Server srv([&](SOCKET s, const Server::Req&, Server&) {
    if (mode == 200) {
      Server::send_chunked_headers(s);
      for (size_t at = 0; at < data.size(); at += 3001) Server::send_chunk(s, data.substr(at, 3001));
      Server::send_all(s, "0\r\n\r\n");
    } else {
      send_status(s, mode, R"({"detail":{"status":"invalid_api_key","message":"x"}})");
    }
  });
  max::tts::TtsSettings st;
  st.base_url = "http://127.0.0.1:" + std::to_string(srv.port);
  fake::Outs outs;
  auto offline = std::make_shared<fake::Offline>();
  VoiceDeps d;
  d.make_out = outs.factory();
  d.offline = offline;
  Voice v(st, "KEY", d);
  v.say("One.");
  auto made = outs.list();
  REQUIRE(made.size() == 1);
  CHECK(made[0]->samples == pcm);
  CHECK(offline->renders.load() == 0);
  v.say("Two.");
  CHECK(srv.connections.load() == 1);  // the same connection served both sentences
  mode = 401;
  v.say("Three.");
  CHECK(offline->renders.load() == 1);
  CHECK(v.elevenlabs_paused());
  const int before = srv.requests.load();
  v.say("Four.");
  CHECK(srv.requests.load() == before);
  CHECK(offline->renders.load() == 2);
  // The key travelled in the header only.
  std::lock_guard lk(srv.log_mu);
  CHECK(srv.seen[0].head.find("xi-api-key: KEY") != std::string::npos);
  CHECK(srv.seen[0].body.find("KEY") == std::string::npos);
}
