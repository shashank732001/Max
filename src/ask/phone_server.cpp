#include "ask/phone_server.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "ask/http.hpp"
#include "ask/phone_assets.hpp"
#include "ask/phone_upload.hpp"
#include "core/log.hpp"

namespace max::ask {

using nlohmann::json;

/// What /api/ask/result needs: each device's most recent Siri turn (and whether its final answer already went out in /api/ask),
/// and the short spoken replies made so far.
struct SiriState {
  std::mutex mu;
  struct Last {
    std::string tid;
    bool delivered = false;
  };
  std::map<std::string, Last> last;                     // by device id
  std::map<std::string, std::vector<uint8_t>> speech;   // text -> WAV
};

/// Remote screen limits (docs/PHONE_PLAN.md).  Keyed by a hash of the device id (frame, input, clipboard) or by the peer address (start).
struct RemoteLimits {
  RateLimiter start{5, 60.0}, frames{24, 1.0}, inputs{25, 1.0}, events{3000, 60.0}, clip{1, 1.0};
};

namespace {
using Clock = std::chrono::steady_clock;
double now_s() { return std::chrono::duration<double>(Clock::now().time_since_epoch()).count(); }
constexpr SOCKET kInvalid = INVALID_SOCKET;
constexpr size_t kMaxAudioBytes = 1024 * 1024;  // 1 MB (30 s of 16 kHz PCM16 is 960000)
constexpr size_t kMaxJsonBytes = kMaxBodyBytes;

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
void close_gracefully(SOCKET s, size_t max_drain = 256 * 1024, double max_s = 1.0) {  // the limits keep a hostile client from holding a slot
  shutdown(s, SD_SEND);
  char buf[4096];
  size_t drained = 0;
  const double t0 = now_s();
  while (drained < max_drain && now_s() - t0 < max_s && wait_readable(s, 0.2)) {
    const int n = recv(s, buf, sizeof buf, 0);
    if (n <= 0) break;
    drained += static_cast<size_t>(n);
  }
  closesocket(s);
}

const char* status_text(int s) {
  switch (s) {
    case 200: return "OK";
    case 201: return "Created";
    case 204: return "No Content";
    case 202: return "Accepted";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 415: return "Unsupported Media Type";
    case 422: return "Unprocessable Entity";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 507: return "Insufficient Storage";
    default: return "Service Unavailable";
  }
}

/// Status line + security headers + body.  `api`: no-store (everything under /api); the web app files revalidate.
std::string respond(int status, std::string_view type, std::string_view body, bool api, std::string_view extra = {}) {
  std::string r = std::format("HTTP/1.1 {} {}\r\nContent-Type: {}\r\nContent-Length: {}\r\nConnection: close\r\n", status, status_text(status), type, body.size());
  r += "Content-Security-Policy: default-src 'self'; media-src 'self' blob:; img-src 'self' blob:; connect-src 'self'; object-src 'none'; base-uri 'none'; "
       "form-action 'self'; frame-ancestors 'none'\r\n"
       "X-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\nReferrer-Policy: no-referrer\r\n";
  r += api ? "Cache-Control: no-store\r\n" : "Cache-Control: no-cache\r\n";
  r += extra;
  r += "\r\n";
  r += body;
  return r;
}

std::string json_text(const json& j) { return j.dump(-1, ' ', false, json::error_handler_t::replace); }
std::string json_response(int status, const json& j) { return respond(status, "application/json", json_text(j), true); }
std::string err(int status, std::string_view msg, std::string_view extra = {}) { return respond(status, "application/json", json_text({{"error", std::string(msg)}}), true, extra); }

enum class Kind { NotFound, BadMethod, Static, CaCer, Pair, Status, Say, Ask, AskConfirm, AskResult, Listen, Upload, TurnGet, TurnAudio, Confirm, Cancel,
  RemStatus, RemStart, RemEnd, RemFrame, RemInput, RemClipGet, RemClipSet, RemLock };
struct Routed {
  Kind kind = Kind::NotFound;
  std::string path;     // without the query
  std::string query;
  std::string id;       // turn id for TurnGet / TurnAudio
  const char* allow = "";  // for 405
};

bool valid_turn_id(std::string_view id) {
  return !id.empty() && id.size() <= 64 && std::all_of(id.begin(), id.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_'; });
}

Routed classify(const HttpHead& h) {
  Routed r;
  const size_t q = h.target.find('?');
  r.path = h.target.substr(0, q);
  if (q != std::string::npos) r.query = h.target.substr(q + 1);
  auto pick = [&](Kind k, const char* method) {
    if (h.method == method) r.kind = k;
    else {
      r.kind = Kind::BadMethod;
      r.allow = method;
    }
  };
  const std::string& p = r.path;
  if (p == "/ca.cer") pick(Kind::CaCer, "GET");
  else if (p == "/api/pair") pick(Kind::Pair, "POST");
  else if (p == "/api/status") pick(Kind::Status, "GET");
  else if (p == "/api/say") pick(Kind::Say, "POST");
  else if (p == "/api/ask") pick(Kind::Ask, "POST");
  else if (p == "/api/ask/confirm") pick(Kind::AskConfirm, "POST");
  else if (p == "/api/ask/result") pick(Kind::AskResult, "POST");
  else if (p == "/api/listen") pick(Kind::Listen, "POST");
  else if (p == "/api/upload") pick(Kind::Upload, "POST");
  else if (p == "/api/confirm") pick(Kind::Confirm, "POST");
  else if (p == "/api/cancel") pick(Kind::Cancel, "POST");
  else if (p == "/api/remote/status") pick(Kind::RemStatus, "GET");
  else if (p == "/api/remote/start") pick(Kind::RemStart, "POST");
  else if (p == "/api/remote/end") pick(Kind::RemEnd, "POST");
  else if (p == "/api/remote/frame") pick(Kind::RemFrame, "GET");
  else if (p == "/api/remote/input") pick(Kind::RemInput, "POST");
  else if (p == "/api/remote/lock") pick(Kind::RemLock, "POST");
  else if (p == "/api/remote/clipboard") {
    if (h.method == "GET") r.kind = Kind::RemClipGet;
    else if (h.method == "POST") r.kind = Kind::RemClipSet;
    else {
      r.kind = Kind::BadMethod;
      r.allow = "GET, POST";
    }
  } else if (p.rfind("/api/turn/", 0) == 0) {
    std::string rest = p.substr(10);
    bool audio = false;
    if (rest.size() > 6 && rest.compare(rest.size() - 6, 6, "/audio") == 0) {
      audio = true;
      rest.resize(rest.size() - 6);
    }
    if (valid_turn_id(rest)) {
      r.id = rest;
      pick(audio ? Kind::TurnAudio : Kind::TurnGet, "GET");
    }
  } else if (find_phone_asset(p)) pick(Kind::Static, "GET");
  return r;
}

/// ?since=<uint>&wait=<ms> (both optional).  False on a malformed value.
bool parse_poll_query(const std::string& q, uint64_t& since, int& wait_ms) {
  since = 0;
  wait_ms = 0;
  size_t pos = 0;
  while (pos < q.size()) {
    size_t amp = q.find('&', pos);
    if (amp == std::string::npos) amp = q.size();
    const std::string kv = q.substr(pos, amp - pos);
    pos = amp + 1;
    if (kv.empty()) continue;
    const size_t eq = kv.find('=');
    const std::string k = kv.substr(0, eq), v = eq == std::string::npos ? "" : kv.substr(eq + 1);
    if (k != "since" && k != "wait") continue;
    if (v.empty() || v.size() > 15 || !std::all_of(v.begin(), v.end(), [](char c) { return c >= '0' && c <= '9'; })) return false;
    const uint64_t n = std::stoull(v);
    if (k == "since") since = n;
    else wait_ms = static_cast<int>(std::min<uint64_t>(n, 1'000'000));
  }
  return true;
}

bool iequals_prefix(std::string_view s, std::string_view prefix) {
  if (s.size() < prefix.size()) return false;
  for (size_t i = 0; i < prefix.size(); ++i)
    if (std::tolower(static_cast<unsigned char>(s[i])) != std::tolower(static_cast<unsigned char>(prefix[i]))) return false;
  return true;
}

std::string lower(std::string s) {
  for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

/// True when `s` nests arrays/objects deeper than `max_depth` (a cheap scan; strings are skipped).  nlohmann copies and walks a value
/// recursively, so a few thousand '[' in an 8 KB body could exhaust a connection thread's stack.
bool json_too_deep(std::string_view s, int max_depth) {
  int depth = 0;
  bool in_str = false, esc = false;
  for (const char c : s) {
    if (in_str) {
      if (esc) esc = false;
      else if (c == '\\') esc = true;
      else if (c == '"') in_str = false;
    } else if (c == '"') {
      in_str = true;
    } else if (c == '[' || c == '{') {
      if (++depth > max_depth) return true;
    } else if ((c == ']' || c == '}') && depth > 0) {
      --depth;
    }
  }
  return false;
}

/// A JSON object body, or null (also null for a body nested more than 16 levels: no route needs more than 3).
json parse_object(const std::string& body) {
  if (json_too_deep(body, 16)) return json();
  json j = json::parse(body, nullptr, false);
  if (!j.is_object()) return json();
  return j;
}

/// DNS-rebinding / CSRF guard: Host must name this PC the way a phone would (IPv4 literal, localhost, "name" or "name.local", never a
/// public domain an attacker's page could re-point here), and an Origin header, when sent, must be this very origin.
bool host_origin_ok(const HttpHead& h, bool tailscale) {
  const auto it = h.headers.find("host");
  if (it == h.headers.end()) return false;
  std::string host = lower(it->second);
  const size_t colon = host.rfind(':');
  if (colon != std::string::npos) {
    const std::string port = host.substr(colon + 1);
    if (port.empty() || port.size() > 5 || !std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; })) return false;
    host.resize(colon);
  }
  if (host.empty() || !std::all_of(host.begin(), host.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-'; })) return false;
  const bool ipv4 = std::all_of(host.begin(), host.end(), [](char c) { return (c >= '0' && c <= '9') || c == '.'; }) && std::count(host.begin(), host.end(), '.') == 3;
  const bool local = host.find('.') == std::string::npos || (host.size() > 6 && host.compare(host.size() - 6, 6, ".local") == 0);
  const bool ts_name = tailscale && host.size() > 7 && host.compare(host.size() - 7, 7, ".ts.net") == 0;
  if (!ipv4 && !local && !ts_name) return false;
  const auto o = h.headers.find("origin");
  return o == h.headers.end() || lower(o->second) == "https://" + lower(it->second);
}

// ------------------------------------------------------------------------------------------------ photo upload
std::string query_value(const std::string& q, std::string_view key) {
  size_t pos = 0;
  while (pos < q.size()) {
    size_t amp = q.find('&', pos);
    if (amp == std::string::npos) amp = q.size();
    const std::string_view kv(q.data() + pos, amp - pos);
    pos = amp + 1;
    if (kv.size() > key.size() && kv.compare(0, key.size(), key) == 0 && kv[key.size()] == '=') return url_decode(kv.substr(key.size() + 1));
  }
  return {};
}

std::string utc_stamp() {
  const std::time_t t = std::time(nullptr);
  std::tm tm{};
  gmtime_s(&tm, &t);
  return std::format("{:04}{:02}{:02}-{:02}{:02}{:02}", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

std::wstring widen(const std::string& u8) {
  if (u8.empty()) return {};
  std::wstring w(static_cast<size_t>(MultiByteToWideChar(CP_UTF8, 0, u8.data(), static_cast<int>(u8.size()), nullptr, 0)), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, u8.data(), static_cast<int>(u8.size()), w.data(), static_cast<int>(w.size()));
  return w;
}

/// The hidden temp file; whatever happens it is gone unless keep() was called (after the rename).
struct PartFile {
  HANDLE h = INVALID_HANDLE_VALUE;
  std::filesystem::path path;
  ~PartFile() {
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (!path.empty()) DeleteFileW(path.c_str());
  }
  void close() {
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    h = INVALID_HANDLE_VALUE;
  }
  void release() { path.clear(); }
};

struct UploadSlot {
  std::atomic<int>& n;
  bool ok;
  UploadSlot(std::atomic<int>& c, int max) : n(c), ok(c.fetch_add(1) < max) {}
  ~UploadSlot() { n.fetch_sub(1); }
};

/// POST /api/upload, token already checked.  Streams the body to <dir>\.<x>.part, renames it without replacing.  `dropped`: the
/// connection died mid-body (no reply is possible).  Everything is logged as one line: size and result, never the name.
std::string do_upload(TlsStream& tls, std::string& buf, const HttpHead& head, const Routed& rt, const PhoneServerOptions& o, std::atomic<int>& slots,
                      const std::atomic<bool>& stopping, bool& dropped) {
  const uint64_t total = head.content_length;
  auto fail = [&](int status, const char* msg, const char* why) {
    log_info("phone", "upload of {} bytes refused: {}", total, why);
    return err(status, msg);
  };
  if (!head.has_content_length) return fail(411, "Content-Length is required", "no Content-Length");
  if (total == 0) return fail(400, "the file is empty", "empty");
  if (total > o.upload_max_bytes) return fail(413, "that file is too large (200 MB at most)", "too large");
  UploadSlot slot(slots, o.upload_max_concurrent);
  if (!slot.ok) return fail(429, "two uploads are already running; try again in a moment", "too many at once");

  const double t0 = now_s();
  const size_t have_in_buf = buf.size() > head.head_size ? buf.size() - head.head_size : 0;
  std::string first = buf.substr(std::min(head.head_size, buf.size()), std::min<uint64_t>(have_in_buf, total));
  buf.clear();
  buf.shrink_to_fit();
  std::vector<char> chunk(64 * 1024);
  uint64_t received = first.size();
  auto read_more = [&](std::string* into) {
    const double left = o.upload_total_timeout_s - (now_s() - t0);
    const int n = left > 0 && !stopping ? tls.read(chunk.data(), static_cast<int>(std::min<uint64_t>(chunk.size(), total - received)), std::min(left, o.upload_idle_timeout_s)) : -2;
    if (n <= 0) return false;
    received += static_cast<uint64_t>(n);
    if (into) into->append(chunk.data(), static_cast<size_t>(n));
    return true;
  };
  const std::string raw_name = query_value(rt.query, "name");
  const uint64_t need = std::min<uint64_t>(total, check_bytes(raw_name));
  while (first.size() < need) {
    if (!read_more(&first)) {
      dropped = true;
      log_info("phone", "upload of {} bytes aborted", total);
      return {};
    }
  }
  const UploadType up = classify_upload(raw_name, std::string_view(first).substr(0, need), total);
  if (up.kind == UploadKind::Refused) return fail(415, "that kind of file is not allowed (photos, PDF, Office documents, RTF or plain text)", "type not allowed");

  namespace fs = std::filesystem;
  const fs::path dir = o.upload_dir.empty() ? default_uploads_dir() : o.upload_dir;
  std::error_code ec;
  if (dir.empty()) return fail(500, "Max cannot find the Pictures folder.", "no Pictures folder");
  fs::create_directories(dir, ec);
  ULARGE_INTEGER avail{};
  if (ec || !GetDiskFreeSpaceExW(dir.c_str(), &avail, nullptr, nullptr)) return fail(500, "Max cannot use the uploads folder.", "folder unusable");
  if (avail.QuadPart < o.upload_min_free_bytes || avail.QuadPart - o.upload_min_free_bytes < total) return fail(507, "the PC is almost out of disk space", "disk space");

  PartFile part;
  static std::atomic<uint32_t> seq{0};
  for (int i = 0; i < 20 && part.h == INVALID_HANDLE_VALUE; ++i) {
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    const fs::path p = dir / std::format(".{:x}{:x}.part", static_cast<uint64_t>(qpc.QuadPart), seq.fetch_add(1));
    part.h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_HIDDEN, nullptr);
    if (part.h != INVALID_HANDLE_VALUE) part.path = p;
  }
  if (part.h == INVALID_HANDLE_VALUE) return fail(500, "Max cannot write to the uploads folder.", "cannot create the temp file");
  auto write_all = [&](const char* d, size_t n) {
    while (n > 0) {
      DWORD w = 0;
      if (!WriteFile(part.h, d, static_cast<DWORD>(std::min<size_t>(n, 1 << 20)), &w, nullptr) || w == 0) return false;
      d += w;
      n -= w;
    }
    return true;
  };
  bool disk_error = !write_all(first.data(), first.size());
  first.clear();
  while (!disk_error && received < total) {
    const uint64_t before = received;
    if (!read_more(nullptr)) {
      dropped = true;
      log_info("phone", "upload of {} bytes aborted after {} bytes", total, before);
      return {};
    }
    disk_error = !write_all(chunk.data(), static_cast<size_t>(received - before));
  }
  if (disk_error || !FlushFileBuffers(part.h)) return fail(507, "Max could not write the file (is the disk full?)", "write failed");
  part.close();
  if (up.kind == UploadKind::Document && !mark_of_the_web(part.path)) log_info("phone", "upload of {} bytes saved without Mark-of-the-Web", total);

  const std::string name = up.kind == UploadKind::Photo ? safe_upload_name(raw_name, up.image, utc_stamp()) : safe_document_name(raw_name, utc_stamp());
  for (int n = 1; n < 10000; ++n) {
    const std::string cand = numbered_name(name, n);
    const fs::path final_path = dir / widen(cand);
    if (MoveFileExW(part.path.c_str(), final_path.c_str(), 0)) {  // no MOVEFILE_REPLACE_EXISTING: never overwrites
      part.release();
      SetFileAttributesW(final_path.c_str(), FILE_ATTRIBUTE_NORMAL);  // the .part was hidden
      log_info("phone", "upload of {} bytes saved", total);
      return json_response(201, {{"saved", cand}, {"bytes", total}});
    }
    const DWORD e = GetLastError();
    if (e != ERROR_ALREADY_EXISTS && e != ERROR_FILE_EXISTS) return fail(500, "Max could not save the file.", "rename failed");
  }
  return fail(500, "Max could not find a free file name.", "no free name");
}

std::string str_of(const json& j, const char* k) { return j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : std::string(); }
struct Ctx {
  PhoneBridge& bridge;
  PhonePairing& pairing;
  PhoneCert& cert;
  const PhoneServerOptions& opts;
  const std::atomic<bool>& stopping;
  SiriState& siri;
  RemoteLimits& rl;
};

/// Remote errors: static sentence + a code the phone switches on.  Never a value from the request.
std::string rerr(int status, std::string_view code, std::string_view msg, json more = json::object()) {
  more["error"] = std::string(msg);
  more["code"] = std::string(code);
  return json_response(status, more);
}
uint32_t key_of(const std::string& id) { return static_cast<uint32_t>(std::hash<std::string>{}(id)); }
void wipe(std::string& s) {
  if (!s.empty()) SecureZeroMemory(s.data(), s.size());
}
void wipe(json& root) {  // iterative: the depth of a hostile body must not decide the stack use
  std::vector<json*> todo{&root};
  while (!todo.empty()) {
    json* j = todo.back();
    todo.pop_back();
    if (j->is_string()) wipe(j->get_ref<std::string&>());
    else if (j->is_array() || j->is_object())
      for (auto& e : *j) todo.push_back(&e);
  }
}
const char* kSecureDesktop = "The PC is locked or showing a Windows security prompt. It can't be seen or controlled from the phone.";

bool is_remote(Kind k) { return k >= Kind::RemStatus && k <= Kind::RemLock; }
/// Needs X-Max-Session (and so is exempt from the per-address limit once the token is valid).
bool is_remote_session(Kind k) { return k == Kind::RemEnd || k == Kind::RemFrame || k == Kind::RemInput || k == Kind::RemClipGet || k == Kind::RemClipSet; }
/// Bodies / replies that may hold typed text or clipboard contents: wiped after use.
bool is_sensitive(Kind k) { return k == Kind::RemInput || k == Kind::RemClipGet || k == Kind::RemClipSet; }

std::string handle_remote(Ctx& c, const Routed& rt, const HttpHead& head, std::string& body, const PhoneDevice& dev, uint32_t ip) {
  RemoteSessions* r = c.opts.remote.get();
  if (rt.kind == Kind::RemLock) {
    if (!r) return rerr(503, "lock", "Remote control is not available.");
    if (!r->desk().lock()) return rerr(500, "lock", "Windows would not lock the PC.");
    r->end_all("locked");
    return json_response(200, {{"ok", true}});
  }
  if (rt.kind == Kind::RemStatus) {
    if (!r) return json_response(200, {{"enabled", false}, {"pin_set", false}, {"active", false}, {"mine", false}, {"holder", ""}, {"stopped_on_pc", false}, {"locked_out_s", 0}, {"idle_s", 0}});
    r->expire();
    const RemoteStatus st = r->status(dev.id);
    return json_response(200, {{"enabled", st.enabled}, {"pin_set", st.pin_set}, {"active", st.active}, {"mine", st.mine}, {"holder", st.holder},
                               {"stopped_on_pc", st.stopped_on_pc}, {"locked_out_s", st.locked_out_s}, {"idle_s", st.idle_s}});
  }
  if (!r || !r->enabled()) return rerr(403, "off", "Remote control is off on the PC.");
  if (rt.kind == Kind::RemStart) {
    if (!c.rl.start.allow(ip, now_s())) return rerr(429, "rate", "Too many attempts. Wait a minute.");
    json j = parse_object(body);
    std::string pin = j.is_null() ? std::string() : str_of(j, "pin");
    wipe(j);
    wipe(body);
    const bool format_ok = ControlPin::valid_format(pin);
    if (!format_ok) {
      wipe(pin);
      return rerr(400, "pin", "The control PIN is 6 to 12 digits.");
    }
    const RemoteStartResult s = r->start(dev, pin);
    wipe(pin);
    if (s.ok) return json_response(200, {{"session", s.session}, {"idle_s", s.idle_s}, {"max_s", s.max_s}});
    json more = json::object();
    if (s.tries_left >= 0) more["tries_left"] = s.tries_left;
    if (!s.holder.empty()) more["holder"] = s.holder;
    if (s.retry_after_s > 0) more["retry_after_s"] = s.retry_after_s;
    return rerr(s.status, s.code, s.message, more);
  }
  // ---- session routes: Bearer + X-Max-Session
  const auto sh = head.headers.find("x-max-session");
  if (sh == head.headers.end()) return rerr(401, "session", "Start remote control again.");
  const std::string& session = sh->second;
  if (session.size() != 64 || !std::all_of(session.begin(), session.end(), [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); }))
    return rerr(400, "session", "X-Max-Session must be 64 lowercase hex characters.");
  if (!r->touch(dev.id, session, rt.kind != Kind::RemFrame)) return rerr(401, "session", "Start remote control again.");
  const uint32_t key = key_of(dev.id);
  auto too_fast = [] { return rerr(429, "rate", "Slow down."); };
  switch (rt.kind) {
    case Kind::RemEnd:
      r->end(dev.id, session, "phone");
      return json_response(200, {{"ok", true}});
    case Kind::RemFrame: {
      if (!c.rl.frames.allow(key, now_s())) return too_fast();
      int w = 1600;
      const std::string wq = query_value(rt.query, "w");
      if (!wq.empty()) {
        if (wq.size() > 5 || !std::all_of(wq.begin(), wq.end(), [](char ch) { return ch >= '0' && ch <= '9'; })) return rerr(400, "w", "w must be a whole number.");
        w = std::clamp(std::stoi(wq), 320, 2560);
      }
      uint64_t etag = 0;
      const std::string eq = query_value(rt.query, "e");
      if (!eq.empty()) {
        if (eq.size() > 16 || !std::all_of(eq.begin(), eq.end(), [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); })) return rerr(400, "e", "e must be hex.");
        etag = std::stoull(eq, nullptr, 16);
      }
      std::unique_lock lk(r->frame_mutex(), std::defer_lock);
      if (!lk.try_lock_for(std::chrono::seconds(2))) return too_fast();
      std::string code;
      const auto f = r->desk().frame(w, etag, code);
      lk.unlock();
      if (!f) return code == "secure_desktop" ? rerr(409, "secure_desktop", kSecureDesktop) : rerr(503, "capture", "The screen could not be captured.");
      // The picture covers exactly X-Max-Rect (the PRIMARY monitor: its origin + size, physical pixels, read afresh per frame): the phone maps a touch over it, nothing else.
      const std::string hdrs = std::format("X-Max-Frame: {}x{}\r\nX-Max-Rect: {},{},{},{}\r\nX-Max-Etag: {:x}\r\n", f->w, f->h, f->rx, f->ry, f->rw, f->rh, f->etag);
      if (f->same) return respond(204, "image/jpeg", {}, true, hdrs);  // nothing changed since the phone's picture (its `e`)
      return respond(200, "image/jpeg", std::string_view(reinterpret_cast<const char*>(f->jpeg.data()), f->jpeg.size()), true, hdrs);
    }
    case Kind::RemInput: {
      json j = parse_object(body);
      wipe(body);
      const bool ok = j.is_object() && j.contains("events") && j["events"].is_array() && !j["events"].empty() && j["events"].size() <= 64;
      if (!ok) {
        wipe(j);
        return rerr(400, "events", "events must be 1 to 64 items.");
      }
      if (!c.rl.inputs.allow(key, now_s())) {
        wipe(j);
        return too_fast();
      }
      for (size_t i = 0; i < j["events"].size(); ++i)
        if (!c.rl.events.allow(key, now_s())) {
          wipe(j);
          return too_fast();
        }
      std::string bad;
      const RemoteDesktop::Sent sent = r->desk().input(j["events"], bad);
      wipe(j);
      if (!bad.empty()) return rerr(400, "events", bad);
      if (sent.ok) return json_response(200, {{"ok", true}, {"sent", sent.sent}});
      if (sent.code == "secure_desktop") return rerr(409, "secure_desktop", kSecureDesktop);
      return rerr(409, "blocked", "Windows refused the input. An admin window may be in front.");
    }
    case Kind::RemClipGet: {
      if (!c.rl.clip.allow(key, now_s())) return too_fast();
      std::string code;
      auto t = r->desk().clipboard_get(code);
      if (!t) return code == "secure_desktop" ? rerr(409, "secure_desktop", kSecureDesktop) : rerr(503, "clipboard", "The PC clipboard could not be read.");
      bool truncated = false;
      if (t->size() > 32 * 1024) {
        size_t n = 32 * 1024;
        while (n > 0 && (static_cast<unsigned char>((*t)[n]) & 0xC0) == 0x80) --n;  // never cut a UTF-8 character
        t->resize(n);
        truncated = true;
      }
      json out = {{"text", *t}};
      if (truncated) out["truncated"] = true;
      wipe(*t);
      std::string reply = json_response(200, out);
      wipe(out);
      return reply;
    }
    case Kind::RemClipSet: {
      if (!c.rl.clip.allow(key, now_s())) {
        wipe(body);
        return too_fast();
      }
      json j = parse_object(body);
      wipe(body);
      const bool ok = j.is_object() && j.contains("text") && j["text"].is_string();
      size_t points = 0;
      if (ok)
        for (unsigned char ch : j["text"].get_ref<std::string&>()) points += (ch & 0xC0) != 0x80;
      if (!ok || points > 4000) {
        wipe(j);
        return rerr(400, "text", "text must be at most 4000 characters.");
      }
      const bool set = r->desk().clipboard_set(j["text"].get_ref<std::string&>());
      wipe(j);
      return set ? json_response(200, {{"ok", true}}) : rerr(503, "clipboard", "The PC clipboard could not be written.");
    }
    default: break;
  }
  return rerr(500, "internal", "Max could not handle that request.");
}

/// A refused submit: "already running" style reasons are 409, everything else (not ready, locked, shutting down) 503.
std::pair<int, std::string> submit_refusal(const std::string& why) {
  const std::string w = lower(why);
  const bool busy = w.find("already") != std::string::npos || w.find("running") != std::string::npos || w.find("queued") != std::string::npos ||
                    w.find("busy") != std::string::npos;
  return {busy ? 409 : 503, why.empty() ? (busy ? "Max is already working on a phone instruction." : "Max is not ready.") : why};
}
std::string submit_failed(const std::string& why) {
  const auto r = submit_refusal(why);
  return err(r.first, r.second);
}

/// Siri Shortcuts speak "answer" whatever the status, so every /api/ask failure carries one.
std::string ask_err(int status, const std::string& msg) { return respond(status, "application/json", json_text({{"error", msg}, {"answer", msg}}), true); }

/// Percent-encode for a header value, at most `cap` encoded bytes, never cutting a UTF-8 character.
std::string header_encode(const std::string& s, size_t cap) {
  std::string out;
  for (size_t i = 0; i < s.size();) {
    size_t n = 1;
    while (i + n < s.size() && (static_cast<unsigned char>(s[i + n]) & 0xC0) == 0x80) ++n;
    std::string piece;
    for (size_t k = i; k < i + n; ++k) {
      const auto ch = static_cast<unsigned char>(s[k]);
      if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') piece += static_cast<char>(ch);
      else piece += std::format("%{:02X}", ch);
    }
    if (out.size() + piece.size() > cap) break;
    out += piece;
    i += n;
  }
  return out;
}

/// "voice": true (or "true"/"yes") in a JSON body.
bool wants_voice(const json& j) {
  if (!j.is_object() || !j.contains("voice")) return false;
  const json& v = j["voice"];
  if (v.is_boolean()) return v.get<bool>();
  if (!v.is_string()) return false;
  const std::string t = lower(v.get<std::string>());
  return t == "true" || t == "yes";
}

/// 0.1 s of silence (8 kHz mono PCM16): Play Sound never errors on it.
std::vector<uint8_t> silent_wav() {
  constexpr uint32_t n = 1600;
  std::vector<uint8_t> w(44 + n, 0);
  auto put = [&](size_t o, uint32_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) w[o + i] = static_cast<uint8_t>(v >> (8 * i));
  };
  std::memcpy(&w[0], "RIFF", 4);
  put(4, 36 + n, 4);
  std::memcpy(&w[8], "WAVEfmt ", 8);
  put(16, 16, 4);
  put(20, 1, 2);     // PCM
  put(22, 1, 2);     // mono
  put(24, 8000, 4);
  put(28, 16000, 4);
  put(32, 2, 2);
  put(34, 16, 2);
  std::memcpy(&w[36], "data", 4);
  put(40, n, 4);
  return w;
}

/// Max's voice saying `text` (made once, then cached); a silent WAV when the TTS cannot.
std::vector<uint8_t> speech_wav(Ctx& c, const std::string& text) {
  {
    std::lock_guard lk(c.siri.mu);
    const auto it = c.siri.speech.find(text);
    if (it != c.siri.speech.end()) return it->second;
  }
  std::optional<std::vector<uint8_t>> w = c.bridge.speak(text);
  if (!w || w->empty()) return silent_wav();  // not cached: a later call may succeed
  std::lock_guard lk(c.siri.mu);
  return c.siri.speech[text] = *w;
}

std::string wav_reply(const std::vector<uint8_t>& wav, const std::string& state, const std::string& tid, const std::string& answer) {
  return respond(200, "audio/wav", std::string_view(reinterpret_cast<const char*>(wav.data()), wav.size()), true,
                 "X-Max-State: " + state + "\r\nX-Max-Turn: " + tid + "\r\nX-Max-Answer: " + header_encode(answer, 1000) + "\r\n");
}

void siri_mark(Ctx& c, const std::string& dev_id, const std::string& tid, bool delivered) {
  std::lock_guard lk(c.siri.mu);
  c.siri.last[dev_id] = {tid, delivered};
}

/// Wait (in the bridge's 1 s poll slices, so stop() stays fast) until the turn is finished or needs a confirmation, then reply.
/// The wait is capped by quick_ms (Siri gives up on a Shortcut action after ~10 s): a turn still running gets a short "On it." and
/// Max keeps working; POST /api/ask/result fetches the answer later.
/// `ignore_cid`: a confirmation just answered, still shown by the bridge until the turn moves on.
/// `voice`: a finished turn with audio is answered with the WAV itself (X-Max-State / X-Max-Answer headers); else the JSON.
/// `is_result`: called from /api/ask/result (the running text differs).
std::string ask_reply(Ctx& c, const std::string& dev_id, const std::string& tid, uint64_t since, const std::string& ignore_cid, bool voice = false,
                      bool is_result = false) {
  const int budget = c.opts.quick_ms > 0 ? std::min(c.opts.ask_wait_ms, c.opts.quick_ms) : c.opts.ask_wait_ms;
  // synthesis counts against the budget: keep a fifth of it in reserve for the voice reply
  const double deadline = now_s() + budget / (voice ? 1250.0 : 1000.0);
  uint64_t version = since;
  PhoneTurnView v;
  for (;;) {
    const int left = static_cast<int>((deadline - now_s()) * 1000);
    v = c.bridge.poll(tid, since, std::clamp(left, 0, 1000), version);
    since = version;
    if ((v.state == "confirm" && v.confirm_id != ignore_cid) || v.state == "done" || v.state == "error" || v.state == "cancelled" || v.state == "unknown") break;
    if (c.stopping || deadline - now_s() <= 0) break;
  }
  const bool final_state = v.state == "done" || v.state == "error" || v.state == "cancelled" || v.state == "unknown";
  siri_mark(c, dev_id, tid, final_state);
  if (v.state == "done") {
    json j = {{"state", "done"}, {"answer", v.answer.empty() ? std::string("Done.") : v.answer}, {"turn_id", tid}};
    if (v.has_audio) {  // Max's own voice for "Play Sound"; made now if needed, omitted when synthesis fails
      const auto wav = c.bridge.answer_audio(tid);
      if (wav && !wav->empty()) {
        if (voice) return wav_reply(*wav, "done", tid, str_of(j, "answer"));
        j["audio_path"] = "/api/turn/" + tid + "/audio";
      }
    }
    return json_response(200, j);
  }
  if (v.state == "confirm" && v.confirm_id != ignore_cid)
    return json_response(200, {{"state", "confirm"}, {"question", v.confirm_question}, {"turn_id", tid}, {"confirm_id", v.confirm_id}, {"say", v.confirm_question + " Say yes or no."}});
  if (v.state == "error") return json_response(200, {{"state", "error"}, {"answer", v.error.empty() ? std::string("Something went wrong.") : v.error}});
  if (v.state == "cancelled") return json_response(200, {{"state", "error"}, {"answer", "That was cancelled."}});
  if (v.state == "unknown") return json_response(200, {{"state", "error"}, {"answer", "Max lost track of that request."}});
  const std::string say = is_result ? "Still working on it. I'll show the result in the Max app." : "On it.";
  if (voice) return wav_reply(speech_wav(c, say), "running", tid, say);
  return json_response(200, {{"state", "running"}, {"answer", say}, {"turn_id", tid}});
}

/// /api/ask/result with nothing to deliver: a silent WAV (voice) or {"state":"none"}, so the Shortcut can always call it.
std::string nothing_reply(bool voice) {
  if (voice) return wav_reply(silent_wav(), "none", "", "");
  return json_response(200, {{"state", "none"}, {"answer", ""}});
}

/// "yes"/"no" as a boolean or as dictated text ("Yes." is fine).
std::optional<bool> parse_yes(const json& y) {
  if (y.is_boolean()) return y.get<bool>();
  if (!y.is_string()) return std::nullopt;
  std::string t = lower(y.get<std::string>());
  while (!t.empty() && (std::isspace(static_cast<unsigned char>(t.back())) || t.back() == '.' || t.back() == '!' || t.back() == ',')) t.pop_back();
  const size_t a = t.find_first_not_of(" \t\r\n");
  t = a ==std::string::npos ? std::string() : t.substr(a);
  if (t == "yes") return true;
  if (t == "no") return false;
  return std::nullopt;
}

std::string start_turn(Ctx& c, const std::string& text, const PhoneDevice& dev, const char* via, const std::string& heard_for_listen) {
  if (c.opts.ready && !c.opts.ready()) return err(503, "Max is not ready (is the vault unlocked?).");
  std::string why;
  const auto id = c.bridge.submit(text, dev.name, why);
  if (!id) return submit_failed(why);
  log_info("phone", "{} instruction of {} bytes from \"{}\" queued", via, text.size(), dev.name);
  json j = {{"turn_id", *id}};
  if (!heard_for_listen.empty()) j["heard"] = heard_for_listen;
  return json_response(202, j);
}

std::string handle(Ctx c, const Routed& rt, const HttpHead& head, std::string& body, const std::optional<PhoneDevice>& dev, uint32_t ip) {
  try {
    if (is_remote(rt.kind)) return handle_remote(c, rt, head, body, *dev, ip);
    switch (rt.kind) {
      case Kind::Static: {
        const PhoneAsset* a = find_phone_asset(rt.path);
        return respond(200, a->type, std::string_view(reinterpret_cast<const char*>(a->data), a->size), false);
      }
      case Kind::CaCer: {
        const auto& der = c.cert.ca_der();
        return respond(200, "application/x-x509-ca-cert", std::string_view(reinterpret_cast<const char*>(der.data()), der.size()), false);
      }
      case Kind::Pair: {
        const json j = parse_object(body);
        if (j.is_null()) return err(400, "a JSON body with \"code\" and \"name\" is required");
        const PairResult r = c.pairing.redeem(str_of(j, "code"), str_of(j, "name"));
        if (!r.ok) {
          log_info("phone", "pairing attempt from {} refused", format_ipv4(ip));
          return err(403, r.error);
        }
        return json_response(200, {{"token", r.token}, {"device_id", r.device_id}});
      }
      case Kind::Status:
        return json_response(200, {{"ready", !c.opts.ready || c.opts.ready()}, {"device", dev->name}, {"voice", c.opts.voice_on_phone}});
      case Kind::Say: {
        const AskBody ab = parse_ask_body(body);
        if (!ab.ok) return err(400, ab.error);
        return start_turn(c, ab.text, *dev, "typed", {});
      }
      case Kind::Ask: {
        const AskBody ab = parse_ask_body(body);
        if (!ab.ok) return ask_err(400, ab.error);
        if (c.opts.ready && !c.opts.ready()) return ask_err(503, "Max is not ready. Is the vault unlocked?");
        std::string why;
        const auto id = c.bridge.submit(ab.text, dev->name, why);
        if (!id) {
          const auto r = submit_refusal(why);
          return ask_err(r.first, r.second);
        }
        log_info("phone", "Siri instruction of {} bytes from \"{}\" queued", ab.text.size(), dev->name);
        siri_mark(c, dev->id, *id, false);
        return ask_reply(c, dev->id, *id, 0, {}, wants_voice(parse_object(body)));
      }
      case Kind::AskConfirm: {
        const json j = parse_object(body);
        const auto yes = j.is_null() || !j.contains("yes") ? std::nullopt : parse_yes(j["yes"]);
        if (!yes) return ask_err(400, "Say yes or no.");
        const std::string tid = str_of(j, "turn_id"), cid = str_of(j, "confirm_id");
        if (!valid_turn_id(tid) || cid.empty() || cid.size() > 64) return ask_err(400, "I need the turn and confirmation numbers.");
        uint64_t v0 = 0;
        c.bridge.poll(tid, 0, 0, v0);
        if (!c.bridge.confirm(tid, cid, *yes)) return ask_err(404, "There is no question waiting for an answer.");
        return ask_reply(c, dev->id, tid, v0, cid, wants_voice(j));
      }
      case Kind::AskResult: {
        const bool voice = wants_voice(parse_object(body));
        std::string tid;
        {
          std::lock_guard lk(c.siri.mu);
          const auto it = c.siri.last.find(dev->id);
          if (it != c.siri.last.end() && !it->second.delivered) tid = it->second.tid;
        }
        if (tid.empty()) return nothing_reply(voice);
        return ask_reply(c, dev->id, tid, 0, {}, voice, true);
      }
      case Kind::Listen: {
        const auto ct = head.headers.find("content-type");
        const std::string t = ct == head.headers.end() ? std::string() : lower(ct->second);
        if (!iequals_prefix(t, "audio/l16") || t.find("rate=16000") == std::string::npos) return err(415, "send audio/L16; rate=16000 (PCM16 little endian, mono)");
        if (body.size() < 2 || body.size() % 2 != 0) return err(400, "the audio must be a whole number of 16-bit samples");
        std::vector<float> samples(body.size() / 2);
        for (size_t i = 0; i < samples.size(); ++i) {
          const auto lo = static_cast<uint8_t>(body[2 * i]), hi = static_cast<uint8_t>(body[2 * i + 1]);
          samples[i] = static_cast<float>(static_cast<int16_t>(static_cast<uint16_t>(lo | (hi << 8)))) / 32768.0f;
        }
        if (c.opts.ready && !c.opts.ready()) return err(503, "Max is not ready (is the vault unlocked?).");
        std::string heard = c.bridge.transcribe(samples);
        const size_t a = heard.find_first_not_of(" \t\r\n"), b = heard.find_last_not_of(" \t\r\n");
        heard = a == std::string::npos ? std::string() : heard.substr(a, b - a + 1);
        if (heard.empty()) return err(422, "I did not hear anything.");
        return start_turn(c, heard, *dev, "spoken", heard);
      }
      case Kind::TurnGet: {
        uint64_t since = 0;
        int wait_ms = 0;
        if (!parse_poll_query(rt.query, since, wait_ms)) return err(400, "since and wait must be whole numbers");
        wait_ms = std::min(wait_ms, c.opts.max_wait_ms);
        const double deadline = now_s() + wait_ms / 1000.0;
        uint64_t version = since;
        PhoneTurnView v;
        for (;;) {  // slices of one second so a server stop is not held up by a 25 s poll
          const int left = static_cast<int>((deadline - now_s()) * 1000);
          v = c.bridge.poll(rt.id, since, std::clamp(left, 0, 1000), version);
          if (version != since || c.stopping || deadline - now_s() <= 0) break;
        }
        if (v.state == "unknown") return err(404, "no such instruction");
        return json_response(200, {{"id", v.id.empty() ? rt.id : v.id},
                                   {"state", v.state},
                                   {"heard", v.heard},
                                   {"answer", v.answer},
                                   {"error", v.error},
                                   {"confirm_id", v.confirm_id},
                                   {"confirm_question", v.confirm_question},
                                   {"has_audio", v.has_audio},
                                   {"version", version}});
      }
      case Kind::TurnAudio: {
        const auto wav = c.bridge.answer_audio(rt.id);
        if (!wav || wav->empty()) return err(404, "there is no audio for this instruction");
        return respond(200, "audio/wav", std::string_view(reinterpret_cast<const char*>(wav->data()), wav->size()), true);
      }
      case Kind::Confirm: {
        const json j = parse_object(body);
        if (j.is_null() || !j.contains("yes") || !j["yes"].is_boolean()) return err(400, "a JSON body with turn_id, confirm_id and yes (true/false) is required");
        const std::string tid = str_of(j, "turn_id"), cid = str_of(j, "confirm_id");
        if (!valid_turn_id(tid) || cid.empty() || cid.size() > 64) return err(400, "turn_id and confirm_id are required");
        if (!c.bridge.confirm(tid, cid, j["yes"].get<bool>())) return err(404, "there is no such question to answer");
        return json_response(200, {{"ok", true}});
      }
      case Kind::Cancel: {
        const json j = parse_object(body);
        const std::string tid = j.is_null() ? std::string() : str_of(j, "turn_id");
        if (!valid_turn_id(tid)) return err(400, "a JSON body with turn_id is required");
        c.bridge.cancel(tid);
        return json_response(200, {{"ok", true}});
      }
      default: break;
    }
  } catch (const std::exception&) {
  }
  return err(500, "Max could not handle that request.");
}
}  // namespace

PhoneConfig PhoneConfig::from_config(const Json& cfg) {
  PhoneConfig c;
  const Json s = section(cfg, "phone");
  if (s.contains("enabled") && s["enabled"].is_boolean()) c.enabled = s["enabled"].get<bool>();
  if (s.contains("port") && s["port"].is_number_integer()) c.port = s["port"].get<int>();
  if (s.contains("tailscale") && s["tailscale"].is_boolean()) c.tailscale = s["tailscale"].get<bool>();
  if (s.contains("speak_on_pc") && s["speak_on_pc"].is_boolean()) c.speak_on_pc = s["speak_on_pc"].get<bool>();
  if (s.contains("voice_on_phone") && s["voice_on_phone"].is_boolean()) c.voice_on_phone = s["voice_on_phone"].get<bool>();
  if (s.contains("siri_quick_ms") && s["siri_quick_ms"].is_number()) c.siri_quick_ms = std::clamp(static_cast<int>(s["siri_quick_ms"].get<double>()), 1000, 9000);
  if (s.contains("remote_control") && s["remote_control"].is_boolean()) c.remote_control = s["remote_control"].get<bool>();
  if (s.contains("remote_idle_minutes") && s["remote_idle_minutes"].is_number()) c.remote_idle_minutes = std::clamp(static_cast<int>(s["remote_idle_minutes"].get<double>()), 1, 30);
  if (s.contains("remote_stop_hotkey") && s["remote_stop_hotkey"].is_string()) c.remote_stop_hotkey = s["remote_stop_hotkey"].get<std::string>();
  if (s.contains("confirm_timeout_s") && s["confirm_timeout_s"].is_number()) c.confirm_timeout_s = std::clamp(s["confirm_timeout_s"].get<double>(), 5.0, 600.0);
  // Ill-typed allow values are kept as (invalid) text, never dropped: an emptied list would mean "this PC's /24".
  if (s.contains("allow")) {
    const Json& a = s["allow"];
    if (a.is_array()) {
      for (const auto& e : a) c.allow.push_back(e.is_string() ? e.get<std::string>() : e.dump());
    } else {
      c.allow.push_back(a.is_string() ? a.get<std::string>() : a.dump());
    }
  }
  return c;
}

bool make_phone_options(const PhoneConfig& c, PhoneServerOptions& out, std::string& error, std::vector<std::string>* invalid) {
  if (!c.port_valid()) {
    error = "[phone] port must be 1-65535";
    return false;
  }
  const LanAllow a = parse_lan_allow(c.allow);
  if (invalid) *invalid = a.invalid;
  if (a.unusable()) {
    error = "[phone] allow has no valid IPv4 address or CIDR (it does not fall back to this PC's /24)";
    return false;
  }
  out.port = static_cast<uint16_t>(c.port);
  out.allow = a.entries;
  out.voice_on_phone = c.voice_on_phone;
  out.tailscale = c.tailscale;
  out.quick_ms = c.siri_quick_ms;
  return true;
}

PhoneServer::PhoneServer(PhoneBridge& bridge, PhonePairing& pairing, std::shared_ptr<PhoneCert> cert, PhoneServerOptions opts)
    : bridge_(bridge),
      pairing_(pairing),
      cert_(std::move(cert)),
      opts_(std::move(opts)),
      rate_(opts_.rate_max, opts_.rate_window_s),
      pair_rate_(opts_.pair_rate_max, opts_.rate_window_s),
      log_limit_(1, 30.0),
      siri_(std::make_shared<SiriState>()),
      remote_limits_(std::make_shared<RemoteLimits>()) {}

PhoneServer::~PhoneServer() { stop(); }

bool PhoneServer::start(std::string& error) {
  if (listener_ != ~uintptr_t(0)) return true;
  if (!cert_ || !cert_->leaf_context()) {
    error = "no certificate";
    return false;
  }
  creds_ = std::make_unique<TlsServerCreds>(cert_->leaf_context(), error);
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
  addr.sin_addr.s_addr = htonl(opts_.bind_ip);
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

void PhoneServer::stop() {
  stopping_ = true;
  if (opts_.remote) opts_.remote->end_all("server stop");
  if (accept_thread_.joinable()) accept_thread_.join();
  if (listener_ != ~uintptr_t(0)) {
    closesocket(static_cast<SOCKET>(listener_));
    listener_ = ~uintptr_t(0);
  }
  {
    std::unique_lock lk(mu_);
    cv_.wait(lk, [&] { return active_ == 0; });
  }
  if (opts_.remote) opts_.remote->end_all("server stop");  // a start that raced the first call
  creds_.reset();
  if (wsa_) {
    WSACleanup();
    wsa_ = false;
  }
}

bool PhoneServer::peer_allowed(uint32_t ip) {
  if (!opts_.allow.empty()) return lan_peer_allowed(ip, opts_.allow, opts_.loopback_ok, opts_.tailscale);
  std::vector<Cidr> list;
  {
    std::lock_guard lk(mu_);
    if (now_s() - default_allow_at_ > 30.0) {
      default_allow_ = same_subnet24(local_private_ipv4s());
      default_allow_at_ = now_s();
    }
    list = default_allow_;
  }
  return lan_peer_allowed(ip, list, opts_.loopback_ok, opts_.tailscale);
}

void PhoneServer::accept_loop() {
  const SOCKET l = static_cast<SOCKET>(listener_);
  while (!stopping_) {
    if (opts_.remote) opts_.remote->expire();  // the idle limit and the hard cap, on the 0.2 s tick
    if (!wait_readable(l, 0.2)) continue;
    sockaddr_in peer{};
    int plen = sizeof peer;
    SOCKET c = accept(l, reinterpret_cast<sockaddr*>(&peer), &plen);
    if (c == kInvalid) continue;
    const uint32_t ip = peer.sin_family == AF_INET ? ntohl(peer.sin_addr.s_addr) : 0;
    // The allowlist decides before anything else, TLS included.
    if (ip == 0 || !peer_allowed(ip)) {
      closesocket(c);
      if (log_limit_.allow(ip, now_s())) log_info("phone", "rejected a connection from {} (not in the allowlist)", format_ipv4(ip));
      continue;
    }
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
      std::thread([this, c, ip] { serve(static_cast<uintptr_t>(c), ip); }).detach();
    } catch (const std::exception&) {
      closesocket(c);
      std::lock_guard lk(mu_);
      --active_;
      cv_.notify_all();
    }
  }
}

void PhoneServer::serve(uintptr_t sock, uint32_t ip) {
  const SOCKET s = static_cast<SOCKET>(sock);
  const std::string who = format_ipv4(ip);
  try {
    const DWORD snd = static_cast<DWORD>(opts_.idle_timeout_s * 1000);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&snd), sizeof snd);
    TlsStream tls(sock, &stopping_);
    std::string e;
    if (!tls.accept(*creds_, opts_.handshake_timeout_s, e)) {
      if (log_limit_.allow(ip, now_s())) log_info("phone", "TLS handshake with {} failed: {}", who, e);
      tls.abandon();
      closesocket(s);
    } else {
      const double t0 = now_s();
      std::string buf;
      HeadResult hr;
      bool dropped = false, sensitive_reply = false;
      char chunk[4096];
      auto read_some = [&]() {
        const double left = opts_.request_timeout_s - (now_s() - t0);
        const int n = left > 0 ? tls.read(chunk, sizeof chunk, std::min(left, opts_.idle_timeout_s)) : -2;
        if (n <= 0) return false;
        buf.append(chunk, static_cast<size_t>(n));
        return true;
      };
      for (;;) {
        hr = parse_head(buf);
        if (hr.status != HeadStatus::Incomplete) break;
        if (!read_some()) {
          dropped = true;
          break;
        }
      }
      std::string response;
      if (!dropped) {
        if (hr.status != HeadStatus::Ok) {
          response = err(400, hr.status == HeadStatus::TooLarge ? "headers too large" : "malformed request");
        } else {
          const HttpHead& head = hr.head;
          const Routed rt = classify(head);
          const bool needs_auth = rt.kind != Kind::Static && rt.kind != Kind::CaCer && rt.kind != Kind::Pair && rt.kind != Kind::NotFound && rt.kind != Kind::BadMethod;
          std::optional<PhoneDevice> dev;
          if (needs_auth) dev = pairing_.verify(bearer_token(head));
          const bool long_poll = (rt.kind == Kind::TurnGet || rt.kind == Kind::Upload || rt.kind == Kind::Ask || rt.kind == Kind::AskConfirm || rt.kind == Kind::AskResult) && dev;  // an authorised poll or upload does not count
          const bool sensitive = sensitive_reply = is_sensitive(rt.kind);
          const bool remote_unlimited = is_remote_session(rt.kind) && dev;  // own per-device limits instead
          if (!long_poll && !remote_unlimited && !rate_.allow(ip, now_s())) {
            response = err(429, "too many requests from this address");
          } else if (!host_origin_ok(head, opts_.tailscale)) {
            response = err(403, "unexpected Host or Origin");
          } else if (rt.kind == Kind::NotFound) {
            response = err(404, "not found");
          } else if (rt.kind == Kind::BadMethod) {
            response = err(405, "method not allowed", std::format("Allow: {}\r\n", rt.allow));
          } else if (needs_auth && !dev) {
            response = err(401, "missing or wrong token");
          } else if (rt.kind == Kind::Pair && !pair_rate_.allow(ip, now_s())) {
            response = err(429, "too many pairing attempts from this address");
          } else if (rt.kind == Kind::Upload) {
            // The token is already checked: the body is never held in memory, it goes to disk.
            response = do_upload(tls, buf, head, rt, opts_, uploads_, stopping_, dropped);
          } else {
            // ---- body (GET routes take none)
            const bool is_post = head.method == "POST";
            const size_t limit = rt.kind == Kind::Listen ? kMaxAudioBytes : kMaxJsonBytes;
            std::string body;
            if (!is_post && head.has_content_length && head.content_length > 0) {
              response = err(400, "this request takes no body");
            } else if (is_post && !head.has_content_length) {
              response = err(400, "Content-Length is required");
            } else if (is_post && head.content_length > limit) {
              response = err(413, rt.kind == Kind::Listen ? "audio is too long (1 MB at most)" : "body too large (8 KB at most)");
            } else if (is_post) {
              while (buf.size() < head.head_size + head.content_length) {
                if (!read_some()) {
                  dropped = true;
                  break;
                }
              }
              if (!dropped) body = buf.substr(head.head_size, head.content_length);
            }
            if (!dropped && response.empty()) response = handle(Ctx{bridge_, pairing_, *cert_, opts_, stopping_, *siri_, *remote_limits_}, rt, head, body, dev, ip);
            if (sensitive) {  // typed text / clipboard: nothing of it stays in this thread's buffers
              wipe(body);
              wipe(buf);
              SecureZeroMemory(chunk, sizeof chunk);
            }
          }
        }
      }
      if (!dropped && response.compare(0, 12, "HTTP/1.1 400") == 0) {  // the static reason only: never the URL, token or body
        const size_t p = response.find("{\"error\":\"");
        const size_t q = p == std::string::npos ? p : response.find('"', p + 10);
        log_info("phone", "400 from {}: {}", who, q == std::string::npos ? "bad request" : response.substr(p + 10, q - p - 10));
      }
      if (dropped) {
        tls.shutdown();
        closesocket(s);
      } else {
        tls.write(response);
        tls.shutdown();
        // An error reply to a request with a body (401/413/415/...) may leave the body unread: let the phone finish sending, or the
        // close sends a reset that destroys the reply.
        const bool refused_body = hr.status == HeadStatus::Ok && hr.head.content_length > 0 && response.size() > 9 && response[9] != '2';
        if (refused_body) close_gracefully(s, 16u << 20, 5.0);
        else close_gracefully(s);
      }
      if (sensitive_reply) wipe(response);
    }
  } catch (const std::exception&) {
    closesocket(s);
  }
  std::lock_guard lk(mu_);
  --active_;
  cv_.notify_all();
}

}  // namespace max::ask
