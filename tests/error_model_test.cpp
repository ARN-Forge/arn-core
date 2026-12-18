// Stage 2: ErrorCode / Error / Result<T> and the HTTP retry classification.

#include "arn/core/error.hpp"
#include "arn/core/net/http_client.hpp"

#include <httplib.h>

#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

using namespace arn::core;

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

void test_stable_codes_and_names() {
    // The numeric values are part of the public API and must never change.
    const std::pair<ErrorCode, std::pair<int, std::string_view>> expected[] = {
        {ErrorCode::invalid_argument, {1, "invalid_argument"}},
        {ErrorCode::invalid_configuration, {2, "invalid_configuration"}},
        {ErrorCode::authentication, {3, "authentication"}},
        {ErrorCode::permission_denied, {4, "permission_denied"}},
        {ErrorCode::rate_limited, {5, "rate_limited"}},
        {ErrorCode::quota_exceeded, {6, "quota_exceeded"}},
        {ErrorCode::context_overflow, {7, "context_overflow"}},
        {ErrorCode::network, {8, "network"}},
        {ErrorCode::timeout, {9, "timeout"}},
        {ErrorCode::canceled, {10, "canceled"}},
        {ErrorCode::invalid_request, {11, "invalid_request"}},
        {ErrorCode::provider_error, {12, "provider_error"}},
        {ErrorCode::invalid_response, {13, "invalid_response"}},
        {ErrorCode::invalid_tool_arguments, {14, "invalid_tool_arguments"}},
        {ErrorCode::tool_execution, {15, "tool_execution"}},
        {ErrorCode::resource_exhausted, {16, "resource_exhausted"}},
        {ErrorCode::internal, {17, "internal"}},
        {ErrorCode::not_found, {18, "not_found"}},
        {ErrorCode::io_error, {19, "io_error"}},
        {ErrorCode::invalid_data, {20, "invalid_data"}},
        {ErrorCode::unknown_tool, {21, "unknown_tool"}},
        {ErrorCode::model_unavailable, {22, "model_unavailable"}},
    };
    for (const auto& [code, value] : expected) {
        check(static_cast<int>(code) == value.first, "stable numeric value for " + std::string(value.second));
        check(to_string(code) == value.second, "stable name for " + std::string(value.second));
    }
    check(to_string(static_cast<ErrorCode>(200)) == "unknown", "unknown code name");
}

void test_error_construction() {
    const auto error = make_error(ErrorCode::rate_limited, "slow down");
    check(error.code == ErrorCode::rate_limited && error.message == "slow down", "make_error fields");
    check(error.retryable && !error.http_status && !error.retry_after && error.provider.empty(),
          "make_error defaults");
    for (const auto code : {ErrorCode::rate_limited, ErrorCode::network, ErrorCode::timeout,
                            ErrorCode::provider_error})
        check(default_retryable(code), "retryable by default: " + std::string(to_string(code)));
    for (const auto code : {ErrorCode::canceled, ErrorCode::authentication, ErrorCode::invalid_argument,
                            ErrorCode::quota_exceeded, ErrorCode::context_overflow,
                            ErrorCode::invalid_request, ErrorCode::internal})
        check(!default_retryable(code), "not retryable by default: " + std::string(to_string(code)));

    Error with_status = make_error(ErrorCode::invalid_request, "bad");
    with_status.http_status = 404;
    with_status.provider = "Ollama";
    check(with_status.http_status == 404 && with_status.provider == "Ollama", "optional fields");
}

Result<int> parse_positive(int value) {
    if (value <= 0)
        return fail(ErrorCode::invalid_argument, "value must be positive");
    return value;
}

Result<void> require_positive(int value) {
    if (value <= 0)
        return fail(make_error(ErrorCode::invalid_argument, "value must be positive"));
    return {};
}

void test_result() {
    const auto ok = parse_positive(5);
    check(ok.has_value() && *ok == 5, "Result<int> success");
    const auto bad = parse_positive(-1);
    check(!bad && bad.error().code == ErrorCode::invalid_argument &&
              bad.error().message == "value must be positive",
          "Result<int> failure");
    check(parse_positive(-1).value_or(7) == 7, "value_or on failure");

    check(require_positive(1).has_value(), "Result<void> success");
    const auto void_bad = require_positive(0);
    check(!void_bad && void_bad.error().code == ErrorCode::invalid_argument, "Result<void> failure");
}

