#include "arn/core/net/http_client.hpp"
#include "arn/core/net/sse_decoder.hpp"

#include <chrono>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <random>
#include <string>

namespace arn::core::net {

namespace {

// The body used for classification: the streamed error body when the caller
// collected one, otherwise the response's own body.
std::string_view classification_body(const httplib::Result& response, std::string_view error_body) {
    return error_body.empty() ? std::string_view(response->body) : error_body;
}

} // namespace

bool is_hard_quota_response(const httplib::Result& response, std::string_view error_body) {
    if (!response || response->status != 429)
        return false;
    return classify_http_status(429, classification_body(response, error_body)).code ==
           ErrorCode::quota_exceeded;
}

bool should_retry(const httplib::Result& response, std::string_view error_body) {
    if (!response)
        return transport_error(response.error()).retryable;
    const int status = response->status;
    if (status >= 200 && status < 300)
        return false;
    return classify_http_status(status, classification_body(response, error_body)).retryable;
}

Error transport_error(httplib::Error error) {
    // Message kept identical to the previous "Network request failed: ..." text.
    auto result = make_error(ErrorCode::network,
                             "Network request failed: " + httplib::to_string(error));
    switch (error) {
    case httplib::Error::Canceled:
        result.code = ErrorCode::canceled;
        result.retryable = false;
        break;
    case httplib::Error::ConnectionTimeout:
        result.code = ErrorCode::timeout;
        result.retryable = true;
        break;
    case httplib::Error::Success:
        result.code = ErrorCode::internal;
        result.retryable = false;
        break;
    default:
        // Connection refused or reset, DNS, TLS, read/write failures (a read
        // timeout is reported by httplib as Error::Read). Retried as before.
        result.retryable = true;
        break;
    }
    return result;
}

std::optional<std::chrono::milliseconds> retry_after(const httplib::Result& response) {
    if (!response || !response->has_header("Retry-After"))
        return std::nullopt;
    // Same leniency as the std::stoi parsing used before: leading whitespace is
    // skipped and anything after the leading integer is ignored ("5.0" -> 5).
    const auto value = response->get_header_value("Retry-After");
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string::npos)
        return std::nullopt;
    int seconds = 0;
    const auto [end, ec] = std::from_chars(value.data() + first, value.data() + value.size(), seconds);
    if (ec != std::errc{} || seconds < 0 || seconds > 60)
        return std::nullopt;
    return std::chrono::seconds(seconds);
}

std::chrono::milliseconds retry_delay(const httplib::Result& response, int attempt) {
    // A date-form Retry-After header is uncommon for these APIs; exponential
    // backoff is used when the header is missing or not plain seconds.
    if (const auto delay = retry_after(response))
        return *delay;

    const int base_ms = 500 * (1 << attempt);
    std::uniform_int_distribution<int> jitter(0, 250);
    static thread_local std::mt19937 generator(std::random_device{}());
    return std::chrono::milliseconds(base_ms + jitter(generator));
}

httplib::Result stream_post(httplib::Client& client, const std::string& path,
                            const httplib::Headers& headers, const std::string& body,
                            const EventCallback& on_event,
                            std::string& error_body, bool& received_event,
                            const std::atomic_bool* cancel_requested) {
    return stream_post(client, path, headers, body, on_event, error_body, received_event,
                       cancel_requested, StreamLimits{}, nullptr);
}

