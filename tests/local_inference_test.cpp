// Stage 1 tests: local inference through OpenAI-compatible endpoints.
//
// Everything runs against loopback mock servers that imitate Ollama's and
// llama.cpp's OpenAI-compatible APIs; no model or external service is needed.

#include "arn/core/agent/agent_runtime.hpp"
#include "arn/core/agent/agent_session.hpp"
#include "arn/core/provider/deepseek_provider.hpp"
#include "arn/core/provider/gemini_provider.hpp"
#include "arn/core/provider/local_provider.hpp"
#include "arn/core/provider/openrouter_provider.hpp"
#include "arn/core/tool/tool_registry.hpp"
#include "arn/core/version.hpp"
#include "providers/provider_utils.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using nlohmann::json;
using namespace std::chrono_literals;
namespace core = arn::core;

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

// ---- Mock OpenAI-compatible server ---------------------------------------------

struct Captured {
    std::string path;
    std::string authorization; // empty when the header was absent
    bool has_authorization{false};
    std::string accept;
    json body;
};

class MockServer {
public:
    // Reply handler: may inspect the captured request and fill the response.
    using Reply = std::function<void(const Captured&, httplib::Response&)>;

    explicit MockServer(Reply reply) : reply_(std::move(reply)) {
        const auto handler = [this](const httplib::Request& req, httplib::Response& res) {
            Captured captured;
            captured.path = req.path;
            captured.has_authorization = req.has_header("Authorization");
            captured.authorization = req.get_header_value("Authorization");
            captured.accept = req.get_header_value("Accept");
            captured.body = req.body.empty() ? json() : json::parse(req.body, nullptr, false);
            {
                std::lock_guard lock(mutex);
                requests.push_back(captured);
            }
            reply_(captured, res);
        };
        server_.Get("/v1/models", handler);
        server_.Post("/v1/chat/completions", handler);
        server_.Post("/api/v1/chat/completions", handler);
        server_.Get("/api/v1/models", handler);
        server_.Post("/chat/completions", handler);
        port_ = server_.bind_to_any_port("127.0.0.1");
        check(port_ > 0, "server bind");
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        server_.wait_until_ready();
    }
    ~MockServer() {
        server_.stop();
        thread_.join();
    }
    std::string endpoint() const { return "http://127.0.0.1:" + std::to_string(port_); }
    std::size_t count() {
        std::lock_guard lock(mutex);
        return requests.size();
    }
    Captured last() {
        std::lock_guard lock(mutex);
        check(!requests.empty(), "no request captured");
        return requests.back();
    }

    std::mutex mutex;
    std::vector<Captured> requests;

private:
    Reply reply_;
    httplib::Server server_;
    int port_{0};
    std::thread thread_;
};

// Ollama-style model list and streamed answer.
void ollama_like(const Captured& request, httplib::Response& res) {
    if (request.path.ends_with("/models")) {
        res.set_content(R"({"object":"list","data":[{"id":"qwen2.5:3b","object":"model","owned_by":"library"},)"
                        R"({"id":"llama3.2:1b","object":"model","owned_by":"library"}]})",
                        "application/json");
        return;
    }
    if (request.body.value("stream", false)) {
        res.set_content(
            "data: {\"id\":\"c\",\"object\":\"chat.completion.chunk\",\"choices\":[{\"index\":0,"
            "\"delta\":{\"role\":\"assistant\",\"content\":\"Hello\"},\"finish_reason\":null}]}\n\n"
            "data: {\"id\":\"c\",\"object\":\"chat.completion.chunk\",\"choices\":[{\"index\":0,"
            "\"delta\":{\"content\":\" from local\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n",
            "text/event-stream");
    } else {
        res.set_content(R"({"id":"c","object":"chat.completion","choices":[{"index":0,)"
                        R"("message":{"role":"assistant","content":"Hello from local"},)"
                        R"("finish_reason":"stop"}]})",
                        "application/json");
    }
}

std::shared_ptr<core::ToolRegistry> no_tools() { return std::make_shared<core::ToolRegistry>(); }

// ---- 1. Credentials -----------------------------------------------------------------

