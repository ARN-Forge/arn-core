#include "arn/core/tool/tool_executor.hpp"

#include "arn/core/tool/tool_schema.hpp"

#include <string>
#include <utility>

namespace arn::core {

namespace {

using nlohmann::json;

// Model-chosen text placed into messages is bounded and stripped of controls.
std::string bounded_name(std::string_view name) {
    constexpr std::size_t limit = 128;
    std::string out;
    for (const char c : name.substr(0, limit)) {
        const auto u = static_cast<unsigned char>(c);
        out += (u >= 0x20 && u != 0x7f) ? c : '?';
    }
    return name.size() > limit ? out + "..." : out;
}

ToolCallOutcome not_executed(ToolCallStatus status, ErrorCode code, std::string_view error_code,
                             std::string message) {
    ToolCallOutcome outcome;
    outcome.status = status;
    outcome.result = {{"error", message}, {"error_code", error_code}};
    outcome.error = make_error(code, std::move(message));
    return outcome;
}

// The Stage 0 wording, kept for models and tests that rely on it.
ToolCallOutcome invalid_arguments(const std::string& name, const std::string& reason) {
    return not_executed(ToolCallStatus::invalid_arguments, ErrorCode::invalid_tool_arguments,
                        "invalid_tool_arguments",
                        "Invalid arguments for tool '" + bounded_name(name) + "': " + reason +
                            ". The tool was not executed. Call it again with a JSON object that "
                            "matches its parameter schema.");
}

ToolCallOutcome canceled_outcome() {
    return not_executed(ToolCallStatus::canceled, ErrorCode::canceled, "canceled", "Request cancelled.");
}

bool cancel_requested(const ToolExecutionOptions& options) {
    return options.stop.stop_requested() || (options.cancel && options.cancel->load());
}

std::string confirmation_summary(const std::string& name, ToolPermissions permissions, bool declared) {
    std::string summary = "Allow tool '" + name + "'";
    if (declared)
        summary += " (" + to_string(permissions) + ")";
    return summary + "?";
}

} // namespace

std::string_view to_string(ToolCallStatus status) noexcept {
    switch (status) {
    case ToolCallStatus::completed: return "completed";
    case ToolCallStatus::tool_failed: return "tool_failed";
    case ToolCallStatus::invalid_arguments: return "invalid_arguments";
    case ToolCallStatus::unknown_tool: return "unknown_tool";
    case ToolCallStatus::denied: return "denied";
    case ToolCallStatus::confirmation_required: return "confirmation_required";
    case ToolCallStatus::canceled: return "canceled";
    case ToolCallStatus::exception: return "exception";
    case ToolCallStatus::invalid_tool_definition: return "invalid_tool_definition";
    }
    return "unknown";
}

ToolCallOutcome execute_tool_call(const ToolRegistry& tools, const ToolCall& call,
                                  const ToolExecutionOptions& options) {
    static const ToolPolicy compatible_policy = ToolPolicy::compatible();
    const ToolPolicy& policy = options.policy ? *options.policy : compatible_policy;
    const auto progress = [&](const std::string& text) {
        if (options.on_progress)
            options.on_progress(text);
    };

    // 1. Cancellation.
    if (cancel_requested(options))
        return canceled_outcome();

    // 2. Malformed arguments (null is accepted for providers that predate
    //    argument_error, and validated as an empty object).
    std::string reason;
    if (!call.argument_error.empty())
        reason = call.argument_error;
    else if (!call.arguments.is_object() && !call.arguments.is_null())
        reason = std::string("arguments must be a JSON object, got ") + call.arguments.type_name();
    if (!reason.empty()) {
        progress("Rejected tool call with invalid arguments: " + bounded_name(call.name));
        return invalid_arguments(call.name, reason);
    }

    // 3. Lookup. Only registered tools exist; the model cannot name anything else.
    const auto tool = tools.find_tool(call.name);
    if (!tool) {
        progress("Rejected unknown tool: " + bounded_name(call.name));
        return not_executed(ToolCallStatus::unknown_tool, ErrorCode::unknown_tool, "unknown_tool",
                            "Unknown tool requested: " + bounded_name(call.name));
    }
    const ToolDefinition& definition = tool->definition();

    // 4. Schema.
    static const json empty_object = json::object();
    const json& checked = call.arguments.is_null() ? empty_object : call.arguments;
    if (auto valid = validate_tool_arguments(definition.parameter_schema, checked); !valid) {
        if (valid.error().code != ErrorCode::invalid_tool_arguments) {
            // The schema itself cannot be enforced: fail closed.
            progress("Rejected tool call (unsupported tool schema): " + definition.name);
            ToolCallOutcome outcome = not_executed(
                ToolCallStatus::invalid_tool_definition, ErrorCode::invalid_configuration, "tool_unavailable",
                "Tool '" + definition.name + "' is unavailable: its parameter schema cannot be validated. "
                "It was not executed.");
            outcome.error->message = "Tool '" + definition.name + "': " + valid.error().message;
            return outcome;
        }
        progress("Rejected tool call with invalid arguments: " + definition.name);
        return invalid_arguments(definition.name, valid.error().message);
    }

    // 5. Policy: decided by trusted configuration and the tool's own metadata.
    const ToolAuthorization authorization = authorize_tool(policy, *tool);
    const bool needs_handler =
        authorization.decision == PermissionDecision::ask_user ||
        (authorization.legacy_self_confirmation && tool->requires_confirmation());
    if (authorization.decision == PermissionDecision::deny)
        progress("Rejected tool call (not permitted): " + definition.name);
    else if (needs_handler && !options.confirm)
        progress("Rejected tool call (confirmation required): " + definition.name);
    if (authorization.decision == PermissionDecision::deny)
        return not_executed(ToolCallStatus::denied, ErrorCode::permission_denied, "permission_denied",
                            "Tool '" + definition.name + "' is not permitted by the application's policy. "
                            "It was not executed.");
    if (authorization.legacy_self_confirmation && tool->requires_confirmation() && !options.confirm)
        return not_executed(ToolCallStatus::confirmation_required, ErrorCode::permission_denied,
                            "confirmation_required",
                            "Tool '" + definition.name + "' requires confirmation, but no confirmation "
                            "handler is configured. It was not executed.");

    // 6. Confirmation of this exact call.
    bool confirmed = false;
    if (authorization.decision == PermissionDecision::ask_user) {
        if (!options.confirm)
            return not_executed(ToolCallStatus::confirmation_required, ErrorCode::permission_denied,
                                "confirmation_required",
                                "Tool '" + definition.name + "' requires confirmation, but no "
                                "confirmation handler is configured. It was not executed.");
        ConfirmationRequest request(definition.name, call.arguments,
                                    confirmation_summary(definition.name, authorization.permissions,
                                                         authorization.declared),
                                    authorization.permissions.changes_state() || !authorization.declared);
        request.permissions = authorization.permissions;
        request.call_id = call.id;
        request.stop_token = options.stop;
        bool approved = false;
        if (options.capture_exceptions) {
            try {
                approved = options.confirm(request);
            } catch (...) {
                ToolCallOutcome outcome = not_executed(
                    ToolCallStatus::exception, ErrorCode::internal, "confirmation_failed",
                    "The confirmation handler failed. Tool '" + definition.name + "' was not executed.");
                return outcome;
            }
        } else {
            approved = options.confirm(request);
        }
        // 7. A stop during the confirmation wins over the approval.
        if (cancel_requested(options))
            return canceled_outcome();
        if (!approved)
            progress("Tool call declined: " + definition.name);
        if (!approved)
            return not_executed(ToolCallStatus::denied, ErrorCode::permission_denied, "confirmation_denied",
                                "The user declined tool '" + definition.name + "'. It was not executed.");
        // The approval covers exactly what was shown. `call.arguments` is const
        // and is what the tool receives; refuse if the shown copy differs.
        if (request.name != definition.name || request.arguments != call.arguments)
            return not_executed(ToolCallStatus::denied, ErrorCode::permission_denied, "confirmation_denied",
                                "The approved action differs from the requested one. Tool '" +
                                    definition.name + "' was not executed.");
        confirmed = true;
    }
    if (cancel_requested(options))
        return canceled_outcome();

    // 8. Execution. A confirmation request the tool makes for the action that
    //    was just approved is answered without asking again; any other request
    //    (other arguments, another action) goes to the application's handler.
    ConfirmationFn tool_confirm;
    if (options.confirm) {
        tool_confirm = [&](const ConfirmationRequest& request) {
            if (confirmed && request.name == definition.name && request.arguments == call.arguments)
                return true;
            ConfirmationRequest forwarded = request;
            forwarded.stop_token = options.stop;
            if (forwarded.call_id.empty())
                forwarded.call_id = call.id;
            return options.confirm(forwarded);
        };
    }
    const ToolContext context{.cancel_requested = options.cancel,
                              .confirm = std::move(tool_confirm),
                              .stop_token = options.stop,
                              .call_id = call.id,
                              .permissions = authorization.permissions,
                              .confirmed = confirmed};

    progress("Running project tool: " + definition.name);
    ToolCallOutcome outcome;
    outcome.executed = true;
    ToolResult execution;
    if (options.capture_exceptions) {
        try {
            execution = tool->execute(call.arguments, context);
        } catch (const std::exception& exception) {
            outcome.status = ToolCallStatus::exception;
            outcome.error = make_error(ErrorCode::tool_execution,
                                       "Tool '" + definition.name + "' failed: " + exception.what());
            outcome.result = {{"error", "Tool '" + definition.name + "' failed."}, {"error_code", "tool_failed"}};
            return outcome;
        } catch (...) {
            outcome.status = ToolCallStatus::exception;
            outcome.error = make_error(ErrorCode::tool_execution, "Tool '" + definition.name + "' failed.");
            outcome.result = {{"error", "Tool '" + definition.name + "' failed."}, {"error_code", "tool_failed"}};
            return outcome;
        }
    } else {
        execution = tool->execute(call.arguments, context);
    }

    // 9. Outcome. The tool's payload is passed on unchanged.
    outcome.result = std::move(execution.result);
    if (execution.ok) {
        outcome.status = ToolCallStatus::completed;
    } else {
        outcome.status = ToolCallStatus::tool_failed;
        outcome.error = make_error(ErrorCode::tool_execution,
                                   execution.error_message.empty() ? "Tool '" + definition.name + "' failed."
                                                                   : std::move(execution.error_message));
    }
    return outcome;
}

} // namespace arn::core