httplib::Result stream_post(httplib::Client& client, const std::string& path,
                            const httplib::Headers& headers, const std::string& body,
                            const EventCallback& on_event,
                            std::string& error_body, bool& received_event,
                            const std::atomic_bool* cancel_requested,
                            const StreamLimits& limits, std::string* limit_error) {
    error_body.clear();
    if (limit_error)
        limit_error->clear();
    httplib::Request request;
    request.method = "POST";
    request.path = path;
    request.headers = headers;
    // A caller asking for a non-streamed response sets its own Accept header.
    if (!request.has_header("Accept"))
        request.headers.emplace("Accept", "text/event-stream");
    request.headers.emplace("Content-Type", "application/json");
    request.body = body;

    int status = 0;
    SseDecoder decoder(limits.max_sse_event_bytes);
    bool json_response = false;
    std::string json_body;
    // Returning false from the receiver makes httplib end the request with
    // Error::Canceled, which should_retry() treats as terminal.
    const auto exceed = [&](std::string message) {
        if (limit_error)
            *limit_error = std::move(message);
        return false;
    };
    request.response_handler = [&](const httplib::Response& response) {
        status = response.status;
        std::string type = response.get_header_value("Content-Type");
        std::ranges::transform(type, type.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        type = type.substr(0, type.find(';'));
        json_response = type == "application/json" || type.ends_with("+json");
        return true;
    };
    // httplib checks the same flag while connecting and before every socket
    // wait, so a cancellation also ends a request that receives no data. The
    // flag is owned by the caller's operation and outlives this call.
    request.interrupt = cancel_requested;
    request.progress = [cancel_requested](std::uint64_t, std::uint64_t) {
        return !cancel_requested || !cancel_requested->load(std::memory_order_relaxed);
    };
    request.content_receiver = [&](const char* data, std::size_t size, std::uint64_t,
                                   std::uint64_t) {
        if (cancel_requested && cancel_requested->load(std::memory_order_relaxed))
            return false;
        if (status < 200 || status >= 300) {
            // Keep a bounded prefix for diagnostics and drain the rest, so the
            // HTTP status is still reported to the caller.
            if (error_body.size() < limits.max_error_body_bytes)
                error_body.append(data, std::min(size, limits.max_error_body_bytes - error_body.size()));
            return true;
        }
        if (json_response) {
            if (size > limits.max_json_body_bytes - std::min(json_body.size(), limits.max_json_body_bytes))
                return exceed("response body exceeded the " +
                              std::to_string(limits.max_json_body_bytes) + "-byte limit");
            json_body.append(data, size);
            return true;
        }
        const bool within_limit = decoder.push(std::string_view(data, size), [&](std::string_view event) {
            received_event = true;
            on_event(event);
        });
        if (!within_limit)
            return exceed("a streamed event exceeded the " +
                          std::to_string(limits.max_sse_event_bytes) +
                          "-byte limit without terminating");
        return true;
    };
    auto response = client.send(request);
    if (response && response->status >= 200 && response->status < 300) {
        if (json_response && !json_body.empty() &&
            (!cancel_requested || !cancel_requested->load(std::memory_order_relaxed))) {
            received_event = true;
            on_event(json_body);
        }
        decoder.finish([&](std::string_view event) {
            received_event = true;
            on_event(event);
        });
    }
    return response;
}

httplib::Result get_bounded(httplib::Client& client, const std::string& path,
                            const httplib::Headers& headers, std::string& body,
                            std::size_t max_body_bytes, std::size_t max_error_body_bytes,
                            std::string* limit_error,
                            const std::atomic_bool* cancel_requested) {
    body.clear();
    if (limit_error)
        limit_error->clear();
    httplib::Request request;
    request.method = "GET";
    request.path = path;
    request.headers = headers;

    int status = 0;
    request.response_handler = [&](const httplib::Response& response) {
        status = response.status;
        return true;
    };
    request.interrupt = cancel_requested;
    request.progress = [cancel_requested](std::uint64_t, std::uint64_t) {
        return !cancel_requested || !cancel_requested->load(std::memory_order_relaxed);
    };
    request.content_receiver = [&](const char* data, std::size_t size, std::uint64_t,
                                   std::uint64_t) {
        if (cancel_requested && cancel_requested->load(std::memory_order_relaxed))
            return false;
        if (status < 200 || status >= 300) {
            if (body.size() < max_error_body_bytes)
                body.append(data, std::min(size, max_error_body_bytes - body.size()));
            return true;
        }
        if (size > max_body_bytes - std::min(body.size(), max_body_bytes)) {
            if (limit_error)
                *limit_error = "response body exceeded the " + std::to_string(max_body_bytes) +
                               "-byte limit";
            std::string().swap(body);
            return false;
        }
        body.append(data, size);
        return true;
    };
    return client.send(request);
}

} // namespace arn::core::net