void test_local_without_credentials() {
    MockServer server(ollama_like);
    auto provider = std::make_shared<core::LocalInferenceProvider>(
        core::ollama_config(server.endpoint()), "qwen2.5:3b");
    check(!provider->requires_api_key(), "local preset is credential-free");

    core::AgentSession session;
    session.set_tools(no_tools());
    const auto configured = session.configure_provider(provider, "");
    check(configured.ok, "local: model list without a key: " + configured.message);
    check(!server.last().has_authorization, "local: no Authorization header without a key");
    check(session.active_model() == "qwen2.5:3b", "local: default model selected");

    const auto result = session.prompt("hi");
    check(result.ok && result.message == "Hello from local", "local: prompt: " + result.message);
    check(!server.last().has_authorization, "local: chat request sent no Authorization header");
}

void test_local_with_credentials() {
    MockServer server(ollama_like);
    core::LocalInferenceProvider provider(core::llama_cpp_config(server.endpoint()), "local-model");
    core::AgentSession session;
    session.set_provider(&provider, "local-secret");
    session.select_model("local-model");
    check(session.prompt("hi").ok, "local+key: prompt");
    check(server.last().authorization == "Bearer local-secret",
          "local+key: configured key sent as Bearer token");
}

void test_cloud_provider_missing_credentials() {
    MockServer server(ollama_like);
    core::OpenRouterProvider provider(server.endpoint(), "/api/v1");
    check(provider.requires_api_key(), "OpenRouter still requires a key");

    const auto listed = provider.list_models("");
    check(!listed.ok && listed.message.find("requires an API key") != std::string::npos,
          "cloud: list_models refused without key: " + listed.message);
    const core::ToolRegistry tools;
    const auto turn = provider.start_turn("", "m", "", "hi", tools);
    check(!turn.ok && turn.error_message.find("requires an API key") != std::string::npos,
          "cloud: start_turn refused without key");
    check(provider.session_entries() == 0, "cloud: refused turn left no history");

    core::AgentSession session;
    session.set_provider(&provider, "");
    session.select_model("m");
    const auto prompt = session.prompt("hi");
    check(!prompt.ok && prompt.message == "No API key is set.", "cloud: session refuses empty key");

    // DeepSeek and Gemini keep the default (key required).
    core::DeepSeekProvider deepseek(server.endpoint());
    core::GeminiProvider gemini(server.endpoint());
    check(deepseek.requires_api_key() && gemini.requires_api_key(), "cloud defaults require keys");
    core::AgentSession deepseek_session;
    deepseek_session.set_provider(&deepseek, "");
    deepseek_session.select_model("deepseek-chat");
    check(deepseek_session.prompt("hi").message == "No API key is set.", "deepseek: empty key refused");

    check(server.count() == 0, "cloud: no request was sent without credentials");
}

void test_existing_authenticated_behavior() {
    MockServer server(ollama_like);
    core::OpenRouterProvider provider(server.endpoint(), "/api/v1");
    const auto listed = provider.list_models("cloud-key");
    check(listed.ok, "cloud+key: list_models");
    check(server.last().authorization == "Bearer cloud-key", "cloud+key: Bearer token sent");
    const core::ToolRegistry tools;
    check(provider.start_turn("cloud-key", "qwen2.5:3b", "", "hi", tools).ok, "cloud+key: turn");
    check(server.last().authorization == "Bearer cloud-key", "cloud+key: Bearer token on chat");
}

void test_credentials_not_leaked_in_errors() {
    MockServer server([](const Captured& request, httplib::Response& res) {
        res.status = 401;
        res.set_content(json{{"error", {{"message", "bad key " + request.authorization}}}}.dump(),
                        "application/json");
    });
    core::LocalInferenceProvider provider(core::ollama_config(server.endpoint()), "m");
    const auto listed = provider.list_models("super-secret-key");
    check(!listed.ok && listed.message.find("super-secret-key") == std::string::npos,
          "error message must not contain the key: " + listed.message);
    const core::ToolRegistry tools;
    const auto turn = provider.start_turn("super-secret-key", "m", "", "hi", tools);
    check(!turn.ok && turn.error_message.find("super-secret-key") == std::string::npos,
          "turn error must not contain the key: " + turn.error_message);
}

