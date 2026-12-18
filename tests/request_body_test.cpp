// Regression tests for request-body serialization (ARN Core 2.0 Stage 0).
//
// Providers now serialize each request once and move (not copy) the history
// into the payload while doing so. These tests pin down that the bytes are
// unchanged, that the history survives (also when serialization throws) and
// that a retried request resends exactly the same body.

#include "arn/core/provider/deepseek_provider.hpp"
#include "arn/core/provider/gemini_provider.hpp"
#include "arn/core/provider/openai_provider.hpp"
#include "arn/core/tool/tool_registry.hpp"
#include "providers/provider_utils.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using nlohmann::json;
namespace core = arn::core;
namespace detail = arn::core::detail;

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

class EchoTool final : public core::ITool {
public:
    const core::ToolDefinition& definition() const noexcept override {
        static const core::ToolDefinition def{
            "echo", "Echo", {{"type", "object"}, {"properties", {{"x", {{"type", "string"}}}}},
                             {"additionalProperties", false}}};
        return def;
    }
    core::ToolResult execute(const json&, const core::ToolContext&) override {
        return core::ToolResult::success("ok");
    }
};

json sample_history() {
    return json::array({
        {{"role", "system"}, {"content", "S"}},
        {{"role", "user"}, {"content", "unicode: \xc3\xa9\xe2\x82\xac and \"quotes\"\n"}},
        {{"role", "assistant"}, {"content", nullptr},
         {"tool_calls", {{{"id", "c1"}, {"type", "function"},
                          {"function", {{"name", "echo"}, {"arguments", "{\"x\":\"1\"}"}}}}}}},
        {{"role", "tool"}, {"tool_call_id", "c1"}, {"content", "ok"}},
        {{"role", "assistant"}, {"content", "done"}},
    });
}

void test_bytes_match_previous_serialization() {
    core::ToolRegistry tools;
    tools.register_tool(std::make_shared<EchoTool>());
    const core::ToolRegistry no_tools;

    const std::vector<const core::ToolRegistry*> registries{&tools, &no_tools};
    for (const core::ToolRegistry* registry : registries) {
        for (bool supports_tools : {true, false}) {
            json history = sample_history();
            const auto expected =
                detail::build_openrouter_payload("m", history, *registry, supports_tools).dump();
            const auto actual = detail::dump_with_history(
                detail::build_openrouter_payload("m", json::array(), *registry, supports_tools),
                "messages", history);
            check(actual == expected, "openai-compatible: serialized bytes changed");
            check(history == sample_history(), "openai-compatible: history restored");
        }
        json history = sample_history();
        const auto expected = detail::build_deepseek_payload("m", history, *registry).dump();
        const auto actual = detail::dump_with_history(
            detail::build_deepseek_payload("m", json::array(), *registry), "messages", history);
        check(actual == expected, "deepseek: serialized bytes changed");
        check(history == sample_history(), "deepseek: history restored");

        for (const char* system : {"", "System text"}) {
            json contents = json::array({{{"role", "user"}, {"parts", {{{"text", "hi"}}}}}});
            const json original = contents;
            const auto expected_g = detail::build_gemini_payload(system, contents, *registry).dump();
            const auto actual_g = detail::dump_with_history(
                detail::build_gemini_payload(system, json::array(), *registry), "contents", contents);
            check(actual_g == expected_g, "gemini: serialized bytes changed");
            check(contents == original, "gemini: contents restored");
        }
    }
}

void test_history_restored_when_dump_throws() {
    json history = sample_history();
    history.push_back({{"role", "user"}, {"content", std::string("bad utf-8: \xff\xfe")}});
    const json original = history;
    bool threw = false;
    try {
        (void)detail::dump_with_history(json::object(), "messages", history);
    } catch (const json::type_error&) {
        threw = true;
    }
    check(threw, "invalid UTF-8 still makes dump() throw (behavior unchanged)");
    check(history == original, "history restored after dump() threw");
}

// ---- Retries resend identical bytes -------------------------------------------

class FlakyServer {
public:
    // Fails the first request of every pair with 503, then answers normally.
    explicit FlakyServer(bool gemini) : gemini_(gemini) {
        const auto handler = [this](const httplib::Request& req, httplib::Response& res) {
            std::lock_guard lock(mutex);
            bodies.push_back(req.body);
            if (bodies.size() % 2 == 1) {
                res.status = 503;
                res.set_header("Retry-After", "0");
                res.set_content(R"({"error":{"message":"busy"}})", "application/json");
                return;
            }
            const std::string chunk = gemini_
                ? R"({"candidates":[{"content":{"role":"model","parts":[{"text":"ok"}]}}]})"
                : R"({"choices":[{"delta":{"content":"ok"}}]})";
            res.set_content("data: " + chunk + "\n\n", "text/event-stream");
        };
        server_.Post("/v1/chat/completions", handler);
        server_.Post("/chat/completions", handler);
        server_.Post(R"(/v1beta/models/.*)", handler);
        port_ = server_.bind_to_any_port("127.0.0.1");
        check(port_ > 0, "server bind");
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        server_.wait_until_ready();
    }
    ~FlakyServer() {
        server_.stop();
        thread_.join();
    }
    std::string endpoint() const { return "http://127.0.0.1:" + std::to_string(port_); }
    std::mutex mutex;
    std::vector<std::string> bodies;

private:
    bool gemini_;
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

void run_retry_check(core::IModelProvider& provider, FlakyServer& server, const std::string& name) {
    core::ToolRegistry tools;
    tools.register_tool(std::make_shared<EchoTool>());
    for (int turn = 0; turn < 3; ++turn) {
        const auto result = provider.start_turn("key", "m", "System", "question " + std::to_string(turn),
                                                tools);
        check(result.ok && result.text == "ok", name + ": turn failed: " + result.error_message);
    }
    std::lock_guard lock(server.mutex);
    check(server.bodies.size() == 6, name + ": expected one retry per turn");
    for (std::size_t i = 0; i < server.bodies.size(); i += 2)
        check(server.bodies[i] == server.bodies[i + 1] && !server.bodies[i].empty(),
              name + ": retried body differs from the first attempt");
    check(provider.session_entries() >= 6, name + ": history kept after serialization");
}

void test_retry_resends_identical_body() {
    {
        FlakyServer server(false);
        TestOpenAiProvider provider(server.endpoint());
        run_retry_check(provider, server, "openai-compatible");
    }
    {
        FlakyServer server(false);
        core::DeepSeekProvider provider(server.endpoint());
        run_retry_check(provider, server, "deepseek");
    }
    {
        FlakyServer server(true);
        core::GeminiProvider provider(server.endpoint());
        run_retry_check(provider, server, "gemini");
    }
}

} // namespace

int main() {
    try {
        test_bytes_match_previous_serialization();
        test_history_restored_when_dump_throws();
        test_retry_resends_identical_body();
        std::cout << "All request body tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "request body test failed: " << error.what() << '\n';
        return 1;
    }
}
