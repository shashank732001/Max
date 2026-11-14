#include "ask/http.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <fstream>
#include <stdexcept>

#include <nlohmann/json.hpp>

namespace max::ask {

namespace {

std::string lower(std::string s) {
  for (auto& c : s) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
  return s;
}

std::string trim(std::string_view s) {
  size_t a = s.find_first_not_of(" \t");
  if (a == std::string_view::npos) return {};
  return std::string(s.substr(a, s.find_last_not_of(" \t") - a + 1));
}

bool is_token_char(char c) {  // RFC 9110 tchar
  if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) return true;
  return std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
}

bool has_control(std::string_view s) {
  return std::any_of(s.begin(), s.end(), [](char c) { return (static_cast<unsigned char>(c) < 0x20 && c != '\t') || c == 0x7f; });
}

const char* reason(int status) {
  switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 429: return "Too Many Requests";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default: return "Error";
  }
}

size_t count_code_points(std::string_view s) {
  size_t n = 0;
  for (unsigned char c : s)
    if ((c & 0xC0) != 0x80) ++n;
  return n;
}

}  // namespace

HeadResult parse_head(std::string_view data) {
  HeadResult r;
  const size_t end = data.find("\r\n\r\n");
  if (end == std::string_view::npos) {
    r.status = data.size() > kMaxHeaderBytes ? HeadStatus::TooLarge : HeadStatus::Incomplete;
    return r;
  }
  if (end + 4 > kMaxHeaderBytes) {
    r.status = HeadStatus::TooLarge;
    return r;
  }
  r.status = HeadStatus::Bad;
  const std::string_view block = data.substr(0, end);
  HttpHead h;
  h.head_size = end + 4;
  bool first = true;
  size_t pos = 0;
  while (pos <= block.size()) {
    const size_t eol = block.find("\r\n", pos);
    const std::string_view line = block.substr(pos, eol == std::string_view::npos ? std::string_view::npos : eol - pos);
    pos = eol == std::string_view::npos ? block.size() + 1 : eol + 2;
    if (has_control(line) || line.find_first_of("\r\n") != std::string_view::npos) return r;
    if (first) {
      first = false;
      const size_t a = line.find(' ');
      const size_t b = a == std::string_view::npos ? a : line.find(' ', a + 1);
      if (a == std::string_view::npos || b == std::string_view::npos || a == 0) return r;
      h.method = std::string(line.substr(0, a));
      h.target = std::string(line.substr(a + 1, b - a - 1));
      h.version = std::string(line.substr(b + 1));
      if (!std::all_of(h.method.begin(), h.method.end(), is_token_char) || h.target.empty() || h.target[0] != '/' ||
          h.target.find(' ') != std::string::npos || (h.version != "HTTP/1.1" && h.version != "HTTP/1.0"))
        return r;
      continue;
    }
    if (line.empty() || line[0] == ' ' || line[0] == '\t') return r;  // blank line inside the head / obsolete folding
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0) return r;
    const std::string name = lower(std::string(line.substr(0, colon)));
    if (!std::all_of(name.begin(), name.end(), is_token_char)) return r;
    const std::string value = trim(line.substr(colon + 1));
    if (name == "transfer-encoding") return r;
    if (name == "content-length") {
      if (h.has_content_length || value.empty() || value.size() > 9 ||
          !std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return r;
      h.has_content_length = true;
      h.content_length = static_cast<size_t>(std::stoul(value));
    }
    if (h.headers.count(name)) h.headers[name] += ", " + value;
    else h.headers[name] = value;
  }
  r.status = HeadStatus::Ok;
  r.head = std::move(h);
  return r;
}

std::string bearer_token(const HttpHead& head) {
  auto it = head.headers.find("authorization");
  if (it == head.headers.end()) return {};
  const std::string& v = it->second;
  if (v.size() < 7 || lower(v.substr(0, 6)) != "bearer" || (v[6] != ' ' && v[6] != '\t')) return {};
  return trim(std::string_view(v).substr(7));
}

