#include "ask/lan_server.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <chrono>
#include <format>

#include "ask/http.hpp"
#include "core/log.hpp"

namespace max::ask {

namespace {
using Clock = std::chrono::steady_clock;
double now_s() { return std::chrono::duration<double>(Clock::now().time_since_epoch()).count(); }
constexpr SOCKET kInvalid = INVALID_SOCKET;

bool wait_readable(SOCKET s, double seconds) {
  fd_set fds;
  FD_ZERO(&fds);
  FD_SET(s, &fds);
  timeval tv;
  tv.tv_sec = static_cast<long>(seconds);
  tv.tv_usec = static_cast<long>((seconds - static_cast<long>(seconds)) * 1e6);
  return select(0, &fds, nullptr, nullptr, &tv) > 0;
}

/// Half-close and drain what the client still sends (so a reply to an early-rejected request is not destroyed by a reset).
void close_gracefully(SOCKET s) {
  shutdown(s, SD_SEND);
  char buf[4096];
  size_t drained = 0;
  const double t0 = now_s();
  while (drained < 256 * 1024 && now_s() - t0 < 1.0 && wait_readable(s, 0.2)) {
    const int n = recv(s, buf, sizeof buf, 0);
    if (n <= 0) break;
    drained += static_cast<size_t>(n);
  }
  closesocket(s);
}
}  // namespace

LanServer::LanServer(std::shared_ptr<AskService> service, std::string token, std::shared_ptr<LanCert> cert, LanServerOptions opts)
    : service_(std::move(service)),
      token_(std::move(token)),
      cert_(std::move(cert)),
      opts_(std::move(opts)),
      rate_(opts_.rate_max, opts_.rate_window_s),
      log_limit_(1, 30.0) {}

LanServer::~LanServer() { stop(); }

bool LanServer::start(std::string& error) {
  if (listener_ != ~uintptr_t(0)) return true;
  if (!cert_) {
    error = "no certificate";
    return false;
  }
  creds_ = std::make_unique<TlsServerCreds>(*cert_, error);
  if (!creds_->ok()) {
    creds_.reset();
    return false;
  }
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
  const BOOL excl = TRUE;
  setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof excl);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(opts_.bind_ip);  // 0 = INADDR_ANY (IPv4 only)
  addr.sin_port = htons(opts_.port);
  if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || listen(s, 8) != 0) {
    error = std::format("cannot listen on {}:{} (error {}; port in use?)", format_ipv4(opts_.bind_ip), opts_.port, WSAGetLastError());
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

void LanServer::stop() {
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
  creds_.reset();
  if (wsa_) {
    WSACleanup();
    wsa_ = false;
  }
}

bool LanServer::peer_allowed(uint32_t ip) {
  if (!opts_.allow.empty()) return lan_peer_allowed(ip, opts_.allow, opts_.loopback_ok);
  std::vector<Cidr> list;
  {
    std::lock_guard lk(mu_);
    if (now_s() - default_allow_at_ > 30.0) {  // the Wi-Fi may change: look again every 30 s
      default_allow_ = same_subnet24(local_private_ipv4s());
      default_allow_at_ = now_s();
    }
    list = default_allow_;
  }
  return lan_peer_allowed(ip, list, opts_.loopback_ok);
}

void LanServer::accept_loop() {
  const SOCKET l = static_cast<SOCKET>(listener_);
  while (!stopping_) {
    if (!wait_readable(l, 0.2)) continue;
    sockaddr_in peer{};
    int plen = sizeof peer;
    SOCKET c = accept(l, reinterpret_cast<sockaddr*>(&peer), &plen);
    if (c == kInvalid) continue;
    const uint32_t ip = peer.sin_family == AF_INET ? ntohl(peer.sin_addr.s_addr) : 0;
    // The allowlist decides before anything else, TLS included.
    if (ip == 0 || !peer_allowed(ip)) {
      closesocket(c);
      if (log_limit_.allow(ip, now_s())) log_info("ask-lan", "rejected a connection from {} (not in the allowlist)", format_ipv4(ip));
      continue;
    }
    bool ok;
    {
      std::lock_guard lk(mu_);
      const auto it = per_ip_.find(ip);  // find, not [], so a refused peer leaves no entry behind
      ok = active_ < opts_.max_connections && (it == per_ip_.end() || it->second < opts_.max_per_peer);  // one idle host must not hold every slot
      if (ok) { ++active_; ++per_ip_[ip]; }
    }
    if (!ok) {
      closesocket(c);
      continue;
    }
    try {
      std::thread([this, c, ip] { serve(static_cast<uintptr_t>(c), ip); }).detach();
    } catch (const std::exception&) {
      closesocket(c);
      std::lock_guard lk(mu_);
      --active_;
      if (--per_ip_[ip] <= 0) per_ip_.erase(ip);
      cv_.notify_all();
    }
  }
}

void LanServer::serve(uintptr_t sock, uint32_t ip) {
  const SOCKET s = static_cast<SOCKET>(sock);
  const std::string who = format_ipv4(ip);
  try {
    const DWORD snd = static_cast<DWORD>(opts_.idle_timeout_s * 1000);  // a client that never reads cannot hold the thread
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&snd), sizeof snd);
    TlsStream tls(sock, &stopping_);
    std::string err;
    if (!tls.accept(*creds_, opts_.handshake_timeout_s, err)) {
      if (log_limit_.allow(ip, now_s())) log_info("ask-lan", "TLS handshake with {} failed: {}", who, err);
      tls.abandon();
      closesocket(s);
    } else {
      const double t0 = now_s();
      std::string buf;
      HeadResult hr;
      bool dropped = false;
      char chunk[2048];
      // ---- the head (bounded in size and time)
      for (;;) {
        hr = parse_head(buf);
        if (hr.status != HeadStatus::Incomplete) break;
        const double left = opts_.request_timeout_s - (now_s() - t0);
        const int n = left > 0 ? tls.read(chunk, sizeof chunk, std::min(left, opts_.idle_timeout_s)) : -2;
        if (n <= 0) {
          dropped = true;
          break;
        }
        buf.append(chunk, static_cast<size_t>(n));
      }
      std::string response;
      if (!dropped) {
        if (hr.status != HeadStatus::Ok) {
          response = error_response(400, hr.status == HeadStatus::TooLarge ? "headers too large" : "malformed request");
        } else if (!rate_.allow(ip, now_s())) {
          response = error_response(429, "too many requests from this address");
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
            std::string body = buf.substr(std::min(buf.size(), head.head_size));
            while (body.size() < head.content_length) {
              const double left = opts_.request_timeout_s - (now_s() - t0);
              const int n = left > 0 ? tls.read(chunk, sizeof chunk, std::min(left, opts_.idle_timeout_s)) : -2;
              if (n <= 0) {
                dropped = true;
                break;
              }
              body.append(chunk, static_cast<size_t>(n));
            }
            if (!dropped) {
              body.resize(head.content_length);
              const AskBody ab = parse_ask_body(body);
              if (!ab.ok) {
                response = error_response(400, ab.error);
              } else {
                const double q0 = now_s();
                AskResult r;
                try {
                  r = service_->ask(ab.text);
                } catch (const std::exception&) {
                  r.status = AskResult::Status::NotReady;
                }
                switch (r.status) {
                  case AskResult::Status::Ok: response = answer_response(r.answer); break;
                  case AskResult::Status::Busy: response = error_response(429, "another question is in progress"); break;
                  case AskResult::Status::Timeout: response = error_response(504, "the answer took too long"); break;
                  case AskResult::Status::NotReady: response = error_response(503, "the brain is not ready"); break;
                }
                log_info("ask-lan", "question of {} bytes from {} handled in {:.1f} s (status {})", ab.text.size(), who, now_s() - q0,
                         static_cast<int>(r.status));
              }
            }
          }
        }
      }
      if (dropped) {
        tls.shutdown();
        closesocket(s);
      } else {
        tls.write(response);
        tls.shutdown();
        close_gracefully(s);
      }
    }
  } catch (const std::exception&) {
    closesocket(s);
  }
  std::lock_guard lk(mu_);
  --active_;
  if (--per_ip_[ip] <= 0) per_ip_.erase(ip);
  cv_.notify_all();
}

}  // namespace max::ask
