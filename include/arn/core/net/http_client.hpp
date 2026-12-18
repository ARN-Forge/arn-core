/**
 * @file http_client.hpp
 * @brief Resilient HTTP client utilities with retry, exponential backoff, and SSE streaming.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <thread>

#include <httplib.h>

#include "arn/core/error.hpp"
#include "arn/core/net/stream_limits.hpp"

#include <optional>

// arn-core passes its cancellation token to httplib as Request::interrupt, which
// only its patched cpp-httplib 0.18.3 has (cmake/ArnCoreHttplib.cmake). Any
// other httplib.h found first would also change the httplib::Request layout
// between translation units, so refuse to build instead.
#if !defined(CPPHTTPLIB_ARN_INTERRUPT_PATCH) || CPPHTTPLIB_ARN_INTERRUPT_PATCH != 1
#error "arn-core requires its patched cpp-httplib (CPPHTTPLIB_ARN_INTERRUPT_PATCH); another httplib.h was found first"
#endif

namespace arn::core::net {

/// Default maximum number of attempts for transient HTTP requests.
constexpr int max_request_attempts = 3;

/// Callback for reporting status and retry progress to the consumer.
using ProgressCallback = std::function<void(std::string_view message)>;
/// Callback for delivering decoded SSE event chunks.
using EventCallback = std::function<void(std::string_view event_data)>;

/**
 * @brief Detects a 429 response that clearly reports exhausted quota or billing limits.
 *
 * @param response httplib::Result returned from a request.
 * @param error_body Optional provider error body used for quota classification.
 * @return True when immediately retrying cannot succeed without a quota/billing change.
 */
[[nodiscard]] bool is_hard_quota_response(const httplib::Result& response,
                                          std::string_view error_body = {});

/**
 * @brief Evaluates whether an HTTP result is transient and eligible for retry.
 *
 * Returns true for network transport errors (null response) and transient HTTP status codes
 * 429 and 5xx. A 429 body that clearly reports exhausted quota is terminal, and so is
 * httplib::Error::Canceled: the request was deliberately aborted (cancellation or a
 * StreamLimits bound), so repeating it cannot help.
 *
 * Implemented with classify_http_status() and transport_error(), so the retry
 * decision and the ErrorCode reported to the caller always agree.
 *
 * @param response httplib::Result returned from a request.
 * @param error_body Optional provider error body used for quota classification.
 * @return True if the request should be retried, false otherwise.
 */
[[nodiscard]] bool should_retry(const httplib::Result& response,
                                std::string_view error_body = {});

/**
 * @brief Classifies a transport-level failure (no HTTP response).
 *
 * Canceled -> ErrorCode::canceled (never retried); ConnectionTimeout ->
 * ErrorCode::timeout; every other transport error (connection refused or
 * reset, DNS, TLS, read or write failure, including a read timeout) ->
 * ErrorCode::network. The message is "Network request failed: <reason>".
 */
[[nodiscard]] Error transport_error(httplib::Error error);

/// The Retry-After header of @p response in seconds (0-60), when present and numeric.
[[nodiscard]] std::optional<std::chrono::milliseconds> retry_after(const httplib::Result& response);

/**
 * @brief Computes the backoff duration before the next retry attempt.
 *
 * Respects the `Retry-After` HTTP header if present. Otherwise applies exponential
 * backoff with randomized jitter.
 *
 * @param response Previous HTTP result.
 * @param attempt 0-based attempt index.
 * @return Delay duration in milliseconds.
 */
[[nodiscard]] std::chrono::milliseconds retry_delay(const httplib::Result& response, int attempt);

/**
 * @brief Executes an HTTP request with automatic retry and cooperative cancellation.
 * @tparam RequestFn Callable returning `httplib::Result`.
 * @param request Lambda or functor executing the HTTP request.
 * @param cancel_requested Optional pointer to atomic cancellation flag.
 * @param max_attempts Maximum attempts allowed (default 3).
 * @return Final httplib::Result.
 */
