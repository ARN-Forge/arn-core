#pragma once

#include "arn/core/agent/agent_profile.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace arn::core {

// Owns an in-memory catalog of independent AgentProfile values. The registry
// describes available agents; AgentRuntime executes one selected profile, and
// AgentSession owns the mutable state of one execution.
class AgentRegistry {
public:
    // Registers a profile by stable id. Empty ids and duplicate ids are
    // rejected without replacing an existing profile.
    [[nodiscard]] bool register_profile(AgentProfile profile);

    // Returns an independent copy so callers cannot mutate registry state.
    [[nodiscard]] std::optional<AgentProfile> find(std::string_view id) const;

    // Returns independent copies ordered by stable id.
    [[nodiscard]] std::vector<AgentProfile> profiles() const;

    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] bool empty() const noexcept;

private:
    std::map<std::string, AgentProfile, std::less<>> profiles_;
};

} // namespace arn::core

// Compatibility: the coding profiles (standard_agents) moved to
// arn/core/coding/standard_agents.hpp (Stage 5). Builds without the coding
// module define ARN_CORE_CODING_WORKFLOW=0.
#if !defined(ARN_CORE_CODING_WORKFLOW) || ARN_CORE_CODING_WORKFLOW
#include "arn/core/coding/standard_agents.hpp"
#endif
