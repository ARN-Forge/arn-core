// Regression tests for model-generated tool-call arguments (ARN Core 2.0 Stage 0).
//
// Invalid JSON or non-object arguments must produce a structured error for the
// model and must never reach ITool::execute. Valid and empty arguments keep
// their previous behavior.

#include "arn/core/agent/agent_session.hpp"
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

// ---- detail parsing ---------------------------------------------------------

void test_parse_tool_arguments() {
    auto valid = detail::parse_tool_arguments(R"({"path":"a.txt","n":2})");
    check(valid.error.empty() && valid.value == json{{"path", "a.txt"}, {"n", 2}}, "valid object");

    for (const char* empty : {"", "   ", "\n\t"}) {
        auto result = detail::parse_tool_arguments(empty);
        check(result.error.empty() && result.value == json::object(),
              "empty arguments mean no arguments");
    }

    for (const char* malformed : {R"({"path": "a.txt")", "{path: 1}", "not json", "{\"a\":1}}"}) {
        auto result = detail::parse_tool_arguments(malformed);
        check(!result.error.empty(), std::string("malformed must fail: ") + malformed);
        check(result.error.find("not valid JSON") != std::string::npos, "malformed message");
    }

    const std::pair<const char*, const char*> wrong_types[] = {
        {"[1,2]", "array"}, {"42", "number"}, {"\"text\"", "string"}, {"null", "null"},
        {"true", "boolean"}};
    for (const auto& [text, type] : wrong_types) {
        auto result = detail::parse_tool_arguments(text);
        check(!result.error.empty(), std::string("wrong type must fail: ") + text);
        check(result.error.find(type) != std::string::npos,
              std::string("wrong type names the type: ") + result.error);
    }
}

void test_gemini_tool_arguments() {
    check(detail::gemini_tool_arguments({{"name", "f"}}).error.empty(), "gemini: missing args ok");
    check(detail::gemini_tool_arguments({{"name", "f"}}).value == json::object(),
          "gemini: missing args is {}");
    check(detail::gemini_tool_arguments({{"name", "f"}, {"args", nullptr}}).error.empty(),
          "gemini: null args ok");
    auto object = detail::gemini_tool_arguments({{"name", "f"}, {"args", {{"x", 1}}}});
    check(object.error.empty() && object.value == json{{"x", 1}}, "gemini: object args");
    check(!detail::gemini_tool_arguments({{"name", "f"}, {"args", "x=1"}}).error.empty(),
          "gemini: string args rejected");
    check(!detail::gemini_tool_arguments({{"name", "f"}, {"args", {1, 2}}}).error.empty(),
          "gemini: array args rejected");
}

// ---- AgentSession with a scripted provider ----------------------------------

class CountingTool final : public core::ITool {
public:
    const core::ToolDefinition& definition() const noexcept override {
        static const core::ToolDefinition def{"record", "Records its arguments",
                                              {{"type", "object"}}};
        return def;
    }
    core::ToolResult execute(const json& arguments, const core::ToolContext&) override {
        std::lock_guard lock(mutex);
        calls.push_back(arguments);
        return core::ToolResult::success({{"ok", true}});
    }
    std::mutex mutex;
    std::vector<json> calls;
};

class ScriptedProvider final : public core::IModelProvider {
public:
    explicit ScriptedProvider(std::vector<core::ToolCall> first) : first_(std::move(first)) {}
    core::ProviderType type() const noexcept override { return core::ProviderType::custom; }
    std::string_view name() const noexcept override { return "Scripted"; }
    std::string preferred_model(const std::vector<std::string>&) const override { return "m"; }
    core::ApiResult list_models(const std::string&, const std::atomic_bool*) override {
        return {true, "ok", {"m"}};
    }
    core::ModelTurn start_turn(const std::string&, const std::string&, const std::string&,
                               const std::string&, const core::ToolRegistry&,
                               const core::StreamCallbacks&, const std::atomic_bool*) override {
        return {.ok = true, .tool_calls = first_};
    }
    core::ModelTurn continue_turn(const std::string&, const std::string&, const std::string&,
                                  const std::vector<core::ToolResponse>& responses,
                                  const core::ToolRegistry&, const core::StreamCallbacks&,
                                  const std::atomic_bool*) override {
        received = responses;
        return {.ok = true, .text = "done"};
    }
    void trim_history(std::size_t) override {}
    void cancel_active_request() override {}
    void reset_session() override {}
    std::size_t session_entries() const noexcept override { return 0; }

    std::vector<core::ToolResponse> received;

private:
    std::vector<core::ToolCall> first_;
};

bool is_invalid_arguments_response(const core::ToolResponse& response) {
    return response.result.is_object() &&
           response.result.value("error_code", "") == "invalid_tool_arguments" &&
           response.result.value("error", "").find("not executed") != std::string::npos;
}

struct SessionRun {
    std::shared_ptr<CountingTool> tool = std::make_shared<CountingTool>();
    std::vector<core::ToolResponse> responses;
    core::ApiResult result;
};