class EchoTool final : public core::ITool {
public:
    const core::ToolDefinition& definition() const noexcept override {
        static const core::ToolDefinition def{"echo", "Echo", {{"type", "object"}}};
        return def;
    }
    core::ToolResult execute(const json&, const core::ToolContext&) override {
        return core::ToolResult::success("ok");
    }
};

void test_agent_runtime_credentials() {
    MockServer server(ollama_like);
    core::AgentProfile profile;
    profile.id = "local-agent";
    core::AgentContext context;
    context.profile = profile;
    context.task.id = "t1";
    context.task.objective = "say hello";
    context.task.working_directory = ".";

    core::AgentRuntime local(std::make_unique<core::LocalInferenceProvider>(
                                 core::ollama_config(server.endpoint())),
                             "", "qwen2.5:3b");
    const auto ok = local.execute(context);
    check(ok.status == core::AgentStatus::completed, "runtime: local provider runs without a key");

    const auto before = server.count();
    core::AgentRuntime cloud(std::make_unique<core::OpenRouterProvider>(server.endpoint(), "/api/v1"),
                             "", "m");
    const auto refused = cloud.execute(context);
    check(refused.status == core::AgentStatus::failed && refused.error &&
              refused.error->code == "invalid_environment",
          "runtime: cloud provider without a key is refused");
    check(server.count() == before, "runtime: refused cloud run sent nothing");
}

// ---- 2. Request formats (Ollama, llama.cpp) ------------------------------------------

// llama-server shapes: "models" + "data" in the list, timings/usage in chunks.
void llama_cpp_like(const Captured& request, httplib::Response& res) {
    if (request.path.ends_with("/models")) {
        res.set_content(R"({"models":[{"name":"local-model","model":"local-model"}],)"
                        R"("object":"list","data":[{"id":"local-model","object":"model","owned_by":"llamacpp"}]})",
                        "application/json");
        return;
    }
    if (request.body.value("stream", false)) {
        res.set_content(
            "data: {\"choices\":[{\"finish_reason\":null,\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":null}}],"
            "\"created\":1,\"id\":\"chatcmpl-1\",\"model\":\"local-model\",\"object\":\"chat.completion.chunk\"}\n\n"
            "data: {\"choices\":[{\"finish_reason\":null,\"index\":0,\"delta\":{\"content\":\"Hi\"}}],"
            "\"created\":1,\"id\":\"chatcmpl-1\",\"model\":\"local-model\",\"object\":\"chat.completion.chunk\"}\n\n"
            "data: {\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,\"delta\":{}}],\"created\":1,"
            "\"id\":\"chatcmpl-1\",\"model\":\"local-model\",\"object\":\"chat.completion.chunk\","
            "\"usage\":{\"completion_tokens\":1,\"prompt_tokens\":5,\"total_tokens\":6},"
            "\"timings\":{\"predicted_n\":1}}\n\n"
            "data: [DONE]\n\n",
            "text/event-stream");
    } else {
        res.set_content(R"({"choices":[{"finish_reason":"stop","index":0,"message":{"role":"assistant",)"
                        R"("content":"Hi"}}],"created":1,"model":"local-model","object":"chat.completion",)"
                        R"("usage":{"completion_tokens":1,"prompt_tokens":5,"total_tokens":6}})",
                        "application/json");
    }
}

void test_ollama_request_format() {
    MockServer server(ollama_like);
    core::LocalInferenceProvider provider(core::ollama_config(server.endpoint()), "qwen2.5:3b");
    check(provider.name() == "Ollama", "ollama: provider name");
    const core::ToolRegistry tools;
    check(provider.start_turn("", "qwen2.5:3b", "Be brief.", "hi", tools).ok, "ollama: turn");
    const auto request = server.last();
    check(request.path == "/v1/chat/completions", "ollama: chat path " + request.path);
    check(request.body["model"] == "qwen2.5:3b", "ollama: model id sent unchanged");
    check(request.body["stream"] == true, "ollama: streaming by default");
    check(request.accept == "text/event-stream", "ollama: SSE accept header");
    check(request.body["messages"] == json::array({{{"role", "system"}, {"content", "Be brief."}},
                                                   {{"role", "user"}, {"content", "hi"}}}),
          "ollama: OpenAI message format");
    // Nothing the caller did not ask for.
    for (const char* field : {"max_tokens", "temperature", "tools", "tool_choice", "max_completion_tokens"})
        check(!request.body.contains(field), std::string("ollama: unexpected field ") + field);
}