void test_http_classification() {
    struct Case {
        int status;
        std::string_view body;
        ErrorCode code;
        bool retryable;
    };
    const Case cases[] = {
        {401, "", ErrorCode::authentication, false},
        {402, "", ErrorCode::quota_exceeded, false},
        {403, "forbidden", ErrorCode::permission_denied, false},
        {403, R"({"error":{"code":"insufficient_quota"}})", ErrorCode::quota_exceeded, false},
        {408, "", ErrorCode::timeout, false},
        {413, "", ErrorCode::context_overflow, false},
        {429, "slow down", ErrorCode::rate_limited, true},
        {429, "You exceeded your current quota", ErrorCode::quota_exceeded, false},
        {429, "Quota exceeded for metric ... limit: 0", ErrorCode::quota_exceeded, false},
        {400, "bad parameter", ErrorCode::invalid_request, false},
        {400, "This model's maximum context length is 8192 tokens", ErrorCode::context_overflow, false},
        {400, "the request exceeds the available context size, try increasing it", ErrorCode::context_overflow, false},
        {404, "model \"x\" not found, try pulling it first", ErrorCode::invalid_request, false},
        {422, "", ErrorCode::invalid_request, false},
        {500, "", ErrorCode::provider_error, true},
        {502, "", ErrorCode::provider_error, true},
        {503, R"({"error":{"message":"Loading model"}})", ErrorCode::provider_error, true},
        {504, "", ErrorCode::provider_error, true},
        {501, "", ErrorCode::provider_error, false},
        {505, "", ErrorCode::provider_error, false},
    };
    for (const auto& c : cases) {
        const auto result = classify_http_status(c.status, c.body);
        check(result.code == c.code && result.retryable == c.retryable,
              "classify " + std::to_string(c.status) + " '" + std::string(c.body) + "' -> " +
                  std::string(to_string(result.code)));
    }
}

httplib::Result http_result(int status, std::string body = {}, std::string retry_after = {}) {
    httplib::Response response;
    response.status = status;
    response.body = std::move(body);
    if (!retry_after.empty())
        response.set_header("Retry-After", retry_after);
    return httplib::Result(std::make_unique<httplib::Response>(response), httplib::Error::Success);
}

httplib::Result transport_failure(httplib::Error error) {
    return httplib::Result(nullptr, error);
}

void test_transport_errors_and_retry_decision() {
    check(net::transport_error(httplib::Error::Canceled).code == ErrorCode::canceled &&
              !net::transport_error(httplib::Error::Canceled).retryable,
          "Canceled -> canceled, never retried");
    check(net::transport_error(httplib::Error::ConnectionTimeout).code == ErrorCode::timeout,
          "ConnectionTimeout -> timeout");
    for (const auto error : {httplib::Error::Connection, httplib::Error::Read, httplib::Error::Write,
                             httplib::Error::SSLConnection}) {
        const auto classified = net::transport_error(error);
        check(classified.code == ErrorCode::network && classified.retryable,
              "transport error -> retryable network: " + httplib::to_string(error));
        check(classified.message.starts_with("Network request failed: "), "transport message kept");
    }

    // should_retry() agrees with the classification (and with Stage 0 behavior).
    check(!net::should_retry(transport_failure(httplib::Error::Canceled)), "cancel never retried");
    check(net::should_retry(transport_failure(httplib::Error::Connection)), "connection failure retried");
    check(!net::should_retry(http_result(200)), "success not retried");
    check(net::should_retry(http_result(429, "slow down")), "rate limit retried");
    check(!net::should_retry(http_result(429, "insufficient_quota")), "quota not retried");
    check(!net::should_retry(http_result(401)), "authentication not retried");
    check(!net::should_retry(http_result(400, "maximum context length")), "context overflow not retried");
    check(!net::should_retry(http_result(400)), "invalid request not retried");
    for (const int status : {500, 502, 503, 504})
        check(net::should_retry(http_result(status)), "transient 5xx retried");
    check(net::is_hard_quota_response(http_result(429, "Quota exhausted")), "hard quota detected");
    check(!net::is_hard_quota_response(http_result(403, "Quota exhausted")), "hard quota only for 429");
}

void test_retry_after() {
    using std::chrono::milliseconds;
    check(net::retry_after(http_result(429, "", "0")) == milliseconds(0), "Retry-After 0");
    check(net::retry_after(http_result(429, "", "7")) == milliseconds(7000), "Retry-After 7");
    check(net::retry_after(http_result(429, "", "5.0")) == milliseconds(5000), "lenient like stoi");
    check(!net::retry_after(http_result(429, "", "soon")), "non-numeric ignored");
    check(!net::retry_after(http_result(429, "", "120")), "over 60 s ignored");
    check(!net::retry_after(http_result(429)), "missing header");
    check(net::retry_delay(http_result(503, "", "2"), 0) == milliseconds(2000), "retry_delay honors it");
}

} // namespace

int main() {
    try {
        test_stable_codes_and_names();
        test_error_construction();
        test_result();
        test_http_classification();
        test_transport_errors_and_retry_decision();
        test_retry_after();
        std::cout << "All error model tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "error model test failed: " << error.what() << '\n';
        return 1;
    }
}
