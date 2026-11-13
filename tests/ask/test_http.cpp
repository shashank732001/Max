// Request parsing, validation, token handling and response building of the ask endpoint (no sockets).
#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <random>

#include <nlohmann/json.hpp>

#include "ask/http.hpp"

using namespace max::ask;
namespace fs = std::filesystem;

namespace {
const std::string kTok(64, 'a');

std::string req(const std::string& line, const std::string& headers, const std::string& tail = "\r\n") {
  return line + "\r\n" + headers + tail;
}
HttpHead head_of(const std::string& raw) {
  HeadResult r = parse_head(raw);
  REQUIRE(r.status == HeadStatus::Ok);
  return r.head;
}
fs::path temp_dir() {
  std::random_device rd;
  fs::path d = fs::temp_directory_path() / ("max-ask-test-" + std::to_string(rd()));
  fs::create_directories(d);
  return d;
}
}  // namespace

TEST_CASE("parse_head: a normal request") {
  auto r = parse_head(req("POST /ask HTTP/1.1", "Host: 127.0.0.1\r\nAuthorization: Bearer " + kTok + "\r\nContent-Length: 15\r\n"));
  CHECK(r.status == HeadStatus::Ok);
  CHECK(r.head.method == "POST");
  CHECK(r.head.target == "/ask");
  CHECK(r.head.has_content_length);
  CHECK(r.head.content_length == 15);
  CHECK(r.head.headers.at("host") == "127.0.0.1");
  CHECK(bearer_token(r.head) == kTok);
}

TEST_CASE("parse_head: incomplete, too large, malformed") {
  CHECK(parse_head("POST /ask HTTP/1.1\r\nHost: x\r\n").status == HeadStatus::Incomplete);
  CHECK(parse_head(std::string(kMaxHeaderBytes + 10, 'a')).status == HeadStatus::TooLarge);
  CHECK(parse_head("POST /ask HTTP/1.1\r\nX: " + std::string(kMaxHeaderBytes, 'a') + "\r\n\r\n").status == HeadStatus::TooLarge);
  CHECK(parse_head("garbage\r\n\r\n").status == HeadStatus::Bad);
  CHECK(parse_head("POST /ask HTTP/2\r\n\r\n").status == HeadStatus::Bad);
  CHECK(parse_head("POST ask HTTP/1.1\r\n\r\n").status == HeadStatus::Bad);
  CHECK(parse_head("POST /ask HTTP/1.1\r\nNoColon\r\n\r\n").status == HeadStatus::Bad);
  CHECK(parse_head("POST /ask HTTP/1.1\r\nA: b\r\n folded\r\n\r\n").status == HeadStatus::Bad);
  CHECK(parse_head("POST /ask HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n").status == HeadStatus::Bad);
  CHECK(parse_head("POST /ask HTTP/1.1\r\nContent-Length: 5\r\nContent-Length: 5\r\n\r\n").status == HeadStatus::Bad);
  CHECK(parse_head("POST /ask HTTP/1.1\r\nContent-Length: -1\r\n\r\n").status == HeadStatus::Bad);
  CHECK(parse_head("POST /ask HTTP/1.1\r\nContent-Length: 12x\r\n\r\n").status == HeadStatus::Bad);
  CHECK(parse_head(std::string("POST /ask HTTP/1.1\r\nA: b\0c\r\n\r\n", 33)).status == HeadStatus::Bad);
}

TEST_CASE("route_request: path, method, token, length") {
  const std::string auth = "Authorization: Bearer " + kTok + "\r\n";
  CHECK(route_request(head_of(req("POST /ask HTTP/1.1", auth + "Content-Length: 10\r\n")), kTok) == Route::Proceed);
  CHECK(route_request(head_of(req("POST /other HTTP/1.1", auth + "Content-Length: 10\r\n")), kTok) == Route::NotFound);
  CHECK(route_request(head_of(req("POST /ask?x=1 HTTP/1.1", auth + "Content-Length: 10\r\n")), kTok) == Route::NotFound);
  CHECK(route_request(head_of(req("GET /ask HTTP/1.1", auth)), kTok) == Route::MethodNotAllowed);
  CHECK(route_request(head_of(req("PUT /ask HTTP/1.1", auth)), kTok) == Route::MethodNotAllowed);
  CHECK(route_request(head_of(req("POST /ask HTTP/1.1", "Content-Length: 10\r\n")), kTok) == Route::Unauthorized);
  CHECK(route_request(head_of(req("POST /ask HTTP/1.1", "Authorization: Bearer " + std::string(64, 'b') + "\r\nContent-Length: 10\r\n")), kTok) == Route::Unauthorized);
  CHECK(route_request(head_of(req("POST /ask HTTP/1.1", "Authorization: Basic " + kTok + "\r\nContent-Length: 10\r\n")), kTok) == Route::Unauthorized);
  CHECK(route_request(head_of(req("POST /ask HTTP/1.1", "authorization: bearer " + kTok + "\r\nContent-Length: 10\r\n")), kTok) == Route::Proceed);
  CHECK(route_request(head_of(req("POST /ask HTTP/1.1", auth)), kTok) == Route::BadRequest);  // no Content-Length
  CHECK(route_request(head_of(req("POST /ask HTTP/1.1", auth + "Content-Length: 0\r\n")), kTok) == Route::BadRequest);
  CHECK(route_request(head_of(req("POST /ask HTTP/1.1", auth + "Content-Length: 8193\r\n")), kTok) == Route::BadRequest);
  CHECK(route_request(head_of(req("POST /ask HTTP/1.1", auth + "Content-Length: 8192\r\n")), kTok) == Route::Proceed);
  // an empty expected token never authorises anything
  CHECK(route_request(head_of(req("POST /ask HTTP/1.1", "Authorization: Bearer \r\nContent-Length: 10\r\n")), "") == Route::Unauthorized);
}

