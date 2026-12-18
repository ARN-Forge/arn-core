#include "arn/core/agent/agent_registry.hpp"

#include <utility>

namespace arn::core {

bool AgentRegistry::register_profile(AgentProfile profile) {
    if (profile.id.empty()) {
        return false;
    }

    const std::string id = profile.id;
    return profiles_.emplace(id, std::move(profile)).second;
}

std::optional<AgentProfile> AgentRegistry::find(std::string_view id) const {
    const auto it = profiles_.find(id);
    if (it == profiles_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<AgentProfile> AgentRegistry::profiles() const {
    std::vector<AgentProfile> result;
    result.reserve(profiles_.size());
    for (const auto& entry : profiles_) {
        result.push_back(entry.second);
    }
    return result;
}

std::size_t AgentRegistry::size() const noexcept {
    return profiles_.size();
}

bool AgentRegistry::empty() const noexcept {
    return profiles_.empty();
}

} // namespace arn::core
