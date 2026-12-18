#include "arn/core/provider/openai_provider.hpp"
#include "arn/core/net/http_client.hpp"
#include "arn/core/net/sse_decoder.hpp"
#include "provider_utils.hpp"

#include <httplib.h>

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <charconv>
#include <optional>
#include <ranges>
#include <utility>

namespace arn::core {

namespace {

bool invalid_model_message(std::string_view message) {
    const auto lower = detail::lower_ascii(std::string(message));
    message = lower;
    const auto trim = [&] {
        const auto start = message.find_first_not_of(" \t\r\n");
        message = start == std::string_view::npos ? std::string_view{} : message.substr(start);
    };
    trim();
    // OmniRoute prefixes its upstream error message with the HTTP status.
    if (message.starts_with("[400]")) {
        message.remove_prefix(5);
        trim();
        if (message.starts_with(':')) message.remove_prefix(1);
        trim();
    }
    constexpr std::string_view marker = "invalid model";
    if (!message.starts_with(marker)) return false;
    message.remove_prefix(marker.size());
    trim();
    // Do not misclassify "Invalid model parameters/configuration" as lack of access.
    return message.empty() || message.front() == '.' || message.front() == ':' ||
           message.front() == '!' || message.front() == ';';
}

bool invalid_model_response(std::string_view body) {
    const auto parsed = nlohmann::json::parse(body, nullptr, false);
    if (parsed.is_discarded()) return invalid_model_message(body);
    if (!parsed.is_object()) return false;
    const auto error_it = parsed.find("error");
    const auto& error = error_it == parsed.end() ? parsed : *error_it;
    if (error.is_string()) return invalid_model_message(error.get_ref<const std::string&>());
    if (!error.is_object()) return false;
    const auto invalid_code = [](const nlohmann::json& object, const char* field) {
        const auto value = object.find(field);
        if (value == object.end() || !value->is_string()) return false;
        const auto code = detail::lower_ascii(value->get<std::string>());
        return code == "invalid_model" || code == "invalid_model_id";
    };
    if (invalid_code(error, "code") || invalid_code(error, "reason")) return true;
    const auto details = error.find("upstream_details");
    if (details != error.end() && details->is_object() && invalid_code(*details, "reason")) return true;
    const auto message = error.find("message");
    return message != error.end() && message->is_string() &&
           invalid_model_message(message->get_ref<const std::string&>());
}

// A key is required unless the configuration explicitly allows credential-free
// operation. The check runs before any request, so a missing key is never
// "fixed" by silently sending an unauthenticated request to a cloud endpoint.
std::optional<Error> missing_key_error(const OpenAiProviderConfig& config,
                                       const std::string& api_key) {
    if (api_key.empty() && config.api_key_required)
        return detail::provider_failure(ErrorCode::authentication,
                                        config.provider_name + " requires an API key; none is set.",
                                        config.provider_name);
    return std::nullopt;
}

// Authorization only when a key is set, plus the configured custom headers.
httplib::Headers request_headers(const OpenAiProviderConfig& config, const std::string& api_key) {
    httplib::Headers headers;
    if (!api_key.empty())
        headers.emplace("Authorization", "Bearer " + api_key);
    for (const auto& [header_name, header_value] : config.custom_headers) {
        if (!header_value.empty())
            headers.emplace(header_name, header_value);
    }
    return headers;
}

Error provider_http_error(int status, const std::string& body,
                          const std::string& provider_name, ProviderType provider_type,
                          std::string_view api_key,
                          std::optional<std::chrono::milliseconds> retry_after) {
    auto error = detail::http_failure(status, body, provider_name, api_key, retry_after);
    if (provider_type == ProviderType::omniroute && status == 400 && invalid_model_response(body)) {
        // Catalog discovery is not an entitlement check. Treat model IDs as opaque:
        // kiro/ and kr/ are independent namespaces, with no local routing/allowlist.
        error.message = "Model unavailable for the current OmniRoute account/session. "
                        "Use /models to select another model.\n" + error.message;
    }
    return error;
}

// "Network request failed: ..." with the provider recorded.
Error network_failure(httplib::Error error, const std::string& provider_name) {
    auto result = net::transport_error(error);
    result.provider = provider_name;
    return result;
}

} // namespace

std::pair<std::string, std::string> parse_base_url(std::string_view url,
                                                  std::string_view default_prefix) {
    while (!url.empty() && (url.front() == ' ' || url.front() == '\t' || url.front() == '\r' || url.front() == '\n')) {
        url.remove_prefix(1);
    }
    while (!url.empty() && (url.back() == ' ' || url.back() == '\t' || url.back() == '\r' || url.back() == '\n')) {
        url.remove_suffix(1);
    }
    const auto invalid = [] { throw std::invalid_argument("Invalid API endpoint: use an HTTP(S) URL with a host and optional port/path, without credentials, query or fragment."); };
    if (url.empty() || std::ranges::any_of(url, [](unsigned char c) { return c <= 32 || c == 127 || c == '\\'; }) ||
        url.find_first_of("@?#") != std::string_view::npos)
        invalid();

    std::string_view scheme;
    std::string_view rest = url;
    const auto scheme_end = url.find("://");
    if (scheme_end != std::string_view::npos) {
        scheme = url.substr(0, scheme_end + 3);
        rest = url.substr(scheme_end + 3);
    } else {
        scheme = "http://";
    }

    if (scheme != "http://" && scheme != "https://") invalid();
    const auto path_start = rest.find('/');
    const auto authority = rest.substr(0, path_start);
    if (authority.empty()) invalid();
    std::string_view host = authority, port;
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string_view::npos || close <= 1) invalid();
        host = authority.substr(1, close - 1);
        if (host.find(':') == std::string_view::npos ||
            host.find_first_not_of("0123456789abcdefABCDEF:.") != std::string_view::npos) invalid();
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') invalid();
            port = authority.substr(close + 2);
            if (port.empty()) invalid();
        }
    } else {
        const auto colon = authority.find(':');
        host = authority.substr(0, colon);
        if (host.empty() || host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_") != std::string_view::npos) invalid();
        if (colon != std::string_view::npos) {
            port = authority.substr(colon + 1);
            if (port.empty()) invalid();
        }
    }
    if (!port.empty()) {
        unsigned value = 0;
        const auto result = std::from_chars(port.data(), port.data() + port.size(), value);
        if (result.ec != std::errc{} || result.ptr != port.data() + port.size() || value == 0 || value > 65535) invalid();
    }
    if (!default_prefix.empty() && (!default_prefix.starts_with('/') ||
        default_prefix.find_first_of("@?#\\ \t\r\n") != std::string_view::npos)) invalid();
    std::string endpoint;
    std::string prefix;
    if (path_start == std::string_view::npos) {
        endpoint = std::string(scheme) + std::string(rest);
        prefix = std::string(default_prefix);
    } else {
        endpoint = std::string(scheme) + std::string(rest.substr(0, path_start));
        std::string_view path = rest.substr(path_start);
        while (path.ends_with('/') && path.size() > 1) {
            path.remove_suffix(1);
        }
        if (path.empty() || path == "/") {
            prefix = std::string(default_prefix);
        } else {
            prefix = std::string(path);
        }
    }
    return {endpoint, prefix};
}

