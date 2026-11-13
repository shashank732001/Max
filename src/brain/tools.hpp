// maxbrain: the in-process MCP server "max".  The brain serves tools/list and tools/call from a ToolRegistry; the model
// sees the tools as mcp__max__<name>.  remember/forget/recall are registered by register_memory_tools(); the desktop
// work registers its desktop_* tools in the same registry.
#pragma once
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace max {
class Memory;
}

namespace max::brain {

struct ToolDef {
  std::string name;
  std::string description;
  nlohmann::json input_schema = {{"type", "object"}, {"properties", nlohmann::json::object()}};
};

/// An image content block (MCP shape {"type":"image","data":<base64>,"mimeType":...}); sent after the text block.
struct ToolImage {
  std::string data_base64;
  std::string mime_type = "image/jpeg";
};

struct ToolResult {
  std::string text;
  bool is_error = false;
  std::vector<ToolImage> images;  // additive: empty for every tool except desktop_screenshot
};

class ToolRegistry {
 public:
  virtual ~ToolRegistry() = default;
  virtual std::vector<ToolDef> list() const = 0;
  /// Run one tool.  Called from a worker thread, possibly concurrently.  Unknown names and exceptions become error
  /// results (the model sees them), never protocol errors.
  virtual ToolResult call(const std::string& name, const nlohmann::json& arguments) = 0;
};

/// A mutex-protected map of name -> handler.
class SimpleToolRegistry final : public ToolRegistry {
 public:
  using Handler = std::function<ToolResult(const nlohmann::json& arguments)>;
  void add(ToolDef def, Handler handler);
  std::vector<ToolDef> list() const override;
  ToolResult call(const std::string& name, const nlohmann::json& arguments) override;

 private:
  mutable std::mutex mu_;
  std::vector<ToolDef> defs_;
  std::map<std::string, Handler> handlers_;
};

/// remember / forget / recall on `memory` (which must outlive the registry).
void register_memory_tools(SimpleToolRegistry& registry, Memory& memory);

}  // namespace max::brain
