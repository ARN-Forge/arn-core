/**
 * @file token_estimator.hpp
 * @brief Pluggable token estimation used for context budgeting.
 *
 * Every number produced here is an ESTIMATE. ARN Core ships no tokenizer: real
 * token counts depend on the model's vocabulary and on how each provider
 * serializes a request, and only the provider knows them (they are reported
 * afterwards in Usage). The default HeuristicTokenEstimator deliberately
 * over-counts so that a request judged to fit usually does; when exact counts
 * matter, implement ITokenEstimator with the model's tokenizer.
 */

#pragma once

#include "arn/core/model/chat_model.hpp"
#include "arn/core/tool/tool.hpp"

#include <cstddef>
#include <span>
#include <string_view>

#include <nlohmann/json.hpp>

namespace arn::core {

/**
 * @brief Estimates how many tokens parts of a request will use.
 *
 * Implementations must be thread-safe for concurrent const calls (one
 * estimator may be shared by several sessions) and must not throw.
 */
class ITokenEstimator {
public:
    virtual ~ITokenEstimator() = default;

    /// Tokens for the system instruction (0 for an empty one).
    [[nodiscard]] virtual std::size_t estimate_system(std::string_view system_instruction) const noexcept = 0;
    /// Tokens for one conversation message, including its framing overhead.
    [[nodiscard]] virtual std::size_t estimate_message(const ChatMessage& message) const noexcept = 0;
    /// Tokens for the tool definitions sent with every request.
    [[nodiscard]] virtual std::size_t estimate_tools(std::span<const ToolDefinition> tools) const noexcept = 0;
};

/**
 * @brief Conservative default: about one token per 3 bytes of UTF-8 plus a
 *        fixed overhead per message, tool call and tool definition.
 *
 * Typical tokenizers average 3.5–4.5 bytes per token for English and code,
 * and fewer bytes per token for many other scripts (Cyrillic, CJK); dividing by
 * 3 therefore over-counts English and roughly matches dense scripts. Structured
 * values (tool arguments, tool results, schemas, provider data) are measured by
 * their compact JSON size without serializing them. Treat the result as an
 * estimate with an error of tens of percent, not as a count.
 */
class HeuristicTokenEstimator final : public ITokenEstimator {
public:
    struct Options {
        /// Bytes per token; values below 1 are treated as 1.
        std::size_t bytes_per_token{3};
        /// Added per message (role markers, separators).
        std::size_t per_message_overhead{8};
        /// Added per tool call or tool result (call id, function framing).
        std::size_t per_tool_call_overhead{12};
        /// Added per tool definition (function framing).
        std::size_t per_tool_overhead{16};
    };

    HeuristicTokenEstimator() = default;
    explicit HeuristicTokenEstimator(Options options) noexcept;

    [[nodiscard]] std::size_t estimate_system(std::string_view system_instruction) const noexcept override;
    [[nodiscard]] std::size_t estimate_message(const ChatMessage& message) const noexcept override;
    [[nodiscard]] std::size_t estimate_tools(std::span<const ToolDefinition> tools) const noexcept override;

    [[nodiscard]] const Options& options() const noexcept { return options_; }

    /// Tokens for `bytes` bytes of text (rounded up).
    [[nodiscard]] std::size_t tokens_for_bytes(std::size_t bytes) const noexcept;

private:
    Options options_{};
};

/// Compact serialized size of `value` in bytes, computed without serializing
/// it (string escapes are not counted, so it can be slightly lower than dump()).
[[nodiscard]] std::size_t approximate_json_size(const nlohmann::json& value) noexcept;

} // namespace arn::core