SessionRun run_session(std::vector<core::ToolCall> calls) {
    SessionRun run;
    ScriptedProvider provider(std::move(calls));
    auto tools = std::make_shared<core::ToolRegistry>();
    tools->register_tool(run.tool);
    core::AgentSession session;
    session.set_tools(tools);
    session.set_provider(&provider, "key");
    session.select_model("m");
    run.result = session.prompt("go");
    run.responses = provider.received;
    return run;
}

void test_session_rejects_invalid_calls() {
    {
        auto run = run_session({core::ToolCall{.id = "1", .name = "record",
                                               .arguments = json::object(),
                                               .argument_error = "arguments are not valid JSON"}});
        check(run.result.ok, "session: prompt completes after an invalid call");
        check(run.tool->calls.empty(), "session: argument_error call is not executed");
        check(run.responses.size() == 1 && run.responses[0].call_id == "1" &&
                  is_invalid_arguments_response(run.responses[0]),
              "session: structured invalid_tool_arguments response");
    }
    {
        auto run = run_session({core::ToolCall{.id = "2", .name = "record",
                                               .arguments = json::array({1, 2})}});
        check(run.tool->calls.empty(), "session: non-object arguments are not executed");
        check(run.responses.size() == 1 && is_invalid_arguments_response(run.responses[0]),
              "session: non-object arguments produce a structured error");
    }
    {
        auto run = run_session({core::ToolCall{.id = "3", .name = "record",
                                               .arguments = json{{"k", "v"}}}});
        check(run.tool->calls.size() == 1 && run.tool->calls[0] == json{{"k", "v"}},
              "session: valid arguments are executed unchanged");
        check(run.responses.size() == 1 && run.responses[0].result == json{{"ok", true}},
              "session: valid call result is returned");
    }
    {
        // Legacy custom providers may pass null for zero-argument calls.
        auto run = run_session({core::ToolCall{.id = "4", .name = "record"}});
        check(run.tool->calls.size() == 1 && run.tool->calls[0].is_null(),
              "session: null arguments keep the previous behavior");
    }
    {
        auto run = run_session(
            {core::ToolCall{.id = "a", .name = "record", .arguments = json::object(),
                            .argument_error = "bad"},
             core::ToolCall{.id = "b", .name = "record", .arguments = json{{"ok", 1}}}});
        check(run.tool->calls.size() == 1 && run.tool->calls[0] == json{{"ok", 1}},
              "session: only the valid call of a mixed batch executes");
        check(run.responses.size() == 2 && run.responses[0].call_id == "a" &&
                  is_invalid_arguments_response(run.responses[0]) &&
                  run.responses[1].call_id == "b",
              "session: every call id still gets a response, in order");
    }
}

// ---- End-to-end through real providers and a loopback server ----------------

class ToolCallServer {
public:
    enum class Wire { openai, gemini };
    // `arguments` is placed verbatim in the first response (OpenAI: the
    // function.arguments value; Gemini: the functionCall.args value).
    ToolCallServer(Wire wire, json arguments, bool include_arguments = true)
        : wire_(wire), arguments_(std::move(arguments)), include_(include_arguments) {
        const auto handler = [this](const httplib::Request& req, httplib::Response& res) {
            std::lock_guard lock(mutex);
            bodies.push_back(json::parse(req.body));
            json chunk;
            if (wire_ == Wire::openai) {
                json delta;
                if (bodies.size() == 1) {
                    json function = {{"name", "record"}};
                    if (include_)
                        function["arguments"] = arguments_;
                    json call = {{"index", 0}, {"id", "call_1"}, {"type", "function"}};
                    call["function"] = function;
                    delta["tool_calls"] = json::array({call});
                } else {
                    delta["content"] = "done";
                }
                json choice;
                choice["delta"] = delta;
                chunk["choices"] = json::array({choice});
                res.set_content("data: " + chunk.dump() + "\n\ndata: [DONE]\n\n",
                                "text/event-stream");
            } else {
                json part = bodies.size() == 1
                    ? json{{"functionCall", {{"name", "record"}, {"args", arguments_}}}}
                    : json{{"text", "done"}};
                chunk = {{"candidates", {{{"content", {{"role", "model"}, {"parts", {part}}}}}}}};
                res.set_content("data: " + chunk.dump() + "\n\n", "text/event-stream");
            }
        };
        server_.Post("/v1/chat/completions", handler);
        server_.Post("/chat/completions", handler);
        server_.Post(R"(/v1beta/models/.*)", handler);
        port_ = server_.bind_to_any_port("127.0.0.1");
        check(port_ > 0, "server bind");
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        server_.wait_until_ready();
    }
    ~ToolCallServer() {
        server_.stop();
        thread_.join();
    }
    std::string endpoint() const { return "http://127.0.0.1:" + std::to_string(port_); }

