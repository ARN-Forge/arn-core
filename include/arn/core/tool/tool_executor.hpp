/**
 * @file tool_executor.hpp
 * @brief The single execution path for model tool calls.
 *
 * AgentSession (and through it AgentRuntime) runs every tool call through
 * execute_tool_call(). Applications that drive IChatModel themselves can use
 * it too. The steps, in order:
 *
 *  1. cancellation check;
 *  2. malformed arguments (ToolCall::argument_error, or not a JSON object):
 *     invalid_arguments, never executed;
 *  3. tool lookup in the registry: unknown_tool;
 *  4. argument validation against the tool's parameter schema
 *     (validate_tool_arguments()): invalid_arguments; a schema the validator
 *     cannot enforce: invalid_tool_definition (never executed);
 *  5. policy (authorize_tool()): denied;
 *  6. confirmation when the policy says ask_user: confirmation_required
 *     without a handler, denied when the user declines; the approval covers
 *     exactly this call's name and arguments;
 *  7. cancellation check (a stop during confirmation wins over the approval);
 *  8. execution with a ToolContext carrying the stop token;
 *  9. a structured outcome, including the JSON sent back to the model.
 *
 * A tool call is executed at most once; nothing is retried. Side effects that
 * already happened are not undone when a later step or a later tool call fails.
 */

#pragma once

#include "arn/core/error.hpp"
#include "arn/core/model/chat_model.hpp"
#include "arn/core/tool/tool_permissions.hpp"
#include "arn/core/tool/tool_registry.hpp"

#include <atomic>
#include <optional>
#include <stop_token>

#include <nlohmann/json.hpp>

namespace arn::core {

/// How a tool call ended.
enum class ToolCallStatus {
    completed,             ///< Executed; the tool reported success.
    tool_failed,           ///< Executed; the tool returned ToolResult::failure().
    invalid_arguments,     ///< Not executed: malformed or schema-violating arguments.
    unknown_tool,          ///< Not executed: no such tool is registered.
    denied,                ///< Not executed: the policy or the user said no.
    confirmation_required, ///< Not executed: confirmation needed but no handler is configured.
    canceled,              ///< Not executed (or interrupted): cancellation was requested.
    exception,             ///< The tool or the confirmation handler threw (captured).
    invalid_tool_definition, ///< Not executed: the tool's schema is unsupported or malformed (Stage 5.1).
};

/// The outcome of one tool call.
struct ToolCallOutcome {
    ToolCallStatus status{ToolCallStatus::exception};
    /// True when ITool::execute() was entered.
    bool executed{false};
    /// The tool-result payload for the model. For failures before execution:
    /// {"error": "...", "error_code": "..."} with error_code one of
    /// invalid_tool_arguments, unknown_tool, permission_denied,
    /// confirmation_denied, confirmation_required, canceled, tool_unavailable.
    nlohmann::json result;
    /// Classified error for every status except completed:
    /// tool_failed/exception -> tool_execution (internal for a confirmation
    /// handler exception), invalid_arguments -> invalid_tool_arguments,
    /// unknown_tool -> unknown_tool, denied/confirmation_required ->
    /// permission_denied, canceled -> canceled, invalid_tool_definition ->
    /// invalid_configuration.
    std::optional<Error> error;
};

/// Trusted inputs of execute_tool_call().
struct ToolExecutionOptions {
    /// Application policy; nullptr uses ToolPolicy::compatible().
    const ToolPolicy* policy{nullptr};
    /// Confirmation handler; empty: calls that need confirmation are refused.
    ConfirmationFn confirm;
    /// Cancellation, passed to the tool as ToolContext::stop_token.
    std::stop_token stop;
    /// Older cancellation flag, passed as ToolContext::cancel_requested.
    const std::atomic_bool* cancel{nullptr};
    /// Progress notices ("Running tool: ...").
    ProgressCallback on_progress;
    /// True: exceptions from the tool or the confirmation handler become
    /// ToolCallStatus::exception. False: they propagate to the caller.
    bool capture_exceptions{true};
};

/**
 * @brief Runs one model tool call through the steps listed in this header.
 *
 * `call.arguments` is passed to the tool unchanged (it is the object the user
 * approved). Never throws when `options.capture_exceptions` is true, except
 * std::bad_alloc.
 */
[[nodiscard]] ToolCallOutcome execute_tool_call(const ToolRegistry& tools, const ToolCall& call,
                                                const ToolExecutionOptions& options);

/// Stable name: "completed", "tool_failed", "invalid_arguments", ...
[[nodiscard]] std::string_view to_string(ToolCallStatus status) noexcept;

} // namespace arn::core
