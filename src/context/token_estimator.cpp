#include "arn/core/context/token_estimator.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <new>
#include <utility>
#include <vector>

namespace arn::core {

namespace {

constexpr std::size_t saturated = std::numeric_limits<std::size_t>::max() / 4;

std::size_t add(std::size_t a, std::size_t b) noexcept {
    return a > saturated - std::min(b, saturated) ? saturated : a + b;
}

std::size_t decimal_digits(std::uint64_t value) noexcept {
    std::size_t digits = 1;
    while (value >= 10) {
        value /= 10;
        ++digits;
    }
    return digits;
}

std::size_t scalar_size(const nlohmann::json& value) noexcept {
    switch (value.type()) {
    case nlohmann::json::value_t::null: return 4;
    case nlohmann::json::value_t::boolean: return value.get_ref<const bool&>() ? 4 : 5;
    case nlohmann::json::value_t::string: return value.get_ref<const std::string&>().size() + 2;
    case nlohmann::json::value_t::number_unsigned:
        return decimal_digits(value.get_ref<const std::uint64_t&>());
    case nlohmann::json::value_t::number_integer: {
        const auto number = value.get_ref<const std::int64_t&>();
        const auto magnitude = number < 0 ? 0 - static_cast<std::uint64_t>(number) : static_cast<std::uint64_t>(number);
        return decimal_digits(magnitude) + (number < 0 ? 1 : 0);
    }
    case nlohmann::json::value_t::number_float: return 17; // the longest round-trip form, roughly
    case nlohmann::json::value_t::binary: return value.get_ref<const nlohmann::json::binary_t&>().size();
    default: return 2; // empty container or discarded
    }
}

// Iterative so deeply nested values (tool results) cannot exhaust the stack.
std::size_t json_size(const nlohmann::json& root) {
    if (!root.is_structured())
        return scalar_size(root);
    std::vector<const nlohmann::json*> pending{&root};
    std::size_t total = 0;
    while (!pending.empty()) {
        const nlohmann::json* value = pending.back();
        pending.pop_back();
        if (!value->is_structured()) {
            total = add(total, scalar_size(*value));
            continue;
        }
        const std::size_t count = value->size();
        total = add(total, 2 + (count > 0 ? count - 1 : 0)); // brackets and commas
        if (value->is_object()) {
            for (auto it = value->begin(); it != value->end(); ++it) {
                total = add(total, it.key().size() + 3); // "key":
                pending.push_back(&it.value());
            }
        } else {
            for (const auto& element : *value)
                pending.push_back(&element);
        }
    }
    return total;
}

} // namespace

std::size_t approximate_json_size(const nlohmann::json& value) noexcept {
    try {
        return json_size(value);
    } catch (...) {
        return saturated; // out of memory: assume it is huge
    }
}

HeuristicTokenEstimator::HeuristicTokenEstimator(Options options) noexcept : options_(options) {}

std::size_t HeuristicTokenEstimator::tokens_for_bytes(std::size_t bytes) const noexcept {
    const std::size_t per_token = std::max<std::size_t>(options_.bytes_per_token, 1);
    return bytes / per_token + (bytes % per_token != 0 ? 1 : 0);
}

std::size_t HeuristicTokenEstimator::estimate_system(std::string_view system_instruction) const noexcept {
    if (system_instruction.empty())
        return 0;
    return add(options_.per_message_overhead, tokens_for_bytes(system_instruction.size()));
}

std::size_t HeuristicTokenEstimator::estimate_message(const ChatMessage& message) const noexcept {
    std::size_t bytes = message.text.size();
    std::size_t overhead = options_.per_message_overhead;
    for (const auto& call : message.tool_calls) {
        overhead = add(overhead, options_.per_tool_call_overhead);
        bytes = add(bytes, call.id.size() + call.name.size());
        bytes = add(bytes, !call.raw_arguments.empty() ? call.raw_arguments.size()
                                                        : approximate_json_size(call.arguments));
    }
    if (message.role == Role::tool) {
        overhead = add(overhead, options_.per_tool_call_overhead);
        bytes = add(bytes, message.tool_call_id.size() + message.tool_name.size());
        bytes = add(bytes, message.tool_result.is_string()
                               ? message.tool_result.get_ref<const std::string&>().size()
                               : approximate_json_size(message.tool_result));
    }
    // Provider data (Gemini raw parts) is replayed instead of, or next to, the
    // neutral fields; counting both keeps the estimate conservative.
    if (message.provider_data)
        bytes = add(bytes, approximate_json_size(message.provider_data->data));
    return add(overhead, tokens_for_bytes(bytes));
}

std::size_t HeuristicTokenEstimator::estimate_tools(std::span<const ToolDefinition> tools) const noexcept {
    std::size_t tokens = 0;
    for (const auto& tool : tools) {
        const std::size_t bytes =
            add(tool.name.size() + tool.description.size(), approximate_json_size(tool.parameter_schema));
        tokens = add(tokens, add(options_.per_tool_overhead, tokens_for_bytes(bytes)));
    }
    return tokens;
}

} // namespace arn::core
