// maxapp: the build switch (kGateApprovedForTools) and the start-up security checks.
#include <doctest/doctest.h>

#include <typeinfo>

#include "app/build_flags.hpp"
#include "app/gate_authorizer.hpp"
#include "app/runner.hpp"
#include "app/wiring.hpp"
#include "brain/brain.hpp"
#include "testutil.hpp"

using namespace max;
using namespace max::app;
namespace fs = std::filesystem;

namespace {
std::shared_ptr<GateAuthorizer> fake_gate() {
  GateDeps d;
  d.say = [](const std::string&) {};
  d.listen = [](double) -> std::optional<std::string> { return std::nullopt; };
  d.audit = [](const gate::Json&) {};
  Json cfg = config_defaults();
  return std::make_shared<GateAuthorizer>(make_policy_context(cfg, "C:\\Users\\nobody\\max", "C:\\Users\\nobody"), d);
}
}  // namespace

TEST_CASE("wiring: the shipped build selects the memory-tools-only AllowList and passes NO built-in tools") {
  const std::vector<std::string> configured = {"Bash", "PowerShell", "Read", "Write", "WebFetch"};
  int made = 0;
  BrainWiring w = choose_brain_wiring<kGateApprovedForTools>(configured, [&] {
    ++made;
    return fake_gate();
  });
  if constexpr (!kGateApprovedForTools) {
    CHECK(made == 0);  // the gate is not even constructed
    CHECK_FALSE(w.computer_control);
    CHECK(w.gate == nullptr);
    CHECK(w.tools.empty());
    REQUIRE(w.authorizer);
    CHECK(typeid(*w.authorizer) == typeid(brain::AllowList));
    // memory tools only
    CHECK(w.authorizer->authorize("mcp__max__remember", {{"fact", "x"}}).allow);
    CHECK(w.authorizer->authorize("mcp__max__recall", nlohmann::json::object()).allow);
    CHECK_FALSE(w.authorizer->authorize("Bash", {{"command", "dir"}}).allow);
    CHECK_FALSE(w.authorizer->authorize("Read", {{"file_path", "C:\\x.txt"}}).allow);
    CHECK_FALSE(w.authorizer->authorize("mcp__max__desktop_click", nlohmann::json::object()).allow);
    // and what the CLI would be started with: an empty --tools list
    brain::BrainConfig bc;
    bc.tools = w.tools;
    brain::Brain b(bc, w.authorizer, nullptr);
    const auto args = b.build_args(std::nullopt);
    const auto it = std::find(args.begin(), args.end(), "--tools");
    REQUIRE(it != args.end());
    CHECK(*(it + 1) == "");
  } else {
    CHECK(made == 1);
    CHECK(w.computer_control);
    CHECK(w.tools == configured);
  }
}

TEST_CASE("wiring: the approved path (what the lead architect enables) selects the gate and the configured tools") {
  const std::vector<std::string> configured = {"Bash", "Read"};
  int made = 0;
  BrainWiring w = choose_brain_wiring<true>(configured, [&] {
    ++made;
    return fake_gate();
  });
  CHECK(made == 1);
  CHECK(w.computer_control);
  CHECK(w.gate != nullptr);
  CHECK(w.tools == configured);
  CHECK(typeid(*w.authorizer) == typeid(GateAuthorizer));
  BrainWiring off = choose_brain_wiring<false>(configured, [&] {
    ++made;
    return fake_gate();
  });
  CHECK(made == 1);
  CHECK(off.tools.empty());
}

TEST_CASE("wiring: no config key or command line can switch computer control on (source check)") {
  // The only reference to the decision is the constant; a flag named like an override must not exist in the program.
  const auto read = [](const char* rel) {
    auto b = maxtest::read_file(maxtest::source_dir() / rel);
    return std::string(b.begin(), b.end());
  };
  const std::string main_src = read("src/app/max_main.cpp");
  for (const char* forbidden : {"--enable-tools", "--computer-control", "--unsafe", "--allow-tools", "kGateApprovedForTools ="})
    CHECK_MESSAGE(main_src.find(forbidden) == std::string::npos, forbidden);
  const std::string runner_src = read("src/app/runner.cpp");
  CHECK(runner_src.find("wire_computer_control<kGateApprovedForTools>") != std::string::npos);
}

TEST_CASE("security config: data folder, agent folder and tool list are validated before any prompt") {
  maxtest::TempDir t, work;  // two unrelated folders: Max's and the agent's
  Json cfg = config_defaults();
  cfg["_root"] = narrow(t.path.wstring());
  cfg["brain"]["cwd"] = narrow(work.path.wstring());
  // [memory] data_dir = "data" under the root: fine
  CHECK(check_security_config(cfg, std::nullopt) == t.path);
  // a vault anywhere else is refused
  Json other = cfg;
  other["memory"]["data_dir"] = "elsewhere";
  CHECK_THROWS_AS(check_security_config(other, std::nullopt), ConfigError);
  // --data-dir must be a folder called "data"; its parent becomes Max's folder for the gate
  CHECK_THROWS_AS(check_security_config(cfg, t.path / L"vault"), ConfigError);
  CHECK(check_security_config(cfg, t.path / L"x" / L"data") == t.path / L"x");
  // the agent working folder may not be Max's own folder
  Json inside = cfg;
  inside["brain"]["cwd"] = narrow(t.path.wstring());
  CHECK_THROWS_AS(check_security_config(inside, std::nullopt), brain::ConfigRefused);
  // sub-agent / screen-control tools are refused even though they would not be passed on
  Json bad = cfg;
  bad["brain"]["tools"] = nlohmann::json::array({"Bash", "Task"});
  CHECK_THROWS_AS(check_security_config(bad, std::nullopt), brain::ConfigRefused);
}
