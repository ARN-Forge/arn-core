/**
 * @file error.hpp
 * @brief Machine-readable errors for ARN Core: ErrorCode, Error and Result<T>.
 *
 * Applications decide on `Error::code` (and `retryable`), never on the text.
 * The message is for people and never contains API keys.
 *
 * @code
 * arn::core::Result<std::string> answer = session.send("Hello", {}, stop.get_token());
 * if (answer) {
 *     std::cout << *answer;
 * } else if (answer.error().code == arn::core::ErrorCode::authentication) {
 *     ask_for_api_key();
 * } else if (answer.error().retryable) {
 *     schedule_retry(answer.error().retry_after);
 * } else {
 *     std::cerr << answer.error().message;
 * }
 * @endcode
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace arn::core {

/**
 * @brief Stable error categories.
 *
 * The numeric values are part of the API: they are never reused or renumbered,
 * and new codes are only appended. `to_string()` returns an equally stable name.
 */
enum class ErrorCode : std::uint8_t {
    /// A value passed by the caller is invalid (detected before any request).
    invalid_argument = 1,
    /// The setup cannot work: no provider or model, invalid endpoint, HTTPS without TLS support.
    invalid_configuration = 2,
    /// Missing or rejected credentials (no API key, HTTP 401).
    authentication = 3,
    /// Credentials are valid but not allowed to do this (HTTP 403), or a tool permission was declined.
    permission_denied = 4,
    /// Too many requests right now (HTTP 429 without a quota marker). Retryable.
    rate_limited = 5,
    /// Quota, credits or billing exhausted. Not retryable without a change on the account.
    quota_exceeded = 6,
    /// The request is too large for the model's context window or the server's limit.
    context_overflow = 7,
    /// Transport failure: connection refused or reset, DNS, TLS, read/write error. Usually retryable.
    network = 8,
    /// A connection or request timed out.
    timeout = 9,
    /// The operation was cancelled by the caller. Never retried.
    canceled = 10,
    /// The server rejected the request (HTTP 400/404/422 ...), for example an unknown model.
    invalid_request = 11,
    /// The provider failed (HTTP 5xx, or an error reported inside the stream).
    provider_error = 12,
    /// The response could not be understood (invalid JSON, empty or unsupported format).
    invalid_response = 13,
    /// The model produced tool arguments that are not a valid JSON object.
    invalid_tool_arguments = 14,
    /// A tool failed while running.
    tool_execution = 15,
    /// A configured limit was hit (response size, tool rounds).
    resource_exhausted = 16,
    /// An unexpected failure inside ARN Core or in user code it called.
    internal = 17,
    /// The requested item (for example a stored conversation) does not exist.
    not_found = 18,
    /// Reading or writing local storage failed (permissions, disk full, ...).
    io_error = 19,
    /// Stored or supplied data is corrupted, structurally invalid, or uses an
    /// unsupported format version.
    invalid_data = 20,
    /// The model called a tool that is not registered (or not exposed to it).
    unknown_tool = 21,
    /// No registered model satisfies a routing policy (Stage 6), or a model is
    /// not available. Allows a fallback to another model.
    model_unavailable = 22,
};

/// Stable snake_case name, e.g. "rate_limited". Returns "unknown" for values not listed above.
[[nodiscard]] std::string_view to_string(ErrorCode code) noexcept;

/**
 * @brief A classified failure.
 *
 * Small by design: the message is short and credential-free, and no response
 * bodies or request data are stored.
 */
struct Error {
    ErrorCode code{ErrorCode::internal};
    /// Human-readable description; never contains API keys.
    std::string message;
    /// HTTP status of the failed response, when there was one.
    std::optional<int> http_status;
    /// Whether repeating the same request later may succeed.
    bool retryable{false};
    /// Server-suggested delay (HTTP Retry-After), when known.
    std::optional<std::chrono::milliseconds> retry_after;
    /// Provider name, such as "DeepSeek", when the error came from a provider.
    std::string provider;
};

/// Default retryability for a code: true for rate_limited, network, timeout and provider_error.
[[nodiscard]] bool default_retryable(ErrorCode code) noexcept;

/// Builds an Error with `retryable` set from default_retryable().
[[nodiscard]] Error make_error(ErrorCode code, std::string message);

/// The outcome of an operation: a value, or an Error.
template <class T>
using Result = std::expected<T, Error>;

/// Shorthand for returning a failure from a function that returns Result<T>.
[[nodiscard]] inline std::unexpected<Error> fail(Error error) {
    return std::unexpected<Error>(std::move(error));
}
[[nodiscard]] inline std::unexpected<Error> fail(ErrorCode code, std::string message) {
    return std::unexpected<Error>(make_error(code, std::move(message)));
}

/// Category and retry decision for a failed HTTP response.
struct HttpClassification {
    ErrorCode code{ErrorCode::provider_error};
    bool retryable{false};
};

/**
 * @brief Classifies a non-2xx HTTP status, using the body to tell apart cases
 *        that share a status (quota versus rate limit, context overflow).
 *
 * | Status | Code | Retryable |
 * |---|---|---|
 * | 401 | authentication | no |
 * | 402 | quota_exceeded | no |
 * | 403 | permission_denied (quota_exceeded with a quota marker) | no |
 * | 408 | timeout | no |
 * | 413 | context_overflow | no |
 * | 429 | rate_limited (quota_exceeded with a quota marker) | yes (no) |
 * | other 4xx | invalid_request (context_overflow with a context marker) | no |
 * | 500, 502, 503, 504 | provider_error | yes |
 * | other 5xx and anything else | provider_error | no |
 *
 * Quota markers (case-insensitive) are the ones net::is_hard_quota_response()
 * has always used: "exceeded your current quota", "quota exhausted",
 * "billing account", "billing required", "insufficient_quota", "limit: 0".
 * Context markers: "context length", "context_length", "context window",
 * "maximum context", "exceeds the available context", "exceed_context_size",
 * "too many tokens", "prompt is too long".
 */
[[nodiscard]] HttpClassification classify_http_status(int status, std::string_view body = {});

} // namespace arn::core