TEST_CASE("parse_ask_body: validation") {
  auto ok = parse_ask_body(R"({"text": "  why is the sky blue?  "})");
  CHECK(ok.ok);
  CHECK(ok.text == "why is the sky blue?");
  CHECK(parse_ask_body(R"({"text": "café 中文"})").ok);
  CHECK(!parse_ask_body("").ok);
  CHECK(!parse_ask_body("not json").ok);
  CHECK(!parse_ask_body("[1,2]").ok);
  CHECK(!parse_ask_body(R"({"text": 5})").ok);
  CHECK(!parse_ask_body(R"({"question": "x"})").ok);
  CHECK(!parse_ask_body(R"({"text": "   "})").ok);
  CHECK(!parse_ask_body(R"({"text": "a\u0000b"})").ok);
  CHECK(!parse_ask_body(std::string("{\"text\": \"\xff\xfe\"}")).ok);  // invalid UTF-8
  CHECK(parse_ask_body(nlohmann::json{{"text", std::string(kMaxQuestionChars, 'x')}}.dump()).ok);
  CHECK(!parse_ask_body(nlohmann::json{{"text", std::string(kMaxQuestionChars + 1, 'x')}}.dump()).ok);
  // 2000 two-byte characters are within the limit (characters, not bytes)
  std::string u;
  for (size_t i = 0; i < kMaxQuestionChars; ++i) u += "\xC3\xA9";
  CHECK(parse_ask_body(nlohmann::json{{"text", u}}.dump()).ok);
  CHECK(!parse_ask_body(std::string(kMaxBodyBytes + 1, ' ')).ok);
}

TEST_CASE("responses") {
  std::string r = answer_response("Hello \"there\"");
  CHECK(r.rfind("HTTP/1.1 200 OK\r\n", 0) == 0);
  CHECK(r.find("Connection: close") != std::string::npos);
  CHECK(r.find("Content-Type: application/json") != std::string::npos);
  const std::string body = r.substr(r.find("\r\n\r\n") + 4);
  CHECK(r.find("Content-Length: " + std::to_string(body.size())) != std::string::npos);
  CHECK(nlohmann::json::parse(body)["answer"] == "Hello \"there\"");
  CHECK(error_response(405, "x").find("Allow: POST") != std::string::npos);
  CHECK(error_response(429, "busy").rfind("HTTP/1.1 429 Too Many Requests", 0) == 0);
  const std::string e = error_response(504, "slow");
  CHECK(nlohmann::json::parse(e.substr(e.find("\r\n\r\n") + 4))["error"] == "slow");
}

TEST_CASE("constant_time_equal") {
  CHECK(constant_time_equal("abc", "abc"));
  CHECK(!constant_time_equal("abc", "abd"));
  CHECK(!constant_time_equal("abc", "abcd"));
  CHECK(!constant_time_equal("", "a"));
  CHECK(constant_time_equal("", ""));
}

TEST_CASE("token: generated, created once, reused") {
  const std::string t = generate_token();
  CHECK(is_valid_token(t));
  CHECK(t != generate_token());
  CHECK(!is_valid_token(std::string(63, 'a')));
  CHECK(!is_valid_token(std::string(64, 'g')));

  fs::path dir = temp_dir();
  const std::string a = load_or_create_token(dir);
  CHECK(is_valid_token(a));
  {
    std::ifstream in(dir / token_file_name(), std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(content == a + "\n");
  }
  CHECK(load_or_create_token(dir) == a);  // reused
  // a damaged file is replaced
  {
    std::ofstream o(dir / token_file_name(), std::ios::trunc);
    o << "short\n";
  }
  const std::string b = load_or_create_token(dir);
  CHECK(is_valid_token(b));
  CHECK(b != a);
  // a hand-written valid token (CRLF line ending) is kept
  {
    std::ofstream o(dir / token_file_name(), std::ios::trunc | std::ios::binary);
    o << kTok << "\r\n";
  }
  CHECK(load_or_create_token(dir) == kTok);
  std::error_code ec;
  fs::remove_all(dir, ec);
}
