/**
 * @file stream_limits.hpp
 * @brief Memory bounds for streamed provider responses.
 *
 * Lightweight on purpose (no HTTP headers), so provider headers can expose the
 * limits without pulling in cpp-httplib.
 */

#pragma once

#include <cstddef>

namespace arn::core::net {

/// Default bound for one buffered, not yet terminated SSE event (8 MiB).
inline constexpr std::size_t default_max_sse_event_bytes = std::size_t{8} * 1024 * 1024;
/// Default bound for a non-streamed `application/json` success body (16 MiB).
inline constexpr std::size_t default_max_json_body_bytes = std::size_t{16} * 1024 * 1024;
/// Default bound for a non-2xx error body kept for diagnostics (64 KiB).
inline constexpr std::size_t default_max_error_body_bytes = std::size_t{64} * 1024;
/// Default bound for a model-list (catalog) response body (16 MiB).
inline constexpr std::size_t default_max_model_list_bytes = std::size_t{16} * 1024 * 1024;

/**
 * @brief Per-request memory bounds applied by net::stream_post.
 *
 * - An SSE event that grows past @c max_sse_event_bytes without its terminating
 *   blank line, or a JSON success body larger than @c max_json_body_bytes,
 *   aborts the request with a descriptive error; it is never retried.
 * - A non-2xx body is kept up to @c max_error_body_bytes; the rest is read and
 *   discarded so the HTTP status is still reported.
 *
 * Normal streaming is unaffected: complete events are delivered and released
 * as they arrive, so only a single incomplete event counts against the limit.
 *
 * @c max_model_list_bytes bounds the model-list request made by
 * `list_models()` (applied by net::get_bounded); exceeding it fails that call
 * with a descriptive error and is not retried.
 */
struct StreamLimits {
    std::size_t max_sse_event_bytes{default_max_sse_event_bytes};
    std::size_t max_json_body_bytes{default_max_json_body_bytes};
    std::size_t max_error_body_bytes{default_max_error_body_bytes};
    std::size_t max_model_list_bytes{default_max_model_list_bytes};
};

} // namespace arn::core::net
