// maxtts: ITransport over WinHTTP (HTTPS, keep-alive connection reused across requests, connect/read timeouts).
#pragma once
#include <atomic>
#include <mutex>
#include <string>

#include "tts/interfaces.hpp"

namespace max::tts {

class WinHttpTransport final : public ITransport {
 public:
  /// `base_url` such as "https://api.elevenlabs.io" (http:// works too, for the local test server).
  WinHttpTransport(std::string base_url, double connect_timeout_s, double read_timeout_s);
  ~WinHttpTransport() override;
  HttpResult request(const HttpRequest& req, const ChunkSink& on_chunk) override;
  void close() override;

 private:
  bool ensure_connected(HttpResult& fail);
  std::string base_url_;
  int connect_ms_, read_ms_;
  std::mutex mu_;
  void* session_ = nullptr;
  void* connection_ = nullptr;
  std::wstring host_;
  unsigned short port_ = 0;
  bool secure_ = true;
  bool parsed_ = false;
};

}  // namespace max::tts
