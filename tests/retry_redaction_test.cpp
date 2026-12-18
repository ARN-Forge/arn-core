// Stage 2: retry classification end to end, and credential redaction in every
// provider's error paths.

#include "arn/core/agent/agent_session.hpp"
#include "arn/core/provider/deepseek_provider.hpp"
#include "arn/core/provider/gemini_provider.hpp"
#include "arn/core/provider/local_provider.hpp"
#include "arn/core/provider/openrouter_provider.hpp"
#include "arn/core/tool/tool_registry.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

namespace core = arn::core;
using nlohmann::json;

const std::string kKey = "sk-test-SECRET-0123456789abcdef";

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

class Server {
public:
    using Handler = std::function<void(const httplib::Request&, httplib::Response&)>;
    explicit Server(Handler handler) {
        const auto wrapped = [this, handler](const httplib::Request& req, httplib::Response& res) {
            ++requests;
            handler(req, res);
        };
        server_.Get(R"(/.*)", wrapped);
        server_.Post(R"(/.*)", wrapped);
        port_ = server_.bind_to_any_port("127.0.0.1");
        check(port_ > 0, "server bind");
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        server_.wait_until_ready();
    }
    ~Server() {
        server_.stop();
        thread_.join();
    }
    std::string endpoint() const { return "http://127.0.0.1:" + std::to_string(port_); }
    std::atomic<int> requests{0};

private:
    httplib::Server server_;
    int port_{0};
    std::thread thread_;
};

Server::Handler reply(int status, std::string body, std::string retry_after = "0") {
    return [=](const httplib::Request&, httplib::Response& res) {
        res.status = status;
        if (!retry_after.empty())
            res.set_header("Retry-After", retry_after);
        res.set_content(body, "application/json");
    };
}

// ---- Retry classification through a real provider -------------------------------

struct Expectation {
    const char* name;
    int status;
    std::string body;
    core::ErrorCode code;
    bool retryable;
    int attempts; // requests the server should see
};

void test_retry_classification() {
    const Expectation cases[] = {
        {"rate limit", 429, R"({"error":{"message":"slow down"}})", core::ErrorCode::rate_limited, true, 3},
        {"quota", 429, R"({"error":{"code":"insufficient_quota","message":"You exceeded your current quota"}})",
         core::ErrorCode::quota_exceeded, false, 1},
        {"authentication", 401, R"({"error":{"message":"invalid api key"}})", core::ErrorCode::authentication, false, 1},
        {"permission", 403, R"({"error":{"message":"forbidden"}})", core::ErrorCode::permission_denied, false, 1},
        {"invalid request", 400, R"({"error":{"message":"unknown parameter"}})", core::ErrorCode::invalid_request, false, 1},
        {"model not found", 404, R"({"error":{"message":"model \"x\" not found, try pulling it first"}})",
         core::ErrorCode::invalid_request, false, 1},
        {"context overflow", 400, R"({"error":{"message":"This model's maximum context length is 4096 tokens"}})",
         core::ErrorCode::context_overflow, false, 1},
        {"provider error", 503, R"({"error":{"message":"Loading model"}})", core::ErrorCode::provider_error, true, 3},
    };
    for (const auto& c : cases) {
        Server server(reply(c.status, c.body));
        core::LocalInferenceProvider provider(core::ollama_config(server.endpoint()), "m");
        core::AgentSession session;
        session.set_provider(&provider, "");
        session.select_model("m");
        const auto result = session.send("hi");
        check(!result, std::string(c.name) + ": expected failure");
        const auto& error = result.error();
        check(error.code == c.code, std::string(c.name) + ": code " + std::string(core::to_string(error.code)));
        check(error.retryable == c.retryable, std::string(c.name) + ": retryable");
        check(error.http_status == c.status, std::string(c.name) + ": HTTP status kept");
        check(error.provider == "Ollama", std::string(c.name) + ": provider recorded");
        check(server.requests == c.attempts,
              std::string(c.name) + ": attempts " + std::to_string(server.requests.load()));
        // Old-style fields still describe the same failure.
        const auto old = session.prompt("again");
        check(!old.ok && old.error && old.error->code == c.code && old.message == old.error->message,
              std::string(c.name) + ": ApiResult carries the same Error");
    }
    // Retry-After is surfaced on the final error.
    Server limited_list(reply(429, R"({"error":{"message":"slow down"}})", "0"));
    core::LocalInferenceProvider list_provider(core::ollama_config(limited_list.endpoint()), "m");
    const auto listed = list_provider.list_models("");
    check(!listed.ok && listed.error && listed.error->code == core::ErrorCode::rate_limited &&
              listed.error->retry_after == std::chrono::milliseconds(0),
          "list_models: rate_limited with Retry-After");
}

