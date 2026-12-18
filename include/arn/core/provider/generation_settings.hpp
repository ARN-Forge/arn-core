/**
 * @file generation_settings.hpp
 * @brief Minimal sampling settings shared by the built-in providers.
 *
 * Deliberately small (Stage 1): only the two settings every built-in backend
 * supports. Unset fields are not sent, so the server's own default applies.
 */

#pragma once

#include <cmath>
#include <optional>
#include <string>

namespace arn::core {

/// Upper bound accepted for GenerationSettings::temperature.
inline constexpr double max_generation_temperature = 2.0;

struct GenerationSettings {
    /// Maximum number of tokens to generate; must be > 0 when set.
    /// Sent as `max_tokens` (OpenAI-compatible, DeepSeek) or
    /// `generationConfig.maxOutputTokens` (Gemini).
    std::optional<int> max_tokens;
    /// Sampling temperature; must be finite and within [0, 2] when set.
    std::optional<double> temperature;
};

/**
 * @brief Checks GenerationSettings before they are stored or sent.
 * @return An empty string when valid, otherwise a description of the problem.
 */
[[nodiscard]] inline std::string validate_generation_settings(const GenerationSettings& settings) {
    if (settings.max_tokens && *settings.max_tokens <= 0)
        return "max_tokens must be greater than 0";
    if (settings.temperature &&
        (!std::isfinite(*settings.temperature) || *settings.temperature < 0.0 ||
         *settings.temperature > max_generation_temperature))
        return "temperature must be a finite number between 0 and 2";
    return {};
}

} // namespace arn::core
