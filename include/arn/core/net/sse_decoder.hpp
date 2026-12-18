/**
 * @file sse_decoder.hpp
 * @brief Incremental Server-Sent Events (SSE) stream decoder.
 */

#pragma once

#include "arn/core/net/stream_limits.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace arn::core::net {

/**
 * @brief Incremental stream decoder for Server-Sent Events (SSE) conforming to event-stream specifications.
 *
 * Buffers partial chunks across network reads, extracts `data:` lines delimited by double newlines,
 * normalizes CR/LF line endings, and invokes a user callback for each complete event payload.
 *
 * Memory is bounded: only the current incomplete event is buffered, and once it
 * exceeds max_pending_bytes() the decoder drops it, reports overflowed() and
 * ignores all further input.
 */
class SseDecoder {
public:
    SseDecoder() = default;

    /// @param max_pending_bytes Largest incomplete event that may be buffered.
    explicit SseDecoder(std::size_t max_pending_bytes) : max_pending_(max_pending_bytes) {}

    /**
     * @brief Feeds a chunk of incoming network bytes into the decoder.
     * @tparam EventFn Callable type accepting `std::string_view` or `const std::string&`.
     * @param bytes Raw byte slice received from the HTTP stream.
     * @param on_event Callback invoked for each completely assembled SSE data payload.
     * @return False once the buffered incomplete event exceeded the limit (the
     *         stream should be aborted); true otherwise.
     */
    template <typename EventFn>
    bool push(std::string_view bytes, EventFn&& on_event) {
        if (overflowed_)
            return false;
        // A "\n\n" may straddle the previous and the new chunk; everything
        // before that point was already searched.
        const std::size_t search_from = pending_.empty() ? 0 : pending_.size() - 1;
        // Accept both SSE line endings. JSON carriage returns are escaped, so
        // stripping transport-level '\r' here cannot alter event data.
        while (!bytes.empty()) {
            const auto cr = bytes.find('\r');
            pending_.append(bytes.substr(0, cr));
            if (cr == std::string_view::npos)
                break;
            bytes.remove_prefix(cr + 1);
        }

        std::size_t begin = 0;
        for (;;) {
            const auto end = pending_.find("\n\n", std::max(search_from, begin));
            if (end == std::string::npos)
                break;
            emit(std::string_view(pending_).substr(begin, end - begin), on_event);
            begin = end + 2;
        }
        // Erase consumed events once per chunk instead of once per event.
        if (begin > 0)
            pending_.erase(0, begin);

        if (pending_.size() > max_pending_) {
            overflowed_ = true;
            std::string().swap(pending_);
            return false;
        }
        return true;
    }

    /**
     * @brief Flushes any trailing buffered data at the end of the stream.
     *
     * Handles servers that omit the trailing empty line delimiter before closing the connection.
     * Does nothing after an overflow.
     * @tparam EventFn Callable type accepting `std::string_view` or `const std::string&`.
     * @param on_event Callback invoked for any remaining event payload.
     */
    template <typename EventFn>
    void finish(EventFn&& on_event) {
        if (pending_.empty() || overflowed_)
            return;

        // Some HTTP servers omit the final blank SSE line. Treat the tail as
        // one final event instead of silently dropping the model response.
        if (pending_.starts_with("data:")) {
            push("\n\n", std::forward<EventFn>(on_event));
            return;
        }
        std::string tail = std::move(pending_);
        pending_.clear();
        on_event(tail);
    }

    /// True once an incomplete event exceeded max_pending_bytes().
    [[nodiscard]] bool overflowed() const noexcept { return overflowed_; }

    /// Largest incomplete event that may be buffered.
    [[nodiscard]] std::size_t max_pending_bytes() const noexcept { return max_pending_; }

private:
    // Joins the event's `data:` lines with '\n' (other fields are ignored) and
    // delivers the payload if it is non-empty. A single data line, the common
    // case, is delivered as a view without copying.
    template <typename EventFn>
    static void emit(std::string_view event, EventFn& on_event) {
        std::string_view single;
        std::string joined;
        bool use_joined = false;
        std::size_t start = 0;
        while (start <= event.size()) {
            const auto line_end = event.find('\n', start);
            std::string_view line = event.substr(
                start, (line_end == std::string_view::npos ? event.size() : line_end) - start);
            if (line.starts_with("data:")) {
                line.remove_prefix(5);
                if (!line.empty() && line.front() == ' ')
                    line.remove_prefix(1);
                if (use_joined) {
                    joined.push_back('\n');
                    joined.append(line);
                } else if (single.empty()) {
                    single = line; // an empty payload so far adds no separator
                } else {
                    joined.assign(single);
                    joined.push_back('\n');
                    joined.append(line);
                    use_joined = true;
                }
            }
            if (line_end == std::string_view::npos)
                break;
            start = line_end + 1;
        }
        const std::string_view data = use_joined ? std::string_view(joined) : single;
        if (data.empty())
            return;
        if constexpr (std::is_invocable_v<EventFn&, std::string_view>)
            on_event(data);
        else
            on_event(std::string(data));
    }

    std::string pending_;
    std::size_t max_pending_{default_max_sse_event_bytes};
    bool overflowed_{false};
};

} // namespace arn::core::net