void test_local_validation_errors() {
    core::LocalInferenceProvider provider(core::ollama_config("http://127.0.0.1:9"), "m");
    core::AgentSession session;
    auto no_provider = session.send("hi");
    check(!no_provider && no_provider.error().code == core::ErrorCode::invalid_configuration,
          "no provider -> invalid_configuration");
    core::OpenRouterProvider cloud("http://127.0.0.1:9", "/api/v1");
    session.set_provider(&cloud, "");
    session.select_model("m");
    auto no_key = session.send("hi");
    check(!no_key && no_key.error().code == core::ErrorCode::authentication && !no_key.error().retryable,
          "missing key -> authentication");
    const core::ToolRegistry tools;
    const auto turn = cloud.start_turn("", "m", "", "hi", tools);
    check(turn.error && turn.error->code == core::ErrorCode::authentication, "provider missing key");
}

// ---- Credential redaction -----------------------------------------------------------

void expect_redacted(const std::string& text, const std::string& name) {
    check(text.find(kKey) == std::string::npos, name + ": key leaked: " + text);
    check(text.find("sk-test-SECRET") == std::string::npos, name + ": partial key leaked: " + text);
}

// Echoes the request's credential back in the error body, as some gateways do.
Server::Handler echo_key(int status) {
    return [status](const httplib::Request& req, httplib::Response& res) {
        res.status = status;
        std::string credential = req.get_header_value("Authorization");
        if (credential.empty())
            credential = req.get_header_value("x-goog-api-key");
        res.set_content(json{{"error", {{"message", "invalid credential: " + credential}}}}.dump(),
                        "application/json");
    };
}

void test_redaction_all_providers() {
    const core::ToolRegistry tools;
    {
        Server server(echo_key(401));
        core::DeepSeekProvider deepseek(server.endpoint());
        const auto listed = deepseek.list_models(kKey);
        expect_redacted(listed.message, "deepseek list_models");
        check(listed.message.find("[redacted]") != std::string::npos, "deepseek: marker kept for diagnosis");
        const auto turn = deepseek.start_turn(kKey, "deepseek-chat", "", "hi", tools);
        expect_redacted(turn.error_message, "deepseek turn");
        check(turn.error && turn.error->code == core::ErrorCode::authentication, "deepseek: authentication");
        expect_redacted(turn.error->message, "deepseek Error");
    }
    {
        Server server(echo_key(403));
        core::GeminiProvider gemini(server.endpoint());
        expect_redacted(gemini.list_models(kKey).message, "gemini list_models");
        const auto turn = gemini.start_turn(kKey, "gemini-2.0-flash", "", "hi", tools);
        expect_redacted(turn.error_message, "gemini turn");
        check(turn.error && turn.error->code == core::ErrorCode::permission_denied, "gemini: permission_denied");
    }
    {
        Server server(echo_key(401));
        core::LocalInferenceProvider local(core::llama_cpp_config(server.endpoint()), "m");
        expect_redacted(local.list_models(kKey).message, "openai-compatible list_models");
        expect_redacted(local.start_turn(kKey, "m", "", "hi", tools).error_message, "openai-compatible turn");
    }
    {
        // Error reported inside an otherwise successful stream.
        Server server([](const httplib::Request& req, httplib::Response& res) {
            res.set_content("data: " + json{{"error", {{"message", "upstream rejected " +
                                                       req.get_header_value("Authorization")}}}}.dump() + "\n\n",
                            "text/event-stream");
        });
        core::LocalInferenceProvider local(core::ollama_config(server.endpoint()), "m");
        const auto turn = local.start_turn(kKey, "m", "", "hi", tools);
        check(turn.error && turn.error->code == core::ErrorCode::provider_error, "stream error classified");
        expect_redacted(turn.error_message, "stream error");
    }
    {
        // A malformed success body: the JSON parser's message quotes the input.
        Server server([](const httplib::Request&, httplib::Response& res) {
            res.set_content("{\"data\": [ " + kKey + " ]}", "application/json");
        });
        core::DeepSeekProvider deepseek(server.endpoint());
        const auto listed = deepseek.list_models(kKey);
        check(!listed.ok && listed.error && listed.error->code == core::ErrorCode::invalid_response,
              "malformed body -> invalid_response");
        expect_redacted(listed.message, "parser message");
    }
}

