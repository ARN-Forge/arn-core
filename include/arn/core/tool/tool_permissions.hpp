/**
 * @file tool_permissions.hpp
 * @brief Tool permission categories and the application's tool policy.
 *
 * A tool declares what kinds of effects it has (ToolDefinition::permissions).
 * The application decides, through a ToolPolicy, which of them are allowed,
 * which need the user's confirmation and which are denied. The model only
 * chooses a tool name and arguments; nothing in model output can change a
 * declaration or the policy.
 *
 * This is an application-level policy mechanism. It is NOT a sandbox: it does
 * not isolate tool code, and a tool that declares `read` but writes files is
 * not stopped by it. Tools are trusted native code; use operating-system
 * mechanisms (accounts, containers, seccomp, AppContainer, ...) to contain code
 * you do not trust.
 */

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace arn::core {

class ITool;

/// Policy outcome. ask_user is not an authorization until the user approves.
enum class PermissionDecision { allow, deny, ask_user };

/// One kind of effect a tool may have.
enum class ToolPermission : std::uint32_t {
    /// Reads application data, files or other local state.
    read = 1u << 0,
    /// Creates, modifies or deletes persistent data (files, records, settings).
    write = 1u << 1,
    /// Runs programs, scripts or code.
    execute = 1u << 2,
    /// Contacts other hosts.
    network = 1u << 3,
    /// Effects outside the application that cannot be undone by it:
    /// sending messages, payments, publishing, physical devices.
    external_effects = 1u << 4,
};

/// A set of ToolPermission values. Empty: the tool has no effects outside its
/// own computation (pure functions, formatting, arithmetic).
class ToolPermissions {
public:
    /// Every bit with a defined meaning.
    static constexpr std::uint32_t known_bits = 0x1f;

    constexpr ToolPermissions() noexcept = default;
    constexpr ToolPermissions(ToolPermission permission) noexcept // NOLINT: implicit by design
        : bits_(static_cast<std::uint32_t>(permission)) {}
    /// Raw bits, for serialization. Bits outside known_bits are kept and are
    /// always denied by ToolPolicy.
    [[nodiscard]] static constexpr ToolPermissions from_bits(std::uint32_t bits) noexcept {
        ToolPermissions permissions;
        permissions.bits_ = bits;
        return permissions;
    }

    [[nodiscard]] constexpr bool contains(ToolPermission permission) const noexcept {
        return (bits_ & static_cast<std::uint32_t>(permission)) != 0;
    }
    [[nodiscard]] constexpr bool empty() const noexcept { return bits_ == 0; }
    [[nodiscard]] constexpr bool has_unknown() const noexcept { return (bits_ & ~known_bits) != 0; }
    /// True when any permission beyond `read` is present (the action may change something).
    [[nodiscard]] constexpr bool changes_state() const noexcept { return (bits_ & ~1u) != 0; }
    [[nodiscard]] constexpr std::uint32_t bits() const noexcept { return bits_; }

    constexpr ToolPermissions& operator|=(ToolPermissions other) noexcept {
        bits_ |= other.bits_;
        return *this;
    }
    [[nodiscard]] friend constexpr ToolPermissions operator|(ToolPermissions a, ToolPermissions b) noexcept {
        return a |= b;
    }
    [[nodiscard]] friend constexpr bool operator==(ToolPermissions, ToolPermissions) noexcept = default;

private:
    std::uint32_t bits_{0};
};

[[nodiscard]] constexpr ToolPermissions operator|(ToolPermission a, ToolPermission b) noexcept {
    return ToolPermissions(a) | ToolPermissions(b);
}

/// "read|write", "none", or "unknown(0x40)" for undefined bits.
[[nodiscard]] std::string to_string(ToolPermissions permissions);

/**
 * @brief Trusted application configuration deciding which tool calls may run.
 *
 * Decision for one tool:
 *  1. Its permissions: `classifications[name]` when the application classified
 *     the tool, otherwise the tool's own ToolDefinition::permissions. A tool
 *     with neither is undeclared and gets `undeclared`.
 *  2. Otherwise the strictest decision over its permission categories
 *     (deny > ask_user > allow). No permissions at all: allow. Unknown bits: deny.
 *  3. `tool_decisions[name]`, when present, replaces that result.
 *  4. A tool whose requires_confirmation() is true is never below ask_user
 *     (except an undeclared tool in compatibility mode, see compatible()).
 *
 * The default-constructed policy is conservative: reads are allowed, every
 * other category needs confirmation, and undeclared tools are denied.
 */
struct ToolPolicy {
    PermissionDecision read{PermissionDecision::allow};
    PermissionDecision write{PermissionDecision::ask_user};
    PermissionDecision execute{PermissionDecision::ask_user};
    PermissionDecision network{PermissionDecision::ask_user};
    PermissionDecision external_effects{PermissionDecision::ask_user};
    /// Decision for tools that declare no permissions and are not classified.
    PermissionDecision undeclared{PermissionDecision::deny};
    /// True: undeclared tools run as before Stage 5 (when `undeclared` is
    /// allow): they ask for confirmation themselves through ToolContext::confirm,
    /// and one that requires_confirmation() is refused only when no
    /// confirmation handler is configured. Set by compatible().
    bool legacy_self_confirmation{false};
    /// The application's classification of tools by name; takes precedence over
    /// the tool's own declaration.
    std::map<std::string, ToolPermissions, std::less<>> classifications;
    /// Per-tool decisions by name; replace the category result.
    std::map<std::string, PermissionDecision, std::less<>> tool_decisions;

    /// The policy AgentSession uses when none is configured: the default
    /// categories for declared tools, and pre-Stage-5 behavior for undeclared
    /// tools (allowed, self-confirming). Migrate tools by declaring permissions.
    [[nodiscard]] static ToolPolicy compatible();
    /// Every category allowed except unknown bits; undeclared tools denied.
    /// For tests and fully trusted tool sets only.
    [[nodiscard]] static ToolPolicy allow_declared();
    /// Decision configured for one category.
    [[nodiscard]] PermissionDecision decision_for(ToolPermission permission) const noexcept;
};

/// The outcome of ToolPolicy for one tool.
struct ToolAuthorization {
    PermissionDecision decision{PermissionDecision::deny};
    /// Effective permissions (classification or declaration); empty when undeclared.
    ToolPermissions permissions;
    /// False when the tool declared nothing and was not classified.
    bool declared{false};
    /// True when the call may run only because the tool confirms by itself
    /// (compatibility mode); the executor then requires a confirmation handler
    /// if the tool requires_confirmation().
    bool legacy_self_confirmation{false};
};

/// Applies `policy` to `tool` (see ToolPolicy). Never throws.
[[nodiscard]] ToolAuthorization authorize_tool(const ToolPolicy& policy, const ITool& tool) noexcept;

} // namespace arn::core