OpenAiCompatibleProvider::OpenAiCompatibleProvider(OpenAiProviderConfig config)
    : config_(std::move(config)) {
    init_client();
}

OpenAiCompatibleProvider::~OpenAiCompatibleProvider() = default;

OpenAiCompatibleProvider::OpenAiCompatibleProvider(OpenAiCompatibleProvider&&) noexcept = default;
OpenAiCompatibleProvider& OpenAiCompatibleProvider::operator=(OpenAiCompatibleProvider&&) noexcept = default;

void OpenAiCompatibleProvider::init_client() {
    client_.reset();
    configuration_error_.clear();
    try {
        auto [endpoint, prefix] = parse_base_url(config_.endpoint, config_.api_path_prefix);
        config_.endpoint = std::move(endpoint);
        config_.api_path_prefix = std::move(prefix);
        if (auto tls_error = detail::https_unavailable_error(config_.endpoint); !tls_error.empty()) {
            configuration_error_ = std::move(tls_error);
            return;
        }
        client_ = std::make_unique<httplib::Client>(config_.endpoint);
        if (!client_->is_valid()) throw std::invalid_argument("Invalid API endpoint.");
        client_->set_connection_timeout(10, 0);
        client_->set_read_timeout(90, 0);
        client_->set_keep_alive(true);
    } catch (const std::exception&) {
        client_.reset();
        configuration_error_ = "Invalid API endpoint configuration. Use an HTTP(S) URL without credentials, query or fragment.";
    }
}