    std::mutex mutex;
    std::vector<json> bodies;

private:
    Wire wire_;
    json arguments_;
    bool include_;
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

std::shared_ptr<CountingTool> prompt_once(core::IModelProvider& provider) {
    auto tool = std::make_shared<CountingTool>();
    auto tools = std::make_shared<core::ToolRegistry>();
    tools->register_tool(tool);
    core::AgentSession session;
    session.set_tools(tools);
    session.set_provider(&provider, "key");
    session.select_model("m");
    const auto result = session.prompt("go");
    check(result.ok, "provider prompt failed: " + result.message);
    return tool;
}

// The tool result the server received in the second (follow-up) request.
json openai_tool_message(ToolCallServer& server) {
    std::lock_guard lock(server.mutex);
    check(server.bodies.size() == 2, "expected two requests");
    for (const auto& message : server.bodies[1].at("messages"))
        if (message.value("role", "") == "tool")
            return message;
    throw std::runtime_error("no tool message in follow-up request");
}

void test_openai_compatible_end_to_end() {
    {
        ToolCallServer server(ToolCallServer::Wire::openai, R"({"path": "a.txt")");
        TestOpenAiProvider provider(server.endpoint());
        auto tool = prompt_once(provider);
        check(tool->calls.empty(), "openai: malformed JSON is not executed");
        const auto message = openai_tool_message(server);
        check(message.value("content", "").find("invalid_tool_arguments") != std::string::npos,
              "openai: model receives invalid_tool_arguments");
        std::lock_guard lock(server.mutex);
        const auto& assistant = server.bodies[1]["messages"][1];
        check(assistant["tool_calls"][0]["function"]["arguments"] == R"({"path": "a.txt")",
              "openai: the raw malformed arguments stay in history");
    }
    {
        ToolCallServer server(ToolCallServer::Wire::openai, "[1, 2]");
        TestOpenAiProvider provider(server.endpoint());
        auto tool = prompt_once(provider);
        check(tool->calls.empty(), "openai: wrong JSON type is not executed");
        check(openai_tool_message(server).value("content", "").find("array") != std::string::npos,
              "openai: error names the wrong type");
    }
    {
        ToolCallServer server(ToolCallServer::Wire::openai, nullptr, false);
        TestOpenAiProvider provider(server.endpoint());
        auto tool = prompt_once(provider);
        check(tool->calls.size() == 1 && tool->calls[0] == json::object(),
              "openai: missing arguments mean an empty argument object");
    }
    {
        ToolCallServer server(ToolCallServer::Wire::openai, R"({"path": "a.txt"})");
        TestOpenAiProvider provider(server.endpoint());
        auto tool = prompt_once(provider);
        check(tool->calls.size() == 1 && tool->calls[0] == json{{"path", "a.txt"}},
              "openai: valid arguments are executed");
    }
}

void test_deepseek_end_to_end() {
    {
        ToolCallServer server(ToolCallServer::Wire::openai, "{oops");
        core::DeepSeekProvider provider(server.endpoint());
        auto tool = prompt_once(provider);
        check(tool->calls.empty(), "deepseek: malformed JSON is not executed");
        check(openai_tool_message(server).value("content", "").find("invalid_tool_arguments") !=
                  std::string::npos,
              "deepseek: model receives invalid_tool_arguments");
    }
    {
        ToolCallServer server(ToolCallServer::Wire::openai, R"({"n": 3})");
        core::DeepSeekProvider provider(server.endpoint());
        auto tool = prompt_once(provider);
        check(tool->calls.size() == 1 && tool->calls[0] == json{{"n", 3}},
              "deepseek: valid arguments are executed");
    }
}

void test_gemini_end_to_end() {
    {
        ToolCallServer server(ToolCallServer::Wire::gemini, "path=a.txt");
        core::GeminiProvider provider(server.endpoint());
        auto tool = prompt_once(provider);
        check(tool->calls.empty(), "gemini: string args are not executed");
        std::lock_guard lock(server.mutex);
        const auto& contents = server.bodies.at(1).at("contents");
        const auto& response = contents.back()["parts"][0]["functionResponse"]["response"];
        check(response.value("error_code", "") == "invalid_tool_arguments",
              "gemini: model receives invalid_tool_arguments");
    }
    {
        ToolCallServer server(ToolCallServer::Wire::gemini, json{{"path", "a.txt"}});
        core::GeminiProvider provider(server.endpoint());
        auto tool = prompt_once(provider);
        check(tool->calls.size() == 1 && tool->calls[0] == json{{"path", "a.txt"}},
              "gemini: valid args are executed");
    }
}

} // namespace

int main() {
    try {
        test_parse_tool_arguments();
        test_gemini_tool_arguments();
        test_session_rejects_invalid_calls();
        test_openai_compatible_end_to_end();
        test_deepseek_end_to_end();
        test_gemini_end_to_end();
        std::cout << "All tool argument tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "tool argument test failed: " << error.what() << '\n';
        return 1;
    }
}