class ThrowingTool final : public core::ITool {
public:
    const core::ToolDefinition& definition() const noexcept override {
        static const core::ToolDefinition def{"leak", "Throws", {{"type", "object"}}};
        return def;
    }
    core::ToolResult execute(const json&, const core::ToolContext&) override {
        throw std::runtime_error("request failed with header Authorization: Bearer " + kKey);
    }
};

void test_nested_exceptions_redacted() {
    Server server([](const httplib::Request&, httplib::Response& res) {
        res.set_content("data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c\",\"type\":"
                        "\"function\",\"function\":{\"name\":\"leak\",\"arguments\":\"{}\"}}]}}]}\n\n"
                        "data: [DONE]\n\n",
                        "text/event-stream");
    });
    core::LocalInferenceProvider provider(core::llama_cpp_config(server.endpoint()), "m");
    auto tools = std::make_shared<core::ToolRegistry>();
    tools->register_tool(std::make_shared<ThrowingTool>());
    core::AgentSession session;
    session.set_tools(tools);
    session.set_provider(&provider, kKey);
    session.select_model("m");
    const auto tool_failure = session.send("go");
    check(!tool_failure && tool_failure.error().code == core::ErrorCode::tool_execution,
          "throwing tool -> tool_execution");
    expect_redacted(tool_failure.error().message, "tool exception");
    check(tool_failure.error().message.find("Tool 'leak' failed") != std::string::npos,
          "tool exception: diagnosis kept");

    // A throwing stream callback becomes internal, also redacted.
    Server text_server([](const httplib::Request&, httplib::Response& res) {
        res.set_content("data: {\"choices\":[{\"delta\":{\"content\":\"hi\"}}]}\n\n", "text/event-stream");
    });
    core::LocalInferenceProvider text_provider(core::llama_cpp_config(text_server.endpoint()), "m");
    core::AgentSession text_session;
    text_session.set_provider(&text_provider, kKey);
    text_session.select_model("m");
    const auto callback_failure = text_session.send("go", {.on_text = [](std::string_view) {
        throw std::runtime_error("callback saw " + kKey);
    }});
    check(!callback_failure && callback_failure.error().code == core::ErrorCode::internal,
          "throwing callback -> internal");
    expect_redacted(callback_failure.error().message, "callback exception");

    // The old prompt() API still lets the tool exception propagate.
    bool propagated = false;
    try {
        (void)session.prompt("go");
    } catch (const std::runtime_error&) {
        propagated = true;
    }
    check(propagated, "prompt(): exceptions still propagate (backward compatibility)");
}

} // namespace

int main() {
    try {
        test_retry_classification();
        test_local_validation_errors();
        test_redaction_all_providers();
        test_nested_exceptions_redacted();
        std::cout << "All retry classification and redaction tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "retry/redaction test failed: " << error.what() << '\n';
        return 1;
    }
}
