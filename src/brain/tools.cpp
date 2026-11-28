#include "brain/tools.hpp"

#include "core/log.hpp"
#include "memory/memory.hpp"

namespace max::brain {

using nlohmann::json;

void SimpleToolRegistry::add(ToolDef def, Handler handler) {
  std::scoped_lock lk(mu_);
  handlers_[def.name] = std::move(handler);
  for (auto& d : defs_)
    if (d.name == def.name) {
      d = std::move(def);
      return;
    }
  defs_.push_back(std::move(def));
}

std::vector<ToolDef> SimpleToolRegistry::list() const {
  std::scoped_lock lk(mu_);
  return defs_;
}

ToolResult SimpleToolRegistry::call(const std::string& name, const json& arguments) {
  Handler h;
  {
    std::scoped_lock lk(mu_);
    auto it = handlers_.find(name);
    if (it == handlers_.end()) return ToolResult{"Unknown tool: " + name, true};
    h = it->second;
  }
  try {
    return h(arguments);
  } catch (const std::exception&) {
    log_warn("brain", "tool handler failed: {}", name);
    return ToolResult{"The tool failed.", true};
  }
}

static std::string trim(const std::string& s) {
  size_t a = s.find_first_not_of(" \t\r\n\f\v");
  if (a == std::string::npos) return {};
  return s.substr(a, s.find_last_not_of(" \t\r\n\f\v") - a + 1);
}

static std::string as_text(const json& args, const char* key) {
  if (!args.is_object() || !args.contains(key) || args[key].is_null()) return {};
  return args[key].is_string() ? args[key].get<std::string>() : args[key].dump();
}

void register_memory_tools(SimpleToolRegistry& registry, Memory& memory) {
  registry.add(
      ToolDef{"remember",
              "Save one durable fact about the owner to long-term memory. Call this on your own, without being asked and without "
              "announcing it, whenever the owner says something about themselves: name, family, pets, home, job, likes, dislikes, "
              "preferences, routines, plans. One call per fact, terse (a few words). Never store secrets.",
              {{"type", "object"},
               {"properties",
                {{"fact", {{"type", "string"}, {"description", "Terse fact, a few words."}}},
                 {"category", {{"type", "string"}, {"description", "Short category, e.g. preferences."}}}}},
               {"required", json::array({"fact"})}}},
      [&memory](const json& args) -> ToolResult {
        std::string fact = trim(as_text(args, "fact"));
        if (fact.empty()) return {"Nothing to remember.", true};
        std::string cat = as_text(args, "category");
        if (cat.empty()) cat = "general";
        try {
          return {"Saved (id " + memory.remember(fact, cat) + ").", false};
        } catch (const MemoryFull&) {
          return {"Core memory is full, so nothing was saved. Tell the user it is full and ask which remembered fact they want "
                  "to forget (use recall to list them), then call forget.",
                  true};
        } catch (const std::invalid_argument&) {
          return {"Refused: that text is empty or contains only secrets, so it was not stored. Secrets are never kept in "
                  "memory.",
                  true};
        } catch (const std::exception&) {
          log_warn("brain", "remember failed");
          return {"Could not save that to memory.", true};
        }
      });
  registry.add(ToolDef{"forget",
                       "Delete a remembered fact by its id (see recall).",
                       {{"type", "object"},
                        {"properties", {{"fact_id", {{"type", "string"}}}}},
                        {"required", json::array({"fact_id"})}}},
               [&memory](const json& args) -> ToolResult {
                 try {
                   bool removed = memory.forget(trim(as_text(args, "fact_id")));
                   return {removed ? "Forgotten." : "No fact with that id.", false};
                 } catch (const std::exception&) {
                   log_warn("brain", "forget failed");
                   return {"Could not update memory.", true};
                 }
               });
  registry.add(ToolDef{"forget_all",
                       "Erase everything remembered about the owner (all facts and the daily notes). Only when they clearly ask to "
                       "forget everything; the safety system asks them to confirm first.",
                       {{"type", "object"}, {"properties", json::object()}}},
               [&memory](const json&) -> ToolResult {
                 try {
                   return {"Forgot everything (" + std::to_string(memory.forget_all()) + " facts).", false};
                 } catch (const std::exception&) {
                   log_warn("brain", "forget_all failed");
                   return {"Could not update memory.", true};
                 }
               });
  registry.add(ToolDef{"recall", "List everything currently remembered, with ids.",
                       {{"type", "object"}, {"properties", json::object()}}},
               [&memory](const json&) -> ToolResult {
                 try {
                   std::string c = memory.context();
                   return {c.empty() ? "(nothing remembered yet)" : c, false};
                 } catch (const std::exception&) {
                   log_warn("brain", "recall failed");
                   return {"Memory is unavailable.", true};
                 }
               });
}

}  // namespace max::brain
