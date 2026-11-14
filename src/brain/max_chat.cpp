// max_chat: console chat with the Claude Code CLI through maxbrain.  Type a line, sentences print as they stream.
// SAFETY (this build): the real risk gate is not ported yet.  The only authorizers wired in are DenyAll (--deny-all) and
// the fixed memory-tools allow list (default): the model can call remember / forget / recall on a THROWAWAY memory vault
// in a temp folder, and every other tool call (shell, files, web) is denied by the PreToolUse hook.
//
//   max_chat.exe [--cli PATH] [--fixed] [--deny-all] [--once "text"]... [--interrupt-after-first-sentence] [--trace]
//                [--measure-idle SECONDS] [--keep] [--timeout SECONDS]
// Without --once it reads lines from stdin; "/stop" interrupts the running reply, "/quit" ends.
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <iostream>
#include <queue>
#include <random>
#include <thread>

#include "brain/authorizer.hpp"
#include "brain/brain.hpp"
#include "core/log.hpp"
#include "core/util.hpp"
#include "memory/memory.hpp"

using namespace max;
using namespace max::brain;
using Clock = std::chrono::steady_clock;


int main(int argc, char** argv) {
  std::vector<std::string> once;
  std::string cli;
  bool fixed = false, deny_all = false, trace = false, keep = false, probe_interrupt = false;
  int interrupt_after = 0;
  double measure_idle = -1, timeout_s = 0;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
    if (a == "--cli") cli = next();
    else if (a == "--deny-all") deny_all = true;
    else if (a == "--fixed") fixed = true;  // the old behaviour: one model (Sonnet) at effort low, no switching
    else if (a == "--once") once.push_back(next());
    else if (a == "--interrupt-after-first-sentence") interrupt_after = 1;
    else if (a == "--interrupt-after-sentences") interrupt_after = std::stoi(next());
    else if (a == "--trace") trace = true;
    else if (a == "--keep") keep = true;
    else if (a == "--probe-interrupt") probe_interrupt = true;
    else if (a == "--measure-idle") measure_idle = std::stod(next());
    else if (a == "--timeout") timeout_s = std::stod(next());
    else {
      std::cerr << "unknown argument " << a << "\n";
      return 2;
    }
  }
  SetConsoleOutputCP(CP_UTF8);
  LogOptions lo;
  lo.console = true;
  lo.level = trace ? LogLevel::Debug : LogLevel::Warning;
  log_configure(lo);

  // Throwaway memory vault (never the owner's data folder): temp folder, weak KDF, no Windows binding.
  std::random_device rd;
  std::filesystem::path dir = std::filesystem::temp_directory_path() / ("max-chat-" + std::to_string(rd()));
  std::filesystem::create_directories(dir);
  MemoryOptions mo;
  mo.vault.kdf = KdfParams{1024, 1, 1};
  mo.vault.use_dpapi = false;
  mo.vault.allow_weak_kdf_for_tests = true;
  Memory memory(dir, std::move(mo));
  memory.create("throwaway-" + std::to_string(rd()) + "-chat-vault");

  auto registry = std::make_shared<SimpleToolRegistry>();
  register_memory_tools(*registry, memory);
  std::shared_ptr<Authorizer> authorizer;
  if (deny_all) authorizer = std::make_shared<DenyAll>();
  else authorizer = std::make_shared<AllowList>();

  BrainConfig cfg;
  if (!cli.empty()) cfg.cli_path = widen(cli);
  if (timeout_s > 0) cfg.turn_timeout_s = timeout_s;
  if (fixed) {
    cfg.auto_model = false;
    cfg.effort = "low";
  }
  Brain brain(cfg, authorizer, registry, [&] { return memory.context(); });

  const auto t_start = Clock::now();
  try {
    brain.start();
  } catch (const BrainError& e) {
    std::cout << "[error] " << e.spoken << "\n";
    return 1;
  }
  const double start_ms = std::chrono::duration<double, std::milli>(Clock::now() - t_start).count();
  std::cout << "[session started in " << static_cast<int>(start_ms) << " ms; authorizer: " << (deny_all ? "DenyAll" : "memory tools only") << "]\n";

  auto report_memory = [&] {
    MemoryInfo me = process_memory();
    auto s = brain.session();
    std::cout << "[memory] max_chat working set " << me.working_set_mb << " MiB, private " << me.private_mb << " MiB";
    if (s && s->process())
      std::cout << "; claude.exe working set " << s->process()->working_set_mb() << " MiB, process tree " << s->process()->tree_working_set_mb() << " MiB";
    std::cout << "\n";
  };

  if (probe_interrupt) {  // protocol probe without any model request: the CLI must accept and answer an interrupt
    auto s = brain.session();
    const auto t0 = Clock::now();
    bool ok = s && s->interrupt_sync(10);
    std::cout << "[interrupt control request " << (ok ? "answered success" : "NOT answered") << " in "
              << static_cast<int>(std::chrono::duration<double, std::milli>(Clock::now() - t0).count()) << " ms]" << std::endl;
    brain.close();
    memory.lock();
    std::error_code ec;
    if (!keep) std::filesystem::remove_all(dir, ec);
    return ok ? 0 : 1;
  }

  if (measure_idle >= 0) {
    std::this_thread::sleep_for(std::chrono::duration<double>(measure_idle));
    report_memory();
    brain.close();
    memory.lock();
    std::error_code ec;
    if (!keep) std::filesystem::remove_all(dir, ec);
    return 0;
  }

  auto run_turn = [&](const std::string& line) {
    const auto t0 = Clock::now();
    int heard = 0;
    TurnResult r = brain.ask(line, [&](const std::string& sentence) {
      double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
      std::cout << "[" << static_cast<int>(ms) << " ms] " << sentence << "\n" << std::flush;
      if (interrupt_after > 0 && ++heard == interrupt_after) brain.interrupt();
    });
    std::cout << "[turn: " << r.sentences << " sentence(s), first sentence " << static_cast<int>(r.timing.first_sentence)
              << " ms, first event " << static_cast<int>(r.timing.first_event) << " ms, done " << static_cast<int>(r.timing.done)
              << " ms, model " << r.model << ", tier " << (r.tier.empty() ? "-" : r.tier) << ", escalations " << r.escalations << (r.interrupted ? ", interrupted" : "") << (r.failed ? ", FAILED" : "") << "]\n";
  };

  if (!once.empty()) {
    for (const auto& line : once) {
      std::cout << "> " << line << "\n";
      run_turn(line);
    }
    // what the (throwaway) memory holds afterwards
    try {
      for (const auto& f : memory.facts()) std::cout << "[memory] " << f.id << " " << f.category << ": " << f.text << "\n";
    } catch (const std::exception&) {
    }
    report_memory();
  } else {
    std::cout << "Type a line and press Enter. /stop interrupts, /quit ends.\n";
    std::mutex mu;
    std::condition_variable cv;
    std::queue<std::string> lines;
    bool eof = false, busy = false;
    std::thread worker([&] {
      for (;;) {
        std::string line;
        {
          std::unique_lock lk(mu);
          cv.wait(lk, [&] { return !lines.empty() || eof; });
          if (lines.empty()) return;
          line = std::move(lines.front());
          lines.pop();
          busy = true;
        }
        run_turn(line);
        {
          std::scoped_lock lk(mu);
          busy = false;
        }
      }
    });
    std::string line;
    while (std::getline(std::cin, line)) {
      if (line == "/quit") break;
      if (line == "/stop") {
        brain.interrupt();
        continue;
      }
      if (line.empty()) continue;
      std::scoped_lock lk(mu);
      lines.push(line);
      cv.notify_all();
    }
    {
      std::scoped_lock lk(mu);
      eof = true;
    }
    cv.notify_all();
    brain.interrupt();
    worker.join();
  }
  brain.close();
  memory.lock();
  std::error_code ec;
  if (!keep) std::filesystem::remove_all(dir, ec);
  return 0;
}
