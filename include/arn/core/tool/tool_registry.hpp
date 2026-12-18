/**
 * @file tool_registry.hpp
 * @brief Registry for storing, querying, and dispatching agent tools.
 */

#pragma once

#include "arn/core/error.hpp"
#include "arn/core/tool/tool.hpp"

#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace arn::core {

/**
 * @brief Thread-compatible collection of registered tools.
 *
 * Provides registration, lookup, schema aggregation for LLM prompts,
 * and dispatching of tool execution requests.
 */
class ToolRegistry {
public:
    ToolRegistry() = default;

    /**
     * @brief Registers a new tool in the registry.
     * @param tool Shared pointer to the tool instance.
     * @return True if registered; false if the tool is null, has an empty name,
     *         a tool with the same name already exists, or its parameter schema
     *         uses JSON Schema features the validator cannot enforce (Stage 5.1,
     *         see tool_schema.hpp). add_tool() reports which.
     */
    bool register_tool(std::shared_ptr<ITool> tool);

    /**
     * @brief Registers a tool and explains a refusal.
     * @return ErrorCode::invalid_argument naming the reason: null tool, empty
     *         name, duplicate name, or an unsupported/malformed parameter schema
     *         (keyword and location, e.g. "schema.properties.path: unsupported
     *         keyword 'pattern'").
     */
    [[nodiscard]] Result<void> add_tool(std::shared_ptr<ITool> tool);

    /**
     * @brief Removes a tool from the registry by name.
     * @param name Name of the tool to unregister.
     * @return True if the tool was found and removed; false otherwise.
     */
    bool unregister_tool(std::string_view name);

    /**
     * @brief Looks up a tool by name.
     * @param name Name of the tool.
     * @return Shared pointer to the tool, or nullptr if not found.
     */
    [[nodiscard]] std::shared_ptr<ITool> find_tool(std::string_view name) const;

    /**
     * @brief Checks if a tool with the specified name is registered.
     * @param name Name of the tool.
     * @return True if registered, false otherwise.
     */
    [[nodiscard]] bool has_tool(std::string_view name) const;

    /**
     * @brief Retrieves definitions of all registered tools.
     * @return Vector of ToolDefinition structs (a copy; see definition_list()).
     */
    [[nodiscard]] std::vector<ToolDefinition> definitions() const;

    /**
     * @brief The definitions of all registered tools, ordered by name, without
     *        copying. Captured when each tool is registered. Valid until the
     *        registry is next modified.
     */
    [[nodiscard]] std::span<const ToolDefinition> definition_list() const noexcept { return definitions_; }

    /**
     * @brief Generates a JSON array of tool definitions formatted for model function declarations.
     * @return nlohmann::json array of tool objects with name, description, and parameters.
     */
    [[nodiscard]] nlohmann::json definitions_json() const;

    /**
     * @brief Executes a tool by name, without validation, policy or confirmation.
     * @deprecated Low-level dispatch kept for compatibility. Agent code should use
     *             execute_tool_call() (tool_executor.hpp), which AgentSession uses.
     * @param name Name of the tool to execute.
     * @param arguments JSON arguments to pass to the tool.
     * @param context Execution context with cancellation token and confirmation handler.
     * @return ToolResult from the tool, or ToolResult::failure if tool is unknown.
     */
    [[nodiscard]] ToolResult execute(const std::string& name, const nlohmann::json& arguments,
                                     const ToolContext& context = {}) const;

    /// Returns the number of registered tools.
    [[nodiscard]] std::size_t size() const noexcept;
    /// Checks whether the registry is empty.
    [[nodiscard]] bool empty() const noexcept;
    /// Clears all registered tools.
    void clear();

private:
    void rebuild_definitions();

    std::map<std::string, std::shared_ptr<ITool>, std::less<>> tools_;
    std::vector<ToolDefinition> definitions_; // same order as tools_
};

} // namespace arn::core