template <typename RequestFn>
auto execute_with_retry(RequestFn&& request, const std::atomic_bool* cancel_requested = nullptr,
                        int max_attempts = max_request_attempts) {
    for (int attempt = 0;; ++attempt) {
        auto response = request();
        if ((cancel_requested && cancel_requested->load()) || !should_retry(response) ||
            attempt + 1 >= max_attempts)
            return response;
        const auto deadline = std::chrono::steady_clock::now() + retry_delay(response, attempt);
        while (std::chrono::steady_clock::now() < deadline) {
            if (cancel_requested && cancel_requested->load())
                return response;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
}

/**
 * @brief Executes a streaming HTTP request with retry logic guarded against partial replays.
 *
 * If any event was already delivered to the user (@c received_event is true), the request
 * is NOT retried to prevent duplicating text output.
 *
 * @tparam RequestFn Callable returning `httplib::Result`.
 * @tparam ProgressFn Callable receiving progress messages.
 * @param request Lambda executing the streaming HTTP request.
 * @param received_event Reference to boolean tracking if any event payload was delivered.
 * @param error_body Current provider error response used to classify hard quota failures.
 * @param cancel_requested Optional pointer to atomic cancellation flag.
 * @param on_progress Optional callback for status and retry notices.
 * @param max_attempts Maximum attempts allowed (default 3).
 * @return Final httplib::Result.
 */
template <typename RequestFn, typename ProgressFn = ProgressCallback>
auto execute_stream_with_retry(RequestFn&& request, const bool& received_event,
                               const std::string& error_body,
                               const std::atomic_bool* cancel_requested = nullptr,
                               const ProgressFn& on_progress = {},
                               int max_attempts = max_request_attempts) {
    for (int attempt = 0;; ++attempt) {
        if (on_progress)
            on_progress("Waiting for provider response (attempt " + std::to_string(attempt + 1) +
                        ")");
        auto response = request();
        const bool hard_quota = is_hard_quota_response(response, error_body);
        // Never replay a partially printed answer: retrying then would show
        // duplicated text to the person using ARN.
        if ((cancel_requested && cancel_requested->load(std::memory_order_relaxed)) ||
            received_event || hard_quota || !should_retry(response, error_body) ||
            attempt + 1 >= max_attempts || (!response && response.error() == httplib::Error::Read)) {
            if (hard_quota && on_progress)
                on_progress("Provider quota is exhausted; this request will not be retried");
            return response;
        }
        // A full idle read timeout already waited 90 seconds. Do not silently repeat it.
        const auto delay = retry_delay(response, attempt);
        if (on_progress) {
            const auto retry_number = attempt + 2;
            const auto delay_ms = delay.count();
            const auto delay_text = delay_ms % 1000 == 0
                ? std::to_string(delay_ms / 1000) + "s"
                : std::to_string(delay_ms) + "ms";
            const std::string reason = response && response->status == 429
                ? "Rate limited by provider" : "Provider temporarily unavailable";
            on_progress(reason + "; retrying in " + delay_text + " (attempt " +
                        std::to_string(retry_number) + "/" + std::to_string(max_attempts) + ")");
        }
        const auto deadline = std::chrono::steady_clock::now() + delay;
        while (std::chrono::steady_clock::now() < deadline) {
            if (cancel_requested && cancel_requested->load())
                return response;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
}

/**
 * @brief Performs a POST request with chunked SSE response decoding and cancellation support.
 * @param client httplib client instance.
 * @param path Request path.
 * @param headers HTTP request headers.
 * @param body Request body payload.
 * @param on_event Callback receiving decoded SSE events.
 * @param error_body Output string populated with server error body if status is not 2xx.
 * @param received_event Output flag set to true once at least one event is parsed.
 * @param cancel_requested Optional cancellation token, also passed to httplib as
 *        Request::interrupt. Once set, the request ends with
 *        httplib::Error::Canceled. It must outlive the call and is never reset.
 * @return httplib::Result indicating outcome.
 */
httplib::Result stream_post(httplib::Client& client, const std::string& path,
                            const httplib::Headers& headers, const std::string& body,
                            const EventCallback& on_event,
                            std::string& error_body, bool& received_event,
                            const std::atomic_bool* cancel_requested = nullptr);

/**
 * @brief stream_post with explicit memory bounds.
 *
 * Same as the overload above (which uses default StreamLimits), plus:
 * - a non-2xx body is truncated to @c limits.max_error_body_bytes;
 * - an incomplete SSE event larger than @c limits.max_sse_event_bytes, or a JSON
 *   success body larger than @c limits.max_json_body_bytes, aborts the request.
 *   The result then fails with httplib::Error::Canceled (never retried) and
 *   @p limit_error, if given, receives a human-readable explanation.
 * @param limits Memory bounds for this request.
 * @param limit_error Optional output; set only when a limit aborted the request.
 */
httplib::Result stream_post(httplib::Client& client, const std::string& path,
                            const httplib::Headers& headers, const std::string& body,
                            const EventCallback& on_event,
                            std::string& error_body, bool& received_event,
                            const std::atomic_bool* cancel_requested,
                            const StreamLimits& limits, std::string* limit_error);

/**
 * @brief Performs a GET request whose response body is read with a size bound.
 *
 * The body is delivered in @p body (the returned response's own body stays
 * empty). A 2xx body larger than @p max_body_bytes aborts the request: the
 * result fails with httplib::Error::Canceled (never retried) and
 * @p limit_error, if given, explains why. A non-2xx body is truncated to
 * @p max_error_body_bytes and the status is still reported.
 * @param body Output; cleared first, so it is safe to call again on retry.
 * @param cancel_requested Optional cancellation token, passed to httplib as
 *        Request::interrupt; it must outlive the call.
 */
httplib::Result get_bounded(httplib::Client& client, const std::string& path,
                            const httplib::Headers& headers, std::string& body,
                            std::size_t max_body_bytes, std::size_t max_error_body_bytes,
                            std::string* limit_error,
                            const std::atomic_bool* cancel_requested = nullptr);

} // namespace arn::core::net