Route route_request(const HttpHead& head, std::string_view expected_token) {
  if (head.target != "/ask") return Route::NotFound;
  if (head.method != "POST") return Route::MethodNotAllowed;
  // Always compare, so a missing header costs the same as a wrong one.
  const bool same = constant_time_equal(bearer_token(head), expected_token);
  if (!same || expected_token.empty()) return Route::Unauthorized;
  if (!head.has_content_length || head.content_length == 0 || head.content_length > kMaxBodyBytes) return Route::BadRequest;
  return Route::Proceed;
}

AskBody parse_ask_body(std::string_view body) {
  AskBody out;
  if (body.empty() || body.size() > kMaxBodyBytes) {
    out.error = "body missing or too large";
    return out;
  }
  // No exceptions; invalid UTF-8 inside strings makes the parse fail.
  nlohmann::json j = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
  if (j.is_discarded() || !j.is_object() || !j.contains("text") || !j["text"].is_string()) {
    out.error = "body must be JSON like {\"text\": \"...\"}";
    return out;
  }
  std::string t = j["text"].get<std::string>();
  const size_t a = t.find_first_not_of(" \t\r\n");
  const size_t b = t.find_last_not_of(" \t\r\n");
  t = a == std::string::npos ? std::string() : t.substr(a, b - a + 1);
  if (t.empty()) {
    out.error = "text is empty";
    return out;
  }
  if (t.find('\0') != std::string::npos) {
    out.error = "text contains a NUL character";
    return out;
  }
  if (count_code_points(t) > kMaxQuestionChars) {
    out.error = "text is longer than 2000 characters";
    return out;
  }
  out.ok = true;
  out.text = std::move(t);
  return out;
}

std::string build_response(int status, const std::string& json_body) {
  std::string r = "HTTP/1.1 " + std::to_string(status) + " " + reason(status) + "\r\n";
  r += "Content-Type: application/json; charset=utf-8\r\n";
  r += "Content-Length: " + std::to_string(json_body.size()) + "\r\n";
  if (status == 405) r += "Allow: POST\r\n";
  if (status == 401) r += "WWW-Authenticate: Bearer\r\n";
  r += "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
  r += json_body;
  return r;
}

std::string error_response(int status, const std::string& message) {
  return build_response(status, nlohmann::json{{"error", message}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

std::string answer_response(const std::string& answer) {
  return build_response(200, nlohmann::json{{"answer", answer}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

// ------------------------------------------------------------------------------------------------ token

bool constant_time_equal(std::string_view a, std::string_view b) {
  const size_t n = std::max(a.size(), b.size());
  unsigned diff = static_cast<unsigned>(a.size() ^ b.size());
  for (size_t i = 0; i < n; ++i) {
    const unsigned char x = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
    const unsigned char y = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
    diff |= static_cast<unsigned>(x ^ y);
  }
  return diff == 0;
}

bool is_valid_token(std::string_view t) {
  return t.size() == kTokenChars && std::all_of(t.begin(), t.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
         });
}

std::string generate_token() {
  unsigned char buf[kTokenChars / 2];
  if (BCryptGenRandom(nullptr, buf, sizeof buf, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) throw std::runtime_error("BCryptGenRandom failed");
  static const char* hex = "0123456789abcdef";
  std::string s;
  for (unsigned char c : buf) {
    s.push_back(hex[c >> 4]);
    s.push_back(hex[c & 15]);
  }
  SecureZeroMemory(buf, sizeof buf);
  return s;
}

std::string load_or_create_token(const std::filesystem::path& dir) {
  namespace fs = std::filesystem;
  const fs::path file = dir / token_file_name();
  {
    std::ifstream in(file, std::ios::binary);
    std::string line;
    if (in && std::getline(in, line)) {
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
      if (is_valid_token(line)) return line;
    }
  }
  const std::string t = generate_token();
  std::error_code ec;
  fs::create_directories(dir, ec);
  const fs::path tmp = dir / L"ask.token.tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    out << t << "\n";
    out.flush();
    if (!out) throw std::runtime_error("cannot write the ask token file");
  }
  fs::rename(tmp, file, ec);  // replaces an invalid old file
  if (ec) {
    fs::remove(tmp, ec);
    throw std::runtime_error("cannot write the ask token file");
  }
  return t;
}

}  // namespace max::ask
