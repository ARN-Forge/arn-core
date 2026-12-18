#include "arn/core/provider/deepseek_provider.hpp"
#include "arn/core/net/http_client.hpp"
#include "arn/core/net/model_parser.hpp"
#include "arn/core/net/sse_decoder.hpp"
#include "provider_utils.hpp"

#include <httplib.h>

#include <algorithm>
#include <atomic>
#include <exception>
#include <ranges>
#include <utility>

namespace arn::core {

namespace {

constexpr std::string_view kName = "DeepSeek";

// "Network request failed: ..." with the provider recorded.
Error network_failure(httplib::Error error) {
    auto result = net::transport_error(error);
    result.provider = std::string(kName);
    return result;
}

} // namespace

DeepSeekProvider::DeepSeekProvider(std::string endpoint)
    : ChatModelProvider(detail::deepseek_default_generation),
      endpoint_(std::move(endpoint)),
      configuration_error_(detail::https_unavailable_error(endpoint_)) {
    // Without TLS support an https:// endpoint is refused on use, not here.
    if (!configuration_error_.empty())
        return;
    client_ = std::make_unique<httplib::Client>(endpoint_);
    client_->set_connection_timeout(10, 0);
    client_->set_read_timeout(90, 0);
    client_->set_keep_alive(true);
}

DeepSeekProvider::~DeepSeekProvider() = default;

DeepSeekProvider::DeepSeekProvider(DeepSeekProvider&&) noexcept = default;
DeepSeekProvider& DeepSeekProvider::operator=(DeepSeekProvider&&) noexcept = default;

std::string DeepSeekProvider::preferred_model(const std::vector<std::string>& models) const {
    for (const auto candidate : {"deepseek-chat", "deepseek-reasoner"}) {
        if (std::ranges::find(models, candidate) != models.end())
            return candidate;
    }
    return models.empty() ? std::string{} : models.front();
}

ApiResult DeepSeekProvider::list_models(const std::string& api_key,
                                        const std::atomic_bool* cancel_requested) {
    if (!client_)
        return detail::api_failure(detail::provider_failure(
            ErrorCode::invalid_configuration,
            configuration_error_.empty() ? "Client not initialized." : configuration_error_, kName));
    client_->set_connection_timeout(10, 0);
    client_->set_read_timeout(30, 0);
    std::string body;
    std::string limit_error;
    const auto response = net::execute_with_retry(
        [&] {
            return net::get_bounded(*client_, "/models", {{"Authorization", "Bearer " + api_key}},
                                    body, stream_limits_.max_model_list_bytes,
                                    stream_limits_.max_error_body_bytes, &limit_error,
                                    cancel_requested);
        },
        cancel_requested);
    if (cancel_requested && cancel_requested->load())
        return detail::api_failure(detail::canceled_error(kName));
    if (!limit_error.empty())
        return detail::api_failure(detail::provider_failure(
            ErrorCode::resource_exhausted, "DeepSeek model list rejected: " + limit_error + ".", kName));
    if (!response)
        return detail::api_failure(network_failure(response.error()));
    if (response->status < 200 || response->status >= 300)
        return detail::api_failure(detail::http_failure(response->status, body, kName, api_key,
                                                        net::retry_after(response)));
    try {
        auto models = net::parse_model_list(body, false);
        return {true, "DeepSeek key verified.", std::move(models)};
    } catch (const std::exception& exception) {
        return detail::api_failure(detail::provider_failure(
            ErrorCode::invalid_response, "Could not read the model list: " + std::string(exception.what()),
            kName, api_key));
    }
}

Result<ChatResponse> DeepSeekProvider::complete(const ChatRequest& request,
                                                const GenerationSettings& generation,
                                                const StreamCallbacks& callbacks,
                                                const std::atomic_bool* cancel_requested) {
    if (!client_)
        return fail(detail::provider_failure(
            ErrorCode::invalid_configuration,
            configuration_error_.empty() ? "Client not initialized." : configuration_error_, kName));

    client_->set_read_timeout(90, 0);

    // Serialize once per logical request: every retry sends these exact bytes.
    const std::string body =
        detail::build_deepseek_payload(std::string(request.model),
                                       detail::openai_messages(request.system_instruction, request.messages,
                                                               /*system_role_supported=*/true),
                                       request.tools, generation)
            .dump();
    const std::string api_key(request.api_key);

    std::string text;
    nlohmann::json calls = nlohmann::json::array();
    std::string error_body;
    bool received_event = false;
    std::string limit_error;
    detail::ResponseMeta meta;

    const auto response = net::execute_stream_with_retry(
        [&] {
            return net::stream_post(
                *client_, "/chat/completions", {{"Authorization", "Bearer " + api_key}}, body,
                [&](std::string_view event) {
                    detail::parse_deepseek_stream_chunk(event, text, calls, callbacks.on_text, &meta);
                },
                error_body, received_event, cancel_requested, stream_limits_, &limit_error);
        },
        received_event, error_body, cancel_requested, callbacks.on_progress);

    if (cancel_requested && cancel_requested->load(std::memory_order_relaxed))
        return fail(detail::canceled_error(kName));
    if (!limit_error.empty())
        return fail(detail::provider_failure(
            ErrorCode::resource_exhausted, "DeepSeek response rejected: " + limit_error + ".", kName));
    if (!response)
        return fail(network_failure(response.error()));
    // Server error bodies may echo the key; http_failure() redacts it.
    if (response->status < 200 || response->status >= 300)
        return fail(detail::http_failure(response->status, error_body, kName, api_key,
                                         net::retry_after(response)));

    try {
        ChatResponse result;
        result.message = ChatMessage::assistant_message(std::move(text), detail::tool_calls_from_openai(calls));
        result.usage = meta.usage;
        result.finish_reason = meta.finish_reason;
        return result;
    } catch (const std::exception& exception) {
        return fail(detail::provider_failure(
            ErrorCode::invalid_response, "Could not read the API response: " + std::string(exception.what()),
            kName, api_key));
    }
}

void DeepSeekProvider::cancel_active_request() {
    if (client_)
        client_->stop();
}

} // namespace arn::core
