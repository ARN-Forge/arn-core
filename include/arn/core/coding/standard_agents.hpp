/** @file coding/standard_agents.hpp
 * @brief Standard coding-agent profiles: Explorer, Planner, Coder, Reviewer.
 *
 * Part of the optional coding module (CMake option ARN_CORE_WITH_CODING_WORKFLOW,
 * ON by default). The profiles refer to file tools (list_files, read_file,
 * search_files, write_file, delete_file) that the host application provides;
 * ARN Core itself ships no file or shell tools.
 */
#pragma once

#include "arn/core/agent/agent_registry.hpp"

#include <string_view>

namespace arn::core {

namespace standard_agents {

inline constexpr std::string_view explorer_id = "explorer";
inline constexpr std::string_view planner_id = "planner";
inline constexpr std::string_view coder_id = "coder";
inline constexpr std::string_view reviewer_id = "reviewer";

[[nodiscard]] AgentProfile explorer();
[[nodiscard]] AgentProfile planner();
[[nodiscard]] AgentProfile coder();
[[nodiscard]] AgentProfile reviewer();

// Creates a fresh, independent registry containing exactly the four standard
// profiles. No mutable process-global registry is used.
[[nodiscard]] AgentRegistry make_registry();

} // namespace standard_agents

} // namespace arn::core
