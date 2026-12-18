#include "arn/core/tool/tool_permissions.hpp"

#include "arn/core/tool/tool.hpp"

#include <array>
#include <cstdio>
#include <optional>
#include <utility>

namespace arn::core {

namespace {

constexpr std::array<std::pair<ToolPermission, std::string_view>, 5> names = {{
    {ToolPermission::read, "read"},
    {ToolPermission::write, "write"},
    {ToolPermission::execute, "execute"},
    {ToolPermission::network, "network"},
    {ToolPermission::external_effects, "external_effects"},
}};

int rank(PermissionDecision decision) noexcept {
    switch (decision) {
    case PermissionDecision::allow: return 0;
    case PermissionDecision::ask_user: return 1;
    case PermissionDecision::deny: return 2;
    }
    return 2; // invalid enum values are treated as deny
}

PermissionDecision stricter(PermissionDecision a, PermissionDecision b) noexcept {
    return rank(a) >= rank(b) ? a : b;
}

// Values outside the enum (from casts) count as deny.
PermissionDecision sanitize(PermissionDecision decision) noexcept {
    return rank(decision) == 2 ? PermissionDecision::deny : decision;
}

} // namespace

std::string to_string(ToolPermissions permissions) {
    if (permissions.empty())
        return "none";
    std::string out;
    for (const auto& [permission, name] : names) {
        if (!permissions.contains(permission))
            continue;
        if (!out.empty())
            out += '|';
        out += name;
    }
    if (permissions.has_unknown()) {
        char buffer[32];
        std::snprintf(buffer, sizeof buffer, "unknown(0x%x)",
                      static_cast<unsigned>(permissions.bits() & ~ToolPermissions::known_bits));
        if (!out.empty())
            out += '|';
        out += buffer;
    }
    return out;
}

ToolPolicy ToolPolicy::compatible() {
    ToolPolicy policy;
    policy.undeclared = PermissionDecision::allow;
    policy.legacy_self_confirmation = true;
    return policy;
}

ToolPolicy ToolPolicy::allow_declared() {
    ToolPolicy policy;
    policy.read = policy.write = policy.execute = policy.network = policy.external_effects =
        PermissionDecision::allow;
    return policy;
}

PermissionDecision ToolPolicy::decision_for(ToolPermission permission) const noexcept {
    switch (permission) {
    case ToolPermission::read: return sanitize(read);
    case ToolPermission::write: return sanitize(write);
    case ToolPermission::execute: return sanitize(execute);
    case ToolPermission::network: return sanitize(network);
    case ToolPermission::external_effects: return sanitize(external_effects);
    }
    return PermissionDecision::deny;
}

ToolAuthorization authorize_tool(const ToolPolicy& policy, const ITool& tool) noexcept {
    const ToolDefinition& definition = tool.definition();
    ToolAuthorization result;

    std::optional<ToolPermissions> permissions = definition.permissions;
    if (const auto classified = policy.classifications.find(definition.name);
        classified != policy.classifications.end())
        permissions = classified->second;

    const auto per_tool = policy.tool_decisions.find(definition.name);
    const bool has_per_tool = per_tool != policy.tool_decisions.end();

    if (!permissions) {
        result.declared = false;
        result.decision = has_per_tool ? sanitize(per_tool->second) : sanitize(policy.undeclared);
        result.legacy_self_confirmation =
            policy.legacy_self_confirmation && result.decision == PermissionDecision::allow;
        // Outside compatibility mode the tool's own confirmation requirement
        // is enforced like for declared tools.
        if (!result.legacy_self_confirmation && tool.requires_confirmation())
            result.decision = stricter(result.decision, PermissionDecision::ask_user);
        return result;
    }

    result.declared = true;
    result.permissions = *permissions;
    PermissionDecision decision = PermissionDecision::allow;
    if (permissions->has_unknown()) {
        decision = PermissionDecision::deny;
    } else {
        for (const auto& [permission, name] : names) {
            if (permissions->contains(permission))
                decision = stricter(decision, policy.decision_for(permission));
        }
    }
    if (has_per_tool)
        decision = sanitize(per_tool->second);
    if (tool.requires_confirmation())
        decision = stricter(decision, PermissionDecision::ask_user);
    result.decision = decision;
    return result;
}

} // namespace arn::core
