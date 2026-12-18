// Regression tests for bounded model-list downloads (ARN Core 2.0 Stage 0).
//
// list_models() used to read the whole catalog response into memory without a
// bound. It now goes through net::get_bounded with
// StreamLimits::max_model_list_bytes.

#include "arn/core/net/http_client.hpp"
#include "arn/core/provider/deepseek_provider.hpp"
#include "arn/core/provider/gemini_provider.hpp"
#include "arn/core/provider/openai_provider.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

using nlohmann::json;
namespace core = arn::core;
namespace net = arn::core::net;

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

// A catalog with `count` models, each padded to make the body large.
std::string openai_catalog(int count, std::size_t padding) {
    json data = json::array();
    for (int i = 0; i < count; ++i)
        data.push_back({{"id", "model-" + std::to_string(i)},
                        {"description", std::string(padding, 'd')},
                        {"supported_parameters", {"tools"}}});
    return json{{"data", data}}.dump();
}

std::string gemini_catalog(int count, std::size_t padding) {
    json models = json::array();
    for (int i = 0; i < count; ++i)
        models.push_back({{"name", "models/gemini-" + std::to_string(i)},
                          {"description", std::string(padding, 'd')},
                          {"supportedGenerationMethods", {"generateContent"}}});
    return json{{"models", models}}.dump();
}

class CatalogServer {
public:
    CatalogServer(int status, std::string body) : status_(status), body_(std::move(body)) {
        const auto handler = [this](const httplib::Request&, httplib::Response& res) {
            ++requests;
            res.status = status_;
            res.set_content(body_, "application/json");
        };
        server_.Get("/v1/models", handler);
        server_.Get("/models", handler);
        server_.Get("/v1beta/models", handler);
        port_ = server_.bind_to_any_port("127.0.0.1");
        check(port_ > 0, "server bind");
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        server_.wait_until_ready();
    }
    ~CatalogServer() {
        server_.stop();
        thread_.join();
    }
    std::string endpoint() const { return "http://127.0.0.1:" + std::to_string(port_); }
    std::atomic<int> requests{0};

private:
    int status_;
    std::string body_;
    httplib::Server server_;
    int port_{0};
    std::thread thread_;
};

class TestOpenAiProvider final : public core::OpenAiCompatibleProvider {
public:
    explicit TestOpenAiProvider(std::string endpoint)
        : OpenAiCompatibleProvider({.endpoint = std::move(endpoint), .api_path_prefix = "/v1"}) {}
    core::ProviderType type() const noexcept override { return core::ProviderType::custom; }
    std::string_view name() const noexcept override { return "Test"; }
    std::string preferred_model(const std::vector<std::string>&) const override { return "m"; }
};

net::StreamLimits limit(std::size_t bytes) {
    net::StreamLimits limits;
    limits.max_model_list_bytes = bytes;
    return limits;
}

template <class Provider>
void check_provider(const std::string& name, const std::string& normal, const std::string& large) {
    {
        CatalogServer server(200, normal);
        Provider provider(server.endpoint());
        const auto result = provider.list_models("key");
        check(result.ok && result.models.size() == 3,
              name + ": normal catalog: " + result.message);
    }
    {
        // ~3 MiB is accepted by the 16 MiB default.
        CatalogServer server(200, large);
        Provider provider(server.endpoint());
        const auto result = provider.list_models("key");
        check(result.ok && !result.models.empty(), name + ": large catalog within the default");
    }
    {
        CatalogServer server(200, large);
        Provider provider(server.endpoint());
        provider.set_stream_limits(limit(1024 * 1024));
        const auto result = provider.list_models("key");
        check(!result.ok && !result.cancelled, name + ": oversized catalog rejected");
        check(result.message.find("model list rejected") != std::string::npos &&
                  result.message.find("exceeded the 1048576-byte limit") != std::string::npos,
              name + ": understandable error: " + result.message);
        check(result.models.empty(), name + ": no partial model list");
        check(server.requests.load() == 1, name + ": a limit failure is not retried");
    }
    {
        // Huge error bodies are truncated, and the HTTP status is still reported.
        CatalogServer server(401, R"({"error":{"message":"bad key"}})" + std::string(2 * 1024 * 1024, ' '));
        Provider provider(server.endpoint());
        const auto result = provider.list_models("key");
        check(!result.ok && result.message.find("HTTP 401") != std::string::npos,
              name + ": error status reported: " + result.message);
    }
}

void test_get_bounded_boundaries() {
    const std::string body(4096, 'x');
    CatalogServer server(200, body);
    httplib::Client client(server.endpoint());
    std::string out;
    std::string error;
    auto exact = net::get_bounded(client, "/models", {}, out, 4096, 64, &error);
    check(exact && exact->status == 200 && out == body && error.empty(),
          "get_bounded: body exactly at the limit is accepted");
    auto over = net::get_bounded(client, "/models", {}, out, 4095, 64, &error);
    check(!over && over.error() == httplib::Error::Canceled && !error.empty() && out.empty(),
          "get_bounded: one byte over the limit is rejected and the partial body released");
    check(!net::should_retry(over), "get_bounded: a limit failure is terminal");
}

} // namespace

int main() {
    try {
        test_get_bounded_boundaries();
        check_provider<TestOpenAiProvider>("openai-compatible", openai_catalog(3, 16),
                                           openai_catalog(3000, 1000));
        check_provider<core::DeepSeekProvider>("deepseek", openai_catalog(3, 16),
                                               openai_catalog(3000, 1000));
        check_provider<core::GeminiProvider>("gemini", gemini_catalog(3, 16),
                                             gemini_catalog(3000, 1000));
        std::cout << "All model list limit tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "model list limit test failed: " << error.what() << '\n';
        return 1;
    }
}
