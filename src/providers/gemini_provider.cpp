#include "arn/core/provider/gemini_provider.hpp"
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

constexpr std::string_view kName = "Gemini";

// "Network request failed: ..." with the provider recorded.
Error network_failure(httplib::Error error) {
    auto result = net::transport_error(error);
    result.provider = std::string(kName);
    return result;
}

} // namespace

GeminiProvider::GeminiProvider(std::string endpoint)
    : endpoint_(std::move(endpoint)),
      configuration_error_(detail::https_unavailable_error(endpoint_)) {
    // Without TLS support an https:// endpoint is refused on use, not here.
    if (!configuration_error_.empty())
        return;
    client_ = std::make_unique<httplib::Client>(endpoint_);
    client_->set_connection_timeout(10, 0);
    client_->set_read_timeout(90, 0);
    client_->set_keep_alive(true);
}

GeminiProvider::~GeminiProvider() = default;

GeminiProvider::GeminiProvider(GeminiProvider&&) noexcept = default;
GeminiProvider& GeminiProvider::operator=(GeminiProvider&&) noexcept = default;

std::string GeminiProvider::preferred_model(const std::vector<std::string>& models) const {
    for (const auto candidate :
         {"gemini-flash-latest", "gemini-3.5-flash-lite", "gemini-3.5-flash",
          "gemini-3.1-flash-lite", "gemini-3.1-flash", "gemini-2.5-flash"}) {
        if (std::ranges::find(models, candidate) != models.end())
            return candidate;
    }
    for (const auto& candidate : models) {
        const auto model = detail::lower_ascii(candidate);
        if (model.find("gemini") != std::string::npos &&
            model.find("flash") != std::string::npos &&
            model.find("image") == std::string::npos &&
            model.find("tts") == std::string::npos &&
            model.find("transcribe") == std::string::npos)
            return candidate;
    }
    return models.empty() ? std::string{} : models.front();
}

ApiResult GeminiProvider::list_models(const std::string& api_key,
                                      const std::atomic_bool* cancel_requested) {
    if (!client_)
        return detail::api_failure(detail::provider_failure(ErrorCode::invalid_configuration, configuration_error_.empty() ? "Client not initialized." : configuration_error_, kName));
    client_->set_connection_timeout(10, 0);
    client_->set_read_timeout(30, 0);
    std::string body;
    std::string limit_error;
    const auto response = net::execute_with_retry(
        [&] {
            return net::get_bounded(*client_, "/v1beta/models?pageSize=1000",
                                    {{"x-goog-api-key", api_key}}, body,
                                    stream_limits_.max_model_list_bytes,
                                    stream_limits_.max_error_body_bytes, &limit_error,
                                    cancel_requested);
        },
        cancel_requested);
    if (cancel_requested && cancel_requested->load())
        return detail::api_failure(detail::canceled_error(kName));
    if (!limit_error.empty())
        return detail::api_failure(detail::provider_failure(ErrorCode::resource_exhausted, "Gemini model list rejected: " + limit_error + ".", kName));
    if (!response)
        return detail::api_failure(network_failure(response.error()));
    if (response->status < 200 || response->status >= 300)
        return detail::api_failure(detail::http_failure(response->status, body, kName, api_key, net::retry_after(response)));
    try {
        auto models = net::parse_model_list(body, true);
        return {true, "Gemini key verified.", std::move(models)};
    } catch (const std::exception& exception) {
        return detail::api_failure(detail::provider_failure(ErrorCode::invalid_response, "Could not read the model list: " + std::string(exception.what()), kName, api_key));
    }
}

Result<ChatResponse> GeminiProvider::complete(const ChatRequest& request,
                                              const GenerationSettings& generation,
                                              const StreamCallbacks& callbacks,
                                              const std::atomic_bool* cancel_requested) {
    if (!client_)
        return fail(detail::provider_failure(
            ErrorCode::invalid_configuration,
            configuration_error_.empty() ? "Client not initialized." : configuration_error_, kName));

    client_->set_read_timeout(90, 0);

    // Serialize once per logical request: every retry sends these exact bytes.
    std::string system_instruction(request.system_instruction);
    auto contents = detail::gemini_contents(request.messages, system_instruction);
    const std::string body =
        detail::build_gemini_payload(system_instruction, std::move(contents), request.tools, generation).dump();
    const std::string api_key(request.api_key);
    const std::string path = "/v1beta/models/" + std::string(request.model) + ":streamGenerateContent?alt=sse";

    std::string text;
    nlohmann::json function_calls = nlohmann::json::array();
    nlohmann::json model_response_parts = nlohmann::json::array();
    std::string error_body;
    bool received_event = false;
    std::string limit_error;
    detail::ResponseMeta meta;

    const auto response = net::execute_stream_with_retry(
        [&] {
            return net::stream_post(
                *client_, path, {{"x-goog-api-key", api_key}}, body,
                [&](std::string_view event) {
                    detail::parse_gemini_stream_chunk(event, text, model_response_parts,
                                                      function_calls, callbacks.on_text, &meta);
                },
                error_body, received_event, cancel_requested, stream_limits_, &limit_error);
        },
        received_event, error_body, cancel_requested, callbacks.on_progress);

    if (cancel_requested && cancel_requested->load(std::memory_order_relaxed))
        return fail(detail::canceled_error(kName));
    if (!limit_error.empty())
        return fail(detail::provider_failure(
            ErrorCode::resource_exhausted, "Gemini response rejected: " + limit_error + ".", kName));
    if (!response)
        return fail(network_failure(response.error()));
    // Server error bodies may echo the key; http_failure() redacts it.
    if (response->status < 200 || response->status >= 300)
        return fail(detail::http_failure(response->status, error_body, kName, api_key,
                                         net::retry_after(response)));

    try {
        if (model_response_parts.empty())
            return fail(detail::provider_failure(ErrorCode::invalid_response,
                                                 "Gemini returned an empty streamed response.", kName));

        std::vector<ToolCall> calls;
        for (const auto& fc : function_calls) {
            auto arguments = detail::gemini_tool_arguments(fc);
            calls.push_back(ToolCall{.id = fc.value("id", ""),
                                     .name = fc.at("name").get<std::string>(),
                                     .arguments = std::move(arguments.value),
                                     .argument_error = std::move(arguments.error)});
        }

        ChatResponse result;
        result.message = ChatMessage::assistant_message(std::move(text), std::move(calls));
        // The raw parts are replayed in later requests (they may carry signatures).
        result.message.provider_data = ProviderData{std::string(kName), std::move(model_response_parts)};
        result.usage = meta.usage;
        result.finish_reason = meta.finish_reason;
        return result;
    } catch (const std::exception& exception) {
        return fail(detail::provider_failure(
            ErrorCode::invalid_response, "Could not read the API response: " + std::string(exception.what()),
            kName, api_key));
    }
}

void GeminiProvider::cancel_active_request() {
    if (client_)
        client_->stop();
}

} // namespace arn::core
