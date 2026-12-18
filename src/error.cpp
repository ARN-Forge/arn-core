#include "arn/core/error.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <span>
#include <string>

namespace arn::core {

namespace {

bool contains_any_ci(std::string_view text, std::span<const std::string_view> markers) {
    if (text.empty())
        return false;
    std::string lower(text);
    std::ranges::transform(lower, lower.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return std::ranges::any_of(markers, [&](std::string_view marker) {
        return lower.find(marker) != std::string::npos;
    });
}

constexpr std::array<std::string_view, 6> quota_markers = {
    "exceeded your current quota", "quota exhausted", "billing account",
    "billing required",            "insufficient_quota", "limit: 0",
};

constexpr std::array<std::string_view, 8> context_markers = {
    "context length",   "context_length",               "context window",
    "maximum context",  "exceeds the available context", "exceed_context_size",
    "too many tokens",  "prompt is too long",
};

} // namespace

std::string_view to_string(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::invalid_argument: return "invalid_argument";
    case ErrorCode::invalid_configuration: return "invalid_configuration";
    case ErrorCode::authentication: return "authentication";
    case ErrorCode::permission_denied: return "permission_denied";
    case ErrorCode::rate_limited: return "rate_limited";
    case ErrorCode::quota_exceeded: return "quota_exceeded";
    case ErrorCode::context_overflow: return "context_overflow";
    case ErrorCode::network: return "network";
    case ErrorCode::timeout: return "timeout";
    case ErrorCode::canceled: return "canceled";
    case ErrorCode::invalid_request: return "invalid_request";
    case ErrorCode::provider_error: return "provider_error";
    case ErrorCode::invalid_response: return "invalid_response";
    case ErrorCode::invalid_tool_arguments: return "invalid_tool_arguments";
    case ErrorCode::tool_execution: return "tool_execution";
    case ErrorCode::resource_exhausted: return "resource_exhausted";
    case ErrorCode::internal: return "internal";
    case ErrorCode::not_found: return "not_found";
    case ErrorCode::io_error: return "io_error";
    case ErrorCode::invalid_data: return "invalid_data";
    case ErrorCode::unknown_tool: return "unknown_tool";
    case ErrorCode::model_unavailable: return "model_unavailable";
    }
    return "unknown";
}

bool default_retryable(ErrorCode code) noexcept {
    return code == ErrorCode::rate_limited || code == ErrorCode::network ||
           code == ErrorCode::timeout || code == ErrorCode::provider_error;
}

Error make_error(ErrorCode code, std::string message) {
    Error error;
    error.code = code;
    error.message = std::move(message);
    error.retryable = default_retryable(code);
    return error;
}

HttpClassification classify_http_status(int status, std::string_view body) {
    const bool quota = contains_any_ci(body, quota_markers);
    switch (status) {
    case 401: return {ErrorCode::authentication, false};
    case 402: return {ErrorCode::quota_exceeded, false};
    case 403: return {quota ? ErrorCode::quota_exceeded : ErrorCode::permission_denied, false};
    case 408: return {ErrorCode::timeout, false};
    case 413: return {ErrorCode::context_overflow, false};
    case 429: return quota ? HttpClassification{ErrorCode::quota_exceeded, false}
                           : HttpClassification{ErrorCode::rate_limited, true};
    case 500: case 502: case 503: case 504:
        return {ErrorCode::provider_error, true};
    default: break;
    }
    if (status >= 400 && status < 500)
        return {contains_any_ci(body, context_markers) ? ErrorCode::context_overflow
                                                       : ErrorCode::invalid_request,
                false};
    return {ErrorCode::provider_error, false};
}

} // namespace arn::core