void test_llama_cpp_request_format() {
    MockServer server(llama_cpp_like);
    auto provider = std::make_shared<core::LocalInferenceProvider>(core::llama_cpp_config(server.endpoint()));
    check(provider->name() == "llama.cpp", "llama.cpp: provider name");
    core::AgentSession session;
    const auto configured = session.configure_provider(provider, "");
    check(configured.ok && configured.models == std::vector<std::string>{"local-model"},
          "llama.cpp: /v1/models parsed: " + configured.message);
    check(session.active_model() == "local-model", "llama.cpp: first listed model used without a default");
    std::string streamed;
    const auto result = session.prompt("hello", [&](std::string_view delta) { streamed += delta; });
    check(result.ok && result.message == "Hi" && streamed == "Hi",
          "llama.cpp: streamed answer with usage/timings chunks: " + result.message);
    check(server.last().path == "/v1/chat/completions", "llama.cpp: chat path");
}

void test_local_tool_call_round_trip() {
    // Ollama returns a complete tool call in one streamed delta.
    MockServer server([](const Captured& request, httplib::Response& res) {
        const auto& messages = request.body["messages"];
        if (messages.back().value("role", "") == "user") {
            res.set_content(
                "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"\","
                "\"tool_calls\":[{\"id\":\"call_1\",\"index\":0,\"type\":\"function\",\"function\":"
                "{\"name\":\"echo\",\"arguments\":\"{}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
                "data: [DONE]\n\n",
                "text/event-stream");
        } else {
            res.set_content("data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"done\"}}]}\n\n"
                            "data: [DONE]\n\n",
                            "text/event-stream");
        }
    });
    core::LocalInferenceProvider provider(core::ollama_config(server.endpoint()), "qwen2.5:3b");
    auto tools = std::make_shared<core::ToolRegistry>();
    tools->register_tool(std::make_shared<EchoTool>());
    core::AgentSession session;
    session.set_tools(tools);
    session.set_provider(&provider, "");
    session.select_model("qwen2.5:3b");
    const auto result = session.prompt("use the tool");
    check(result.ok && result.message == "done", "local tools: round trip: " + result.message);
    std::lock_guard lock(server.mutex);
    check(server.requests.size() == 2, "local tools: two requests");
    check(server.requests[0].body["tools"][0]["function"]["name"] == "echo" &&
              server.requests[0].body["tool_choice"] == "auto",
          "local tools: tools serialized in OpenAI format");
    check(server.requests[1].body["messages"].back()["role"] == "tool", "local tools: result sent back");
}

// ---- 3. Generation settings ----------------------------------------------------------

