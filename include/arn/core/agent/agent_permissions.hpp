/** @file agent_permissions.hpp
 * @brief Conservative policy metadata for a future runtime.
 */
#pragma once
#include "arn/core/tool/tool_permissions.hpp"
#include <map>

namespace arn::core {
// PermissionDecision is defined in tool_permissions.hpp (shared with ToolPolicy).

/// Coding-oriented operation classes used by AgentRuntime's tool bindings.
/// Each maps onto the generic ToolPermission categories (tool_permissions_for());
/// new, non-coding code should declare ToolPermissions directly.
enum class OperationClass { read_file, write_file, delete_file, run_command, network, git_commit, git_push };

/// Generic permissions implied by an operation class:
/// read_file -> read; write_file, delete_file, git_commit -> write;
/// run_command -> execute; network -> network; git_push -> network | external_effects.
[[nodiscard]] constexpr ToolPermissions tool_permissions_for(OperationClass operation) noexcept {
    switch (operation) {
    case OperationClass::read_file: return ToolPermission::read;
    case OperationClass::write_file:
    case OperationClass::delete_file:
    case OperationClass::git_commit: return ToolPermission::write;
    case OperationClass::run_command: return ToolPermission::execute;
    case OperationClass::network: return ToolPermission::network;
    case OperationClass::git_push: return ToolPermission::network | ToolPermission::external_effects;
    }
    return ToolPermissions::from_bits(~ToolPermissions::known_bits); // unknown: always denied
}

/** @brief Value-owned policy configured by the trusted host, never by model instructions.
 * Unconfigured and unknown operations are denied. This type does not enforce policy
 * or change existing tool confirmations; a future runtime must enforce it before
 * executing tools. Prompt text and task intent cannot grant permissions.
 */
class AgentPermissions {
public:
    /// Returns deny for every operation without an explicit trusted-host decision.
    [[nodiscard]] PermissionDecision decision_for(OperationClass operation) const {
        switch (operation) {
        case OperationClass::read_file: case OperationClass::write_file:
        case OperationClass::delete_file: case OperationClass::run_command:
        case OperationClass::network: case OperationClass::git_commit:
        case OperationClass::git_push:
            if (const auto it = decisions_.find(operation); it != decisions_.end())
                return it->second;
            break;
        }
        return PermissionDecision::deny;
    }

    /// Configures a known operation; returns false for invalid enum values.
    [[nodiscard]] bool set_decision(OperationClass operation, PermissionDecision decision) {
        switch (decision) {
        case PermissionDecision::allow: case PermissionDecision::deny: case PermissionDecision::ask_user:
            break;
        default: return false;
        }
        switch (operation) {
        case OperationClass::read_file: case OperationClass::write_file:
        case OperationClass::delete_file: case OperationClass::run_command:
        case OperationClass::network: case OperationClass::git_commit:
        case OperationClass::git_push:
            decisions_[operation] = decision;
            return true;
        }
        return false;
    }
private:
    std::map<OperationClass, PermissionDecision> decisions_;
};
} // namespace arn::core
