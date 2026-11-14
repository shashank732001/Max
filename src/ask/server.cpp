#include "ask/server.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <chrono>
#include <format>

#include "ask/http.hpp"
#include "core/log.hpp"

namespace max::ask {

namespace {
using Clock = std::chrono::steady_clock;
constexpr SOCKET kInvalid = INVALID_SOCKET;

double since_s(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

bool send_all(SOCKET s, const std::string& data) {
  size_t off = 0;
  while (off < data.size()) {
    const int n = send(s, data.data() + static_cast<int>(off), static_cast<int>(data.size() - off), 0);
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

/// Wait until the socket is readable or `seconds` pass.
bool wait_readable(SOCKET s, double seconds) {
  fd_set fds;
  FD_ZERO(&fds);
  FD_SET(s, &fds);
  timeval tv;
  tv.tv_sec = static_cast<long>(seconds);
  tv.tv_usec = static_cast<long>((seconds - static_cast<long>(seconds)) * 1e6);
  return select(0, &fds, nullptr, nullptr, &tv) > 0;
}

/// Reply, then half-close and drain what the client is still sending (so a reply to an oversized or early-rejected
/// request is not destroyed by a connection reset), then close.
void finish(SOCKET s, const std::string& response) {
  send_all(s, response);
  shutdown(s, SD_SEND);
  char buf[4096];
  size_t drained = 0;
  const auto t0 = Clock::now();
  while (drained < 256 * 1024 && since_s(t0) < 1.0 && wait_readable(s, 0.2)) {
    const int n = recv(s, buf, sizeof buf, 0);
    if (n <= 0) break;
    drained += static_cast<size_t>(n);
  }
  closesocket(s);
}
}  // namespace

AskServer::AskServer(std::shared_ptr<AskService> service, std::string token, AskServerOptions opts)
    : service_(std::move(service)), token_(std::move(token)), opts_(opts) {}

AskServer::~AskServer() { stop(); }

bool AskServer::start(std::string& error) {
  if (listener_ != ~uintptr_t(0)) return true;
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    error = "WSAStartup failed";
    return false;
  }
  wsa_ = true;
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == kInvalid) {
    error = std::format("socket() failed ({})", WSAGetLastError());
    stop();
    return false;
  }
  const BOOL excl = TRUE;  // nobody else may share the port
  setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof excl);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // 127.0.0.1 only; never INADDR_ANY, never configurable
  addr.sin_port = htons(opts_.port);
  if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || listen(s, 8) != 0) {
    error = std::format("cannot listen on 127.0.0.1:{} (error {}; port in use?)", opts_.port, WSAGetLastError());
    closesocket(s);
    stop();
    return false;
  }
  sockaddr_in bound{};
  int len = sizeof bound;
  getsockname(s, reinterpret_cast<sockaddr*>(&bound), &len);
  port_ = ntohs(bound.sin_port);
  listener_ = static_cast<uintptr_t>(s);
  stopping_ = false;
  accept_thread_ = std::thread([this] { accept_loop(); });
  return true;
}

void AskServer::stop() {
  stopping_ = true;
  if (service_) service_->cancel();
  if (accept_thread_.joinable()) accept_thread_.join();
  if (listener_ != ~uintptr_t(0)) {
    closesocket(static_cast<SOCKET>(listener_));
    listener_ = ~uintptr_t(0);
  }
  {
    std::unique_lock lk(mu_);
    cv_.wait(lk, [&] { return active_ == 0; });
  }
  if (wsa_) {
    WSACleanup();
    wsa_ = false;
  }
}