void test_generation_settings_serialization() {
    MockServer server(ollama_like);
    core::LocalInferenceProvider provider(core::ollama_config(server.endpoint()), "m");
    check(!provider.generation_settings().max_tokens && !provider.generation_settings().temperature,
          "generation: unset by default");
    std::string error;
    check(provider.set_generation_settings({.max_tokens = 256, .temperature = 0.2}, &error), error);
    const core::ToolRegistry tools;
    check(provider.start_turn("", "m", "", "hi", tools).ok, "generation: turn");
    auto body = server.last().body;
    check(body["max_tokens"] == 256 && body["temperature"] == 0.2, "generation: OpenAI fields sent");

    check(provider.set_generation_settings({.max_tokens = {}, .temperature = 0.0}), "generation: temp only");
    check(provider.start_turn("", "m", "", "again", tools).ok, "generation: second turn");
    body = server.last().body;
    check(!body.contains("max_tokens") && body["temperature"] == 0.0, "generation: unset field omitted");

    // DeepSeek keeps its historical default and can now change or drop it.
    core::DeepSeekProvider deepseek(server.endpoint());
    check(deepseek.generation_settings().max_tokens == 2048, "deepseek: default max_tokens kept");
    check(deepseek.start_turn("key", "deepseek-chat", "", "hi", tools).ok, "deepseek: turn");
    body = server.last().body;
    check(body["max_tokens"] == 2048 && !body.contains("temperature"), "deepseek: default request unchanged");
    check(deepseek.set_generation_settings({.max_tokens = {}, .temperature = 0.7}), "deepseek: set");
    check(deepseek.start_turn("key", "deepseek-chat", "", "again", tools).ok, "deepseek: second turn");
    body = server.last().body;
    check(!body.contains("max_tokens") && body["temperature"] == 0.7, "deepseek: configurable");

    // Gemini uses generationConfig.
    const auto gemini_default = arn::core::detail::build_gemini_payload("", json::array(), tools);
    check(!gemini_default.contains("generationConfig"), "gemini: nothing sent by default");
    const auto gemini = arn::core::detail::build_gemini_payload(
        "", json::array(), tools, {.max_tokens = 128, .temperature = 1.5});
    check(gemini["generationConfig"] == json{{"maxOutputTokens", 128}, {"temperature", 1.5}},
          "gemini: generationConfig fields");
    core::GeminiProvider gemini_provider(server.endpoint());
    check(gemini_provider.set_generation_settings({.max_tokens = 64, .temperature = {}}), "gemini: set");
}

void test_invalid_generation_settings() {
    core::LocalInferenceProvider provider(core::ollama_config("http://127.0.0.1:9"), "m");
    check(provider.set_generation_settings({.max_tokens = 100, .temperature = 0.5}), "valid settings");
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    const core::GenerationSettings invalid[] = {
        {.max_tokens = 0, .temperature = {}},   {.max_tokens = -5, .temperature = {}},
        {.max_tokens = {}, .temperature = -0.1}, {.max_tokens = {}, .temperature = 2.5},
        {.max_tokens = {}, .temperature = nan},  {.max_tokens = {}, .temperature = inf}};
    for (const auto& settings : invalid) {
        std::string error;
        check(!provider.set_generation_settings(settings, &error) && !error.empty(),
              "invalid settings rejected");
        check(provider.generation_settings().max_tokens == 100 &&
                  provider.generation_settings().temperature == 0.5,
              "previous settings kept after rejection");
    }
    for (const double edge : {0.0, 2.0})
        check(provider.set_generation_settings({.max_tokens = 1, .temperature = edge}),
              "boundary values accepted");
    core::DeepSeekProvider deepseek;
    core::GeminiProvider gemini;
    check(!deepseek.set_generation_settings({.max_tokens = 0, .temperature = {}}) &&
              !gemini.set_generation_settings({.max_tokens = {}, .temperature = 3.0}),
          "cloud providers validate too");
}

// ---- 4. Streaming and non-streaming --------------------------------------------------

void test_streaming_and_non_streaming() {
    for (const auto& [name, reply] : {std::pair{"ollama", &ollama_like}, std::pair{"llama.cpp", &llama_cpp_like}}) {
        MockServer server(reply);
        auto config = std::string(name) == "ollama" ? core::ollama_config(server.endpoint())
                                                    : core::llama_cpp_config(server.endpoint());
        const std::string expected = std::string(name) == "ollama" ? "Hello from local" : "Hi";
        for (const bool stream : {true, false}) {
            config.stream = stream;
            core::LocalInferenceProvider provider(config, "m");
            std::vector<std::string> deltas;
            core::StreamCallbacks callbacks;
            callbacks.on_text = [&](std::string_view delta) { deltas.emplace_back(delta); };
            const core::ToolRegistry tools;
            const auto turn = provider.start_turn("", "m", "", "hi", tools, callbacks);
            const std::string label = std::string(name) + (stream ? " streaming" : " non-streaming");
            check(turn.ok && turn.text == expected, label + ": text: " + turn.text + turn.error_message);
            const auto request = server.last();
            check(request.body["stream"] == stream, label + ": stream flag");
            check(request.accept == (stream ? "text/event-stream" : "application/json"),
                  label + ": accept header " + request.accept);
            if (!stream)
                check(deltas == std::vector<std::string>{expected}, label + ": whole answer delivered once");
            check(provider.session_entries() == 2, label + ": answer stored in history");
        }
    }
}

