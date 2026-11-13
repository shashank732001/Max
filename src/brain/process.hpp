// maxbrain: a child process with three pipes (stdin, stdout, stderr), no console window, UTF-8 bytes, and a Job Object
// so the whole process tree dies with Max (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) or on terminate_tree().
#pragma once
#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace max::brain {

/// RAII wrapper for a Win32 HANDLE.
class UniqueHandle {
 public:
  UniqueHandle() = default;
  explicit UniqueHandle(HANDLE h) : h_(h == INVALID_HANDLE_VALUE ? nullptr : h) {}
  UniqueHandle(UniqueHandle&& o) noexcept : h_(o.release()) {}
  UniqueHandle& operator=(UniqueHandle&& o) noexcept {
    if (this != &o) reset(o.release());
    return *this;
  }
  UniqueHandle(const UniqueHandle&) = delete;
  UniqueHandle& operator=(const UniqueHandle&) = delete;
  ~UniqueHandle() { reset(); }
  HANDLE get() const { return h_; }
  explicit operator bool() const { return h_ != nullptr; }
  HANDLE release() {
    HANDLE h = h_;
    h_ = nullptr;
    return h;
  }
  void reset(HANDLE h = nullptr) {
    if (h_) CloseHandle(h_);
    h_ = h;
  }

 private:
  HANDLE h_ = nullptr;
};

struct SpawnOptions {
  std::filesystem::path exe;
  std::vector<std::string> args;                  // UTF-8, argv[1..]
  std::filesystem::path cwd;                      // empty = inherit
  std::map<std::string, std::string> env_set;     // added/overridden (an empty value sets an empty variable)
  std::vector<std::string> env_remove;            // removed from the inherited environment
};

/// Quote one argument following the CommandLineToArgvW rules.
std::wstring quote_arg(const std::wstring& arg);

class ChildProcess {
 public:
  /// Throws std::runtime_error when the process cannot be created (message has the Win32 error code, no arguments).
  static std::unique_ptr<ChildProcess> spawn(const SpawnOptions& opts);
  ~ChildProcess();
  ChildProcess(const ChildProcess&) = delete;
  ChildProcess& operator=(const ChildProcess&) = delete;

  /// Blocking write of all bytes to the child's stdin; false when the pipe is closed.
  bool write(std::string_view bytes);
  void close_stdin();
  /// Blocking read; returns the byte count, 0 at end of stream or error.
  size_t read_stdout(char* buf, size_t n);
  size_t read_stderr(char* buf, size_t n);

  bool running() const;
  /// Wait for the process to exit; true if it did within the timeout.
  bool wait(double seconds);
  /// Kill the process and everything it started.
  void terminate_tree();
  DWORD pid() const { return pid_; }
  /// The child's working set (MiB) and the sum over its process tree (job), best effort.
  double working_set_mb() const;
  double tree_working_set_mb() const;

 private:
  ChildProcess() = default;
  UniqueHandle process_, job_, in_w_, out_r_, err_r_;
  DWORD pid_ = 0;
};

}  // namespace max::brain
