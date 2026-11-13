#include "memory/memory_script.hpp"

#include <cstdio>

#include "memory/memory.hpp"

using nlohmann::ordered_json;

namespace max {

static LocalTime parse_at(const std::string& s) {
  LocalTime t;
  if (std::sscanf(s.c_str(), "%d-%d-%d %d:%d", &t.year, &t.month, &t.day, &t.hour, &t.minute) != 5)
    throw std::runtime_error("bad time " + s);
  return t;
}


ordered_json run_memory_script(const ordered_json& script) {
  LocalTime clock_now = parse_at("2026-01-01 00:00");
  MemoryOptions opts;
  opts.clock = [&] { return clock_now; };
  opts.vault.kdf = KdfParams{1024, 1, 1};
  opts.vault.use_dpapi = false;
  opts.vault.allow_weak_kdf_for_tests = true;
  opts.vault.sleep = [](double) {};
  Memory mem(std::filesystem::path(widen(script["dir"].get<std::string>())), std::move(opts));
  const std::string pass = script["pass"];
  ordered_json results = ordered_json::array();
  for (const auto& op : script["ops"]) {
    const std::string name = op["op"];
    if (op.contains("at")) clock_now = parse_at(op["at"]);
    ordered_json r = ordered_json::object();
    r["op"] = name;
    try {
      if (name == "create") mem.create(pass);
      else if (name == "unlock") mem.unlock(pass);
      else if (name == "lock") mem.lock();
      else if (name == "remember") r["id"] = mem.remember(op["fact"].get<std::string>(), op.value("cat", std::string("general")));
      else if (name == "forget") r["removed"] = mem.forget(op["id"].get<std::string>());
      else if (name == "log") mem.log(op["text"].get<std::string>());
      else if (name == "context") r["text"] = mem.context();
      else if (name == "set_secret") mem.set_secret(op["name"], op["value"]);
      else if (name == "get_secret") {
        auto v = mem.get_secret(op["name"]);
        r["value"] = v ? ordered_json(*v) : ordered_json(nullptr);
      } else if (name == "rollover") {
        const std::string mode = op.value("summ", std::string("none"));
        Memory::Summarizer s;
        if (mode == "trunc") s = [](const std::string& raw) {
          std::string body = raw.substr(raw.find('\n') + 1), joined;
          for (char c : body) joined += (c == '\n') ? std::string("; ") : std::string(1, c);
          return pytext::truncate("S: " + joined, 40);
        };
        else if (mode == "fail") s = [](const std::string&) -> std::string { throw std::runtime_error("boom"); };
        else if (mode == "long") s = [](const std::string&) {
          std::string x = "L ";
          for (int i = 0; i < 400; ++i) x += "word ";
          return x;
        };
        else if (mode == "secret") s = [](const std::string&) { return std::string("key sk-ant-api03-ABCDEFGHIJKLMNOPQRSTUV0123456789 ok"); };
        mem.rollover(s);
      } else throw std::runtime_error("unknown op " + name);
    } catch (const MemoryFull&) {
      r["err"] = "MemoryFull";
    } catch (const std::invalid_argument&) {
      r["err"] = "ValueError";
    } catch (const VaultError&) {
      r["err"] = "VaultError";
    }
    results.push_back(std::move(r));
  }
  return results;
}

}  // namespace max