// ---- 5. HTTP errors, connectivity, cancellation --------------------------------------

void test_http_errors() {
    MockServer ollama([](const Captured&, httplib::Response& res) {
        res.status = 404;
        res.set_content(R"({"error":{"message":"model \"qwen9:1b\" not found, try pulling it first",)"
                        R"("type":"api_error","param":null,"code":null}})",
                        "application/json");
    });
    core::LocalInferenceProvider provider(core::ollama_config(ollama.endpoint()), "qwen9:1b");
    const core::ToolRegistry tools;
    auto turn = provider.start_turn("", "qwen9:1b", "", "hi", tools);
    check(!turn.ok && turn.error_message.find("HTTP 404") != std::string::npos &&
              turn.error_message.find("try pulling it first") != std::string::npos,
          "ollama 404: " + turn.error_message);
    check(ollama.count() == 1, "ollama 404: not retried");

    MockServer llama([](const Captured&, httplib::Response& res) {
        res.status = 400;
        res.set_content(R"({"error":{"code":400,"message":"the request exceeds the available context )"
                        R"(size, try increasing it","type":"exceed_context_size_error"}})",
                        "application/json");
    });
    core::LocalInferenceProvider llama_provider(core::llama_cpp_config(llama.endpoint()), "m");
    turn = llama_provider.start_turn("", "m", "", "hi", tools);
    check(!turn.ok && turn.error_message.find("exceeds the available context size") != std::string::npos,
          "llama.cpp 400: " + turn.error_message);
}

// Returns a loopback port with nothing listening on it. bind_to_any_port()
// already puts the socket into listening state, and only the end of the listen
// loop closes it, so the loop is started and stopped here.
int closed_port() {
    httplib::Server probe;
    const int port = probe.bind_to_any_port("127.0.0.1");
    std::thread loop([&] { probe.listen_after_bind(); });
    probe.wait_until_ready();
    probe.stop();
    loop.join();
    return port;
}

void test_server_not_running() {
    const int port = closed_port();
    core::LocalInferenceProvider provider(
        core::ollama_config("http://127.0.0.1:" + std::to_string(port)), "m");
    const auto listed = provider.list_models("");
    check(!listed.ok && listed.message.find("Network request failed") != std::string::npos,
          "server down: clear network error: " + listed.message);
}

// Cancellation contract (see third_party/cpp-httplib/README.md): the cancel
// flag is checked before and after every socket wait, so it takes effect at
// the next streamed chunk. A connection that is silent (for example a local
// model still processing a long prompt) is only woken by
// cancel_active_request(), which AgentSession::cancel_active_request() calls.
// On Windows the waits are sliced, so the flag alone also wakes a silent read;
// on Linux and macOS it does not.
void run_cancellation_case(const std::string& name, bool keep_streaming, bool call_stop) {
    std::atomic<bool> first_chunk_sent{false};
    MockServer server([&](const Captured&, httplib::Response& res) {
        res.set_chunked_content_provider(
            "text/event-stream", [&, keep_streaming](std::size_t offset, httplib::DataSink& sink) {
                const std::string chunk =
                    "data: {\"choices\":[{\"delta\":{\"content\":\"tok \"}}]}\n\n";
                if (offset == 0) {
                    first_chunk_sent = true;
                    return sink.write(chunk.data(), chunk.size());
                }
                std::this_thread::sleep_for(20ms);
                if (keep_streaming) // a model producing tokens
                    return sink.write(chunk.data(), chunk.size());
                return sink.is_writable(); // a silent model: stream open, no data
            });
    });
    core::LocalInferenceProvider provider(core::ollama_config(server.endpoint()), "m");
    const core::ToolRegistry tools;
    std::atomic_bool cancel{false};
    std::string streamed;
    core::StreamCallbacks callbacks;
    callbacks.on_text = [&](std::string_view delta) { streamed += delta; };
    const auto started = std::chrono::steady_clock::now();
    std::thread canceller([&] {
        while (!first_chunk_sent)
            std::this_thread::sleep_for(5ms);
        std::this_thread::sleep_for(50ms);
        cancel = true;
        if (call_stop)
            provider.cancel_active_request();
    });
    const auto turn = provider.start_turn("", "m", "", "hi", tools, callbacks, &cancel);
    canceller.join();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    check(!turn.ok && turn.cancelled, name + ": turn reports cancellation");
    check(streamed.starts_with("tok "), name + ": text was streamed before cancelling");
    check(elapsed < 5s, name + ": returned promptly");
}

