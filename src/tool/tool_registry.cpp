#include "arn/core/tool/tool_registry.hpp"

#include "arn/core/tool/tool_schema.hpp"

namespace arn::core {

bool ToolRegistry::register_tool(std::shared_ptr<ITool> tool) {
    return add_tool(std::move(tool)).has_value();
}

Result<void> ToolRegistry::add_tool(std::shared_ptr<ITool> tool) {
    if (!tool)
        return fail(ErrorCode::invalid_argument, "Cannot register a null tool.");
    const auto& definition = tool->definition();
    const auto& name = definition.name;
    if (name.empty())
        return fail(ErrorCode::invalid_argument, "Cannot register a tool with an empty name.");
    if (tools_.contains(name))
        return fail(ErrorCode::invalid_argument, "A tool named '" + name + "' is already registered.");
    // Fail closed: a schema with constraints the validator cannot enforce
    // would otherwise be accepted while silently not checking them.
    if (auto schema = validate_tool_schema(definition.parameter_schema); !schema)
        return fail(ErrorCode::invalid_argument, "Tool '" + name + "': " + schema.error().message);
    tools_.emplace(name, std::move(tool));
    rebuild_definitions();
    return {};
}

void ToolRegistry::rebuild_definitions() {
    std::vector<ToolDefinition> definitions;
    definitions.reserve(tools_.size());
    for (const auto& [name, tool] : tools_)
        definitions.push_back(tool->definition());
    definitions_ = std::move(definitions);
}

bool ToolRegistry::unregister_tool(std::string_view name) {
    const auto it = tools_.find(name);
    if (it == tools_.end())
        return false;
    tools_.erase(it);
    rebuild_definitions();
    return true;
}

std::shared_ptr<ITool> ToolRegistry::find_tool(std::string_view name) const {
    const auto it = tools_.find(name);
    return it != tools_.end() ? it->second : nullptr;
}

bool ToolRegistry::has_tool(std::string_view name) const {
    return tools_.contains(name);
}

std::vector<ToolDefinition> ToolRegistry::definitions() const {
    std::vector<ToolDefinition> defs;
    defs.reserve(tools_.size());
    for (const auto& [name, tool] : tools_) {
        defs.push_back(tool->definition());
    }
    return defs;
}

nlohmann::json ToolRegistry::definitions_json() const {
    nlohmann::json array = nlohmann::json::array();
    for (const auto& [name, tool] : tools_) {
        const auto& def = tool->definition();
        array.push_back({
            {"name", def.name},
            {"description", def.description},
            {"parameters", def.parameter_schema}
        });
    }
    return array;
}

ToolResult ToolRegistry::execute(const std::string& name, const nlohmann::json& arguments,
                                 const ToolContext& context) const {
    const auto tool = find_tool(name);
    if (!tool)
        return ToolResult::failure("Unknown tool requested: " + name);
    return tool->execute(arguments, context);
}

std::size_t ToolRegistry::size() const noexcept {
    return tools_.size();
}

bool ToolRegistry::empty() const noexcept {
    return tools_.empty();
}

void ToolRegistry::clear() {
    tools_.clear();
    definitions_.clear();
}

} // namespace arn::core
