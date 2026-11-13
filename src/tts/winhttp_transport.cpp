#include "tts/winhttp_transport.hpp"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>

#include "core/util.hpp"

namespace max::tts {

namespace {

/// A WinHTTP request handle that another thread may close to abort a blocking call.
class RequestHandle {
 public:
  explicit RequestHandle(HINTERNET h) : h_(h) {}
  ~RequestHandle() { close(); }
  RequestHandle(const RequestHandle&) = delete;
  RequestHandle& operator=(const RequestHandle&) = delete;
  HINTERNET get() const { return h_.load(); }
  void close() {
    if (HINTERNET h = h_.exchange(nullptr)) WinHttpCloseHandle(h);
  }

 private:
  std::atomic<HINTERNET> h_;
};

HttpResult net_error(DWORD err) {
  HttpResult r;
  if (err == ERROR_WINHTTP_TIMEOUT) {
    r.error = NetError::Timeout;
    r.detail = "timeout";
  } else {
    r.error = NetError::Network;
    r.detail = "WinHTTP error " + std::to_string(err);
  }
  return r;
}

}  // namespace

WinHttpTransport::WinHttpTransport(std::string base_url, double connect_timeout_s, double read_timeout_s)
    : base_url_(std::move(base_url)),
      connect_ms_(static_cast<int>(connect_timeout_s * 1000)),
      read_ms_(static_cast<int>(read_timeout_s * 1000)) {}

WinHttpTransport::~WinHttpTransport() { close(); }

void WinHttpTransport::close() {
  std::lock_guard lk(mu_);
  if (connection_) WinHttpCloseHandle(connection_);
  if (session_) WinHttpCloseHandle(session_);
  connection_ = session_ = nullptr;
}

bool WinHttpTransport::ensure_connected(HttpResult& fail) {
  std::lock_guard lk(mu_);
  if (!parsed_) {
    const std::wstring url = widen(base_url_);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof uc;
    wchar_t host[256] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 255;
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) {
      fail = net_error(GetLastError());
      fail.detail = "bad base URL";
      return false;
    }
    host_ = host;
    port_ = uc.nPort;
    secure_ = uc.nScheme == INTERNET_SCHEME_HTTPS;
    parsed_ = true;
  }
  if (!session_) {
    session_ = WinHttpOpen(L"max-cpp", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session_) {
      fail = net_error(GetLastError());
      return false;
    }
    WinHttpSetTimeouts(session_, 5000, connect_ms_, 10000, read_ms_);
  }
  if (!connection_) {
    connection_ = WinHttpConnect(session_, host_.c_str(), port_, 0);
    if (!connection_) {
      fail = net_error(GetLastError());
      return false;
    }
  }
  return true;
}

HttpResult WinHttpTransport::request(const HttpRequest& req, const ChunkSink& on_chunk) {
  HttpResult fail;
  if (!ensure_connected(fail)) return fail;
  HINTERNET conn;
  {
    std::lock_guard lk(mu_);
    conn = connection_;
  }
  if (!conn) return net_error(ERROR_WINHTTP_OPERATION_CANCELLED);
  const std::wstring method = widen(req.method), target = widen(req.target);
  RequestHandle rq(WinHttpOpenRequest(conn, method.c_str(), target.c_str(), nullptr, WINHTTP_NO_REFERER,
                                      WINHTTP_DEFAULT_ACCEPT_TYPES, secure_ ? WINHTTP_FLAG_SECURE : 0));
  if (!rq.get()) return net_error(GetLastError());
  if (req.cancel) req.cancel->set_hook([&rq] { rq.close(); });
  struct Unhook {
    const HttpRequest& r;
    ~Unhook() {
      if (r.cancel) r.cancel->clear_hook();
    }
  } unhook{req};

  std::string headers;
  for (const auto& [k, v] : req.headers) headers += k + ": " + v + "\r\n";
  const std::wstring wh = widen(headers);
  const DWORD body_len = static_cast<DWORD>(req.body.size());
  HINTERNET h = rq.get();
  if (!h) return net_error(ERROR_WINHTTP_OPERATION_CANCELLED);
  if (!WinHttpSendRequest(h, wh.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : wh.c_str(), static_cast<DWORD>(wh.size()),
                          body_len ? const_cast<char*>(req.body.data()) : WINHTTP_NO_REQUEST_DATA, body_len, body_len, 0))
    return net_error(GetLastError());
  if (!WinHttpReceiveResponse(rq.get(), nullptr)) return net_error(GetLastError());
  DWORD status = 0, sz = sizeof status;
  if (!WinHttpQueryHeaders(rq.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                           &status, &sz, WINHTTP_NO_HEADER_INDEX))
    return net_error(GetLastError());
  HttpResult res;
  res.status = static_cast<int>(status);
  uint8_t buf[4096];
  for (;;) {
    DWORD got = 0, avail = 0;
    HINTERNET cur = rq.get();
    // WinHttpReadData may wait until the whole buffer is filled; asking what is available first hands every piece of
    // audio over as soon as it arrives (first-audio latency).
    if (!cur || !WinHttpQueryDataAvailable(cur, &avail) ||
        (avail > 0 && !WinHttpReadData(cur, buf, std::min<DWORD>(avail, sizeof buf), &got))) {
      const DWORD err = cur ? GetLastError() : ERROR_WINHTTP_OPERATION_CANCELLED;
      if (req.cancel && req.cancel->cancelled()) return res;  // abandoned on purpose
      HttpResult e = net_error(err);
      e.status = res.status;
      return e;
    }
    if (got == 0) break;
    if (res.status == 200) {
      if (!on_chunk(buf, got)) break;
    } else if (res.body.size() < 4096) {
      res.body.append(reinterpret_cast<const char*>(buf), std::min<size_t>(got, 4096 - res.body.size()));
      if (res.body.size() >= 4096) break;
    }
  }
  return res;
}

}  // namespace max::tts