void test_cancellation() {
    run_cancellation_case("cancel while tokens stream (flag only)", true, false);
    run_cancellation_case("cancel while the model is silent (flag + cancel_active_request)", false, true);
}

// ---- 6. TLS on/off ---------------------------------------------------------------

void test_tls_configuration() {
    const bool tls = core::tls_supported();
    std::cout << "  (this build: TLS " << (tls ? "enabled" : "disabled") << ")\n";
    core::LocalInferenceProvider https_local(core::ollama_config("https://127.0.0.1:11434"), "m");
    if (tls) {
        check(!https_local.base_url().empty(), "TLS build: https endpoint accepted");
        return;
    }
    // HTTP-only build: https endpoints are refused with an explanation, never
    // sent over plain HTTP, and constructing cloud providers does not throw.
    const auto tls_refused = [](const std::string& message) {
        return message.find("ARN_CORE_WITH_TLS=OFF") != std::string::npos;
    };
    check(https_local.base_url().empty(), "no-TLS: https endpoint not configured");
    check(tls_refused(https_local.list_models("").message), "no-TLS: local https list_models");
    const core::ToolRegistry tools;
    const auto turn = https_local.start_turn("", "m", "", "hi", tools);
    check(!turn.ok && tls_refused(turn.error_message), "no-TLS: local https turn: " + turn.error_message);

    core::DeepSeekProvider deepseek;    // default endpoint is https://
    core::GeminiProvider gemini;        // default endpoint is https://
    core::OpenRouterProvider openrouter; // default endpoint is https://
    check(tls_refused(deepseek.list_models("key").message), "no-TLS: deepseek refused");
    check(tls_refused(deepseek.start_turn("key", "m", "", "hi", tools).error_message),
          "no-TLS: deepseek turn refused");
    check(tls_refused(gemini.list_models("key").message), "no-TLS: gemini refused");
    check(tls_refused(openrouter.list_models("key").message), "no-TLS: openrouter refused");
    // A factory-created provider behaves the same.
    auto created = core::create_provider(core::ProviderType::deepseek);
    check(created && tls_refused(created->list_models("key").message), "no-TLS: create_provider");
}

} // namespace

int main() {
    const auto run = [](const char* name, void (*test)()) {
        const auto start = std::chrono::steady_clock::now();
        test();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        std::cout << "  " << name << ": " << ms << " ms\n";
    };
    try {
        run("local without credentials", test_local_without_credentials);
        run("local with credentials", test_local_with_credentials);
        run("cloud missing credentials", test_cloud_provider_missing_credentials);
        run("authenticated behavior", test_existing_authenticated_behavior);
        run("credentials not leaked", test_credentials_not_leaked_in_errors);
        run("agent runtime credentials", test_agent_runtime_credentials);
        run("ollama request format", test_ollama_request_format);
        run("llama.cpp request format", test_llama_cpp_request_format);
        run("local tool call round trip", test_local_tool_call_round_trip);
        run("generation serialization", test_generation_settings_serialization);
        run("invalid generation settings", test_invalid_generation_settings);
        run("streaming and non-streaming", test_streaming_and_non_streaming);
        run("http errors", test_http_errors);
        run("server not running", test_server_not_running);
        run("cancellation", test_cancellation);
        run("tls configuration", test_tls_configuration);
        std::cout << "All local inference tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "local inference test failed: " << error.what() << '\n';
        return 1;
    }
}
