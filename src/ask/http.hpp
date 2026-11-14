// maxask: the pure (no sockets) part of the local "ask" endpoint: HTTP/1.1 request parsing and validation, the bearer
// token (create / reuse / constant-time compare) and response building.  Contract (Triton's brain\max.py):
//   POST /ask  Authorization: Bearer <token>  {"text": "..."}  ->  200 {"answer": "..."}  or  {"error": "..."}
//   401 bad token, 400 bad request, 404 other path, 405 other method, 429 busy, 503 not ready, 504 timeout.
#pragma once
#include <cstddef>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>

namespace max::ask {

inline constexpr size_t kMaxHeaderBytes = 8 * 1024;
inline constexpr size_t kMaxBodyBytes = 8 * 1024;
inline constexpr size_t kMaxQuestionChars = 2000;
inline constexpr size_t kTokenChars = 64;

struct HttpHead {
  std::string method, target, version;
  std::map<std::string, std::string> headers;  // lower-case names
  size_t head_size = 0;                        // bytes up to and including the blank line
  bool has_content_length = false;
  size_t content_length = 0;
};

enum class HeadStatus { Ok, Incomplete, Bad, TooLarge };
struct HeadResult {
  HeadStatus status = HeadStatus::Incomplete;
  HttpHead head;
};

/// Parse the request line and headers from the bytes received so far.  Incomplete = no blank line yet (and still within
/// kMaxHeaderBytes).  Bad covers a malformed line, HTTP other than 1.0/1.1, Transfer-Encoding, a repeated or invalid
/// Content-Length, obsolete header folding and control characters.
HeadResult parse_head(std::string_view data);

/// What to do with a parsed head, decided before any body is read.  Path and method first, then the token.
enum class Route { Proceed, NotFound, MethodNotAllowed, Unauthorized, BadRequest };
Route route_request(const HttpHead& head, std::string_view expected_token);

/// The text of a valid ask body: a JSON object {"text": "<non-empty, <= kMaxQuestionChars characters>"}, UTF-8.
struct AskBody {
  bool ok = false;
  std::string text;
  std::string error;  // when !ok
};
AskBody parse_ask_body(std::string_view body);

/// "Authorization: Bearer <token>" -> the token ("" when absent or another scheme).
std::string bearer_token(const HttpHead& head);

/// Full response: status line, Content-Type application/json, Content-Length, Connection: close.
std::string build_response(int status, const std::string& json_body);
std::string error_response(int status, const std::string& message);
std::string answer_response(const std::string& answer);

// ------------------------------------------------------------------------------------------------ token
/// Equal strings, in time that depends only on the length of the longer one (never on where they differ).
bool constant_time_equal(std::string_view a, std::string_view b);
/// Exactly kTokenChars hex digits.
bool is_valid_token(std::string_view t);
/// kTokenChars lower-case hex digits from BCryptGenRandom (32 random bytes).  Throws std::runtime_error.
std::string generate_token();
/// <dir>\ask.token: reuse a valid one-line token, else write a fresh one.  Throws std::runtime_error on I/O failure.
std::string load_or_create_token(const std::filesystem::path& dir);
inline const wchar_t* token_file_name() { return L"ask.token"; }

}  // namespace max::ask