void AskServer::accept_loop() {
  const SOCKET l = static_cast<SOCKET>(listener_);
  while (!stopping_) {
    if (!wait_readable(l, 0.2)) continue;
    SOCKET c = accept(l, nullptr, nullptr);
    if (c == kInvalid) continue;
    bool ok;
    {
      std::lock_guard lk(mu_);
      ok = active_ < opts_.max_connections;
      if (ok) ++active_;
    }
    if (!ok) {
      closesocket(c);
      continue;
    }
    try {
      std::thread([this, c] { serve(static_cast<uintptr_t>(c)); }).detach();
    } catch (const std::exception&) {
      closesocket(c);
      std::lock_guard lk(mu_);
      --active_;
      cv_.notify_all();
    }
  }
}

void AskServer::serve(uintptr_t sock) {
  const SOCKET s = static_cast<SOCKET>(sock);
  std::string response;
  try {
    const auto t0 = Clock::now();
    std::string buf;
    HeadResult hr;
    bool timed_out = false;
    char chunk[2048];
    // ---- receive the head (bounded in size and time)
    for (;;) {
      hr = parse_head(buf);
      if (hr.status != HeadStatus::Incomplete) break;
      const double left = opts_.request_timeout_s - since_s(t0);
      if (left <= 0 || !wait_readable(s, std::min(left, opts_.read_timeout_s))) {
        timed_out = true;
        break;
      }
      const int n = recv(s, chunk, sizeof chunk, 0);
      if (n <= 0) {
        timed_out = true;
        break;
      }
      buf.append(chunk, static_cast<size_t>(n));
    }
    if (timed_out) {
      closesocket(s);
    } else if (hr.status != HeadStatus::Ok) {
      finish(s, error_response(400, hr.status == HeadStatus::TooLarge ? "headers too large" : "malformed request"));
    } else {
      const HttpHead& head = hr.head;
      switch (route_request(head, token_)) {
        case Route::NotFound: response = error_response(404, "not found"); break;
        case Route::MethodNotAllowed: response = error_response(405, "use POST /ask"); break;
        case Route::Unauthorized: response = error_response(401, "missing or wrong token"); break;
        case Route::BadRequest: response = error_response(400, "a JSON body of 1 to 8192 bytes with Content-Length is required"); break;
        case Route::Proceed: break;
      }
      if (response.empty()) {
        // ---- receive the body
        std::string body = buf.substr(std::min(buf.size(), head.head_size));
        bool body_ok = true;
        while (body.size() < head.content_length) {
          const double left = opts_.request_timeout_s - since_s(t0);
          if (left <= 0 || !wait_readable(s, std::min(left, opts_.read_timeout_s))) {
            body_ok = false;
            break;
          }
          const int n = recv(s, chunk, sizeof chunk, 0);
          if (n <= 0) {
            body_ok = false;
            break;
          }
          body.append(chunk, static_cast<size_t>(n));
        }
        if (!body_ok) {
          closesocket(s);
          std::lock_guard lk(mu_);
          --active_;
          cv_.notify_all();
          return;
        }
        body.resize(head.content_length);
        const AskBody ab = parse_ask_body(body);
        if (!ab.ok) {
          response = error_response(400, ab.error);
        } else if (busy_.exchange(true)) {
          response = error_response(429, "another question is in progress");
        } else {
          const auto q0 = Clock::now();
          AskResult r;
          try {
            r = service_->ask(ab.text);
          } catch (const std::exception&) {
            r.status = AskResult::Status::NotReady;
          }
          busy_ = false;
          switch (r.status) {
            case AskResult::Status::Ok: response = answer_response(r.answer); break;
            case AskResult::Status::Busy: response = error_response(429, "another question is in progress"); break;
            case AskResult::Status::Timeout: response = error_response(504, "the answer took too long"); break;
            case AskResult::Status::NotReady: response = error_response(503, "the brain is not ready"); break;
          }
          log_info("ask", "question of {} bytes handled in {:.1f} s (status {})", ab.text.size(), since_s(q0),
                   static_cast<int>(r.status));
        }
      }
      finish(s, response);
    }
  } catch (const std::exception&) {
    closesocket(s);
  }
  std::lock_guard lk(mu_);
  --active_;
  cv_.notify_all();
}

}  // namespace max::ask