void OpenAiCompatibleProvider::set_provider_config(OpenAiProviderConfig config) {
    config_ = std::move(config);
    init_client();
}

void OpenAiCompatibleProvider::set_base_url(std::string_view url) {
    config_.endpoint = url;
    config_.api_path_prefix = "/v1";
    init_client();
}

std::string OpenAiCompatibleProvider::base_url() const {
    if (!configuration_error_.empty()) return {};
    return detail::join_api_path(config_.endpoint, config_.api_path_prefix);
}

ModelCapabilities OpenAiCompatibleProvider::model_capabilities(std::string_view model) const {
    const auto it = model_capabilities_.find(model);
    if (it != model_capabilities_.end())
        return it->second;
    return ModelCapabilities{};
}

ApiResult OpenAiCompatibleProvider::list_models(const std::string& api_key,
                                                const std::atomic_bool* cancel_requested) {
    const auto& provider = config_.provider_name;
    if (cancel_requested && cancel_requested->load())
        return detail::api_failure(detail::canceled_error(provider));
    if (!client_)
        return detail::api_failure(detail::provider_failure(
            ErrorCode::invalid_configuration,
            configuration_error_.empty() ? "Client not initialized." : configuration_error_, provider));
    client_->set_connection_timeout(10, 0);
    client_->set_read_timeout(30, 0);

    if (auto missing = missing_key_error(config_, api_key))
        return detail::api_failure(std::move(*missing));
    const auto headers = request_headers(config_, api_key);

    const std::string models_path = detail::join_api_path(config_.api_path_prefix, "/models");
    std::string body;
    std::string limit_error;
    const auto response = net::execute_with_retry(
        [&] {
            return net::get_bounded(*client_, models_path, headers, body,
                                    stream_limits_.max_model_list_bytes,
                                    stream_limits_.max_error_body_bytes, &limit_error,
                                    cancel_requested);
        },
        cancel_requested);
    if (cancel_requested && cancel_requested->load())
        return detail::api_failure(detail::canceled_error(provider));
    if (!limit_error.empty())
        return detail::api_failure(detail::provider_failure(
            ErrorCode::resource_exhausted, provider + " model list rejected: " + limit_error + ".",
            provider));
    if (!response)
        return detail::api_failure(network_failure(response.error(), provider));
    if (response->status < 200 || response->status >= 300) {
        return detail::api_failure(provider_http_error(response->status, body, provider, type(),
                                                       api_key, net::retry_after(response)));
    }
    try {
        auto entries = detail::parse_openrouter_model_catalog(body);
        std::vector<std::string> models;
        models.reserve(entries.size());
        model_capabilities_.clear();
        for (auto& entry : entries) {
            model_capabilities_.emplace(entry.id, entry.capabilities);
            models.push_back(std::move(entry.id));
        }
        return {true, config_.provider_name + " key verified.", std::move(models)};
    } catch (const std::exception& exception) {
        return detail::api_failure(detail::provider_failure(
            ErrorCode::invalid_response, "Could not read the model list: " + std::string(exception.what()),
            provider, api_key));
    }
}

