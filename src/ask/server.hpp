// maxask: a minimal HTTP/1.1 listener for POST /ask on 127.0.0.1 (loopback ONLY: the bind address is not configurable),
// and the AskService interface the brain sits behind (so tests can fake it).
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace max::ask {

struct AskResult {
  enum class Status { Ok, Busy, NotReady, Timeout };
  Status status = Status::NotReady;
  std::string answer;  // plain speakable text when Ok
};

class AskService {
 public:
  virtual ~AskService() = default;
  /// Answer one question (already validated).  May block for a long time; one call at a time is guaranteed by the server.
  virtual AskResult ask(const std::string& question) = 0;
  /// Abort a running ask() (server shutdown).  Safe from any thread.
  virtual void cancel() {}
};

struct AskServerOptions {
  uint16_t port = 8777;        // 0 = pick a free port (tests)
  int max_connections = 4;     // more are closed at once
  double read_timeout_s = 5;   // longest silence while the request is being received
  double request_timeout_s = 10;  // longest the whole request may take to arrive
};

class AskServer {
 public:
  AskServer(std::shared_ptr<AskService> service, std::string token, AskServerOptions opts = {});
  ~AskServer();
  AskServer(const AskServer&) = delete;
  AskServer& operator=(const AskServer&) = delete;

  /// Bind 127.0.0.1:port and start accepting.  False (and `error` filled) on failure, e.g. port in use.
  bool start(std::string& error);
  /// Cancel a running question, close the listener and wait for the connection threads.  Idempotent.
  void stop();
  uint16_t port() const { return port_; }

 private:
  void accept_loop();
  void serve(uintptr_t sock);

  std::shared_ptr<AskService> service_;
  std::string token_;
  AskServerOptions opts_;
  uintptr_t listener_ = ~uintptr_t(0);
  uint16_t port_ = 0;
  std::thread accept_thread_;
  std::atomic<bool> stopping_{false};
  std::atomic<bool> busy_{false};
  std::mutex mu_;
  std::condition_variable cv_;
  int active_ = 0;
  bool wsa_ = false;
};

}  // namespace max::ask