Result<ChatResponse> OpenAiCompatibleProvider::complete(const ChatRequest& request,
                                                        const GenerationSettings& generation,
                                                        const StreamCallbacks& callbacks,
                                                        const std::atomic_bool* cancel_requested) {
    const auto& provider = config_.provider_name;
    if (!client_)
        return fail(detail::provider_failure(
            ErrorCode::invalid_configuration,
            configuration_error_.empty() ? "Client not initialized." : configuration_error_, provider));

    client_->set_read_timeout(90, 0);

    const std::string model(request.model);
    const auto caps = model_capabilities(model);
    // Serialize once per logical request: every retry sends these exact bytes.
    const std::string body =
        detail::build_openrouter_payload(model,
                                         detail::openai_messages(request.system_instruction, request.messages,
                                                                 caps.supports_system_instruction),
                                         request.tools, caps.supports_tools, generation, config_.stream)
            .dump();
    const std::string api_key(request.api_key);

    std::string text;
    nlohmann::json calls = nlohmann::json::array();
    std::string error_body;
    bool received_event = false;
    std::string stream_error;
    std::string limit_error;
    detail::ResponseMeta meta;

    auto headers = request_headers(config_, api_key);
    if (!config_.stream)
        headers.emplace("Accept", "application/json");

    const std::string chat_path = detail::join_api_path(config_.api_path_prefix, "/chat/completions");

    const auto response = net::execute_stream_with_retry(
        [&] {
            return net::stream_post(
                *client_, chat_path.c_str(), headers, body,
                [&](std::string_view event) {
                    detail::parse_openrouter_stream_chunk(event, text, calls, callbacks.on_text,
                                                          &stream_error, &meta);
                },
                error_body, received_event, cancel_requested, stream_limits_, &limit_error);
        },
        received_event, error_body, cancel_requested, callbacks.on_progress);

    if (cancel_requested && cancel_requested->load(std::memory_order_relaxed))
        return fail(detail::canceled_error(provider));
    if (!limit_error.empty())
        return fail(detail::provider_failure(
            ErrorCode::resource_exhausted, provider + " response rejected: " + limit_error + ".", provider));
    if (!response)
        return fail(network_failure(response.error(), provider));
    if (response->status < 200 || response->status >= 300)
        return fail(provider_http_error(response->status, error_body, provider, type(), api_key,
                                        net::retry_after(response)));

    if (!stream_error.empty()) {
        // Upstream errors sometimes echo credentials; provider_failure() redacts this
        // request's key. Reported mid-stream, so the cause is unknown: not retryable.
        auto error = detail::provider_failure(ErrorCode::provider_error,
                                              provider + " stream error: " + stream_error, provider, api_key);
        error.retryable = false;
        return fail(std::move(error));
    }

    try {
        auto tool_calls = detail::tool_calls_from_openai(calls);
        if (text.empty() && tool_calls.empty()) {
            return fail(detail::provider_failure(
                ErrorCode::invalid_response,
                provider + " returned no supported assistant text or tool calls. The upstream "
                           "response was empty or used an unsupported format.",
                provider));
        }
        ChatResponse result;
        result.message = ChatMessage::assistant_message(std::move(text), std::move(tool_calls));
        result.usage = meta.usage;
        result.finish_reason = meta.finish_reason;
        return result;
    } catch (const std::exception& exception) {
        return fail(detail::provider_failure(
            ErrorCode::invalid_response, "Could not read the API response: " + std::string(exception.what()),
            provider, api_key));
    }
}

void OpenAiCompatibleProvider::cancel_active_request() {
    if (client_)
        client_->stop();
}

} // namespace arn::core
