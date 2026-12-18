// arn_core_bench: memory/allocation baseline for ARN Core.
//
// Usage:
//   arn_core_bench                 run every scenario, each in its own child process
//   arn_core_bench <scenario>      run one scenario in this process
//   arn_core_bench --list          list scenarios
//
// Each scenario prints one machine-readable line starting with "RESULT " plus
// a human-readable block. Network traffic only goes to an in-process loopback
// mock server (127.0.0.1, random port); no external service is contacted.

#include "memory_probe.hpp"

#include "arn/core/agent/agent_session.hpp"
#include "arn/core/provider/deepseek_provider.hpp"
#include "arn/core/provider/gemini_provider.hpp"
#include "arn/core/provider/omniroute_provider.hpp"
#include "arn/core/provider/openai_provider.hpp"
#include "arn/core/provider/openrouter_provider.hpp"
#include "arn/core/context/context_manager.hpp"
#include "arn/core/persistence/conversation_store.hpp"
#include "arn/core/tool/tool_registry.hpp"
#include "arn/core/tool/tool_executor.hpp"
#include "arn/core/routing/model_router.hpp"
#include "arn/core/system/resource_probe.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace arn;
using Clock = std::chrono::steady_clock;

constexpr std::size_t kChunk = 1024;

std::string sse_event(const nlohmann::json& payload) {
    return "data: " + payload.dump() + "\n\n";
}

std::string text_delta_event(std::string_view text) {
    return sse_event({{"choices", {{{"delta", {{"content", text}}}}}}});
}

std::string tool_call_event(std::string_view id, std::string_view name, std::string_view args) {
    return sse_event({{"choices",
                       {{{"delta",
                          {{"tool_calls",
                            {{{"index", 0},
                              {"id", id},
                              {"type", "function"},
                              {"function", {{"name", name}, {"arguments", args}}}}}}}}}}}});
}

// Checks the OpenAI tool-message invariant: every "tool" message must belong to
// the tool_calls of the closest preceding assistant message, with nothing but
// other tool messages in between.
bool history_is_valid(const nlohmann::json& messages) {
    std::set<std::string> open_ids;
    bool in_tool_block = false;
    for (const auto& message : messages) {
        const auto role = message.value("role", "");
        if (role == "tool") {
            if (!in_tool_block || !open_ids.erase(message.value("tool_call_id", "")))
                return false;
            continue;
        }
        if (in_tool_block && !open_ids.empty())
            return false; // a tool call was left without its result
        open_ids.clear();
        in_tool_block = false;
        if (role == "assistant" && message.contains("tool_calls") &&
            message["tool_calls"].is_array() && !message["tool_calls"].empty()) {
            in_tool_block = true;
            for (const auto& call : message["tool_calls"])
                open_ids.insert(call.value("id", ""));
        }
    }
    return true;
}

enum class ReplyMode { short_text, tool_then_text, stream_10mb };

class MockServer {
public:
    explicit MockServer(ReplyMode mode) : mode_(mode) {
        server_.Get("/v1/models", [](const httplib::Request&, httplib::Response& res) {
            res.set_content(
                R"({"data":[{"id":"bench-model","supported_parameters":["tools"]}]})",
                "application/json");
        });
        server_.Post("/v1/chat/completions",
                     [this](const httplib::Request& req, httplib::Response& res) {
                         handle(req, res);
                     });
        port_ = server_.bind_to_any_port("127.0.0.1");
        if (port_ <= 0)
            throw std::runtime_error("mock server failed to bind");
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        server_.wait_until_ready();
    }
    ~MockServer() {
        server_.stop();
        if (thread_.joinable())
            thread_.join();
    }

    [[nodiscard]] std::string endpoint() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }
    std::atomic<std::uint64_t> requests{0};
    std::atomic<std::uint64_t> invalid_history_requests{0};
    std::atomic<std::uint64_t> last_request_bytes{0};
    std::atomic<std::uint64_t> max_request_bytes{0};
    // When set, the next request is answered with HTTP 503 (transient), so the
    // client retries the same request once.
    std::atomic<bool> fail_next{false};
    std::string first_failed_body;
    std::string retried_body;

private:
    void handle(const httplib::Request& req, httplib::Response& res) {
        ++requests;
        if (fail_next.exchange(false)) {
            first_failed_body = req.body;
            res.status = 503;
            res.set_header("Retry-After", "0");
            res.set_content(R"({"error":{"message":"busy"}})", "application/json");
            return;
        }
        if (!first_failed_body.empty() && retried_body.empty())
            retried_body = req.body;
        last_request_bytes = req.body.size();
        if (req.body.size() > max_request_bytes)
            max_request_bytes = req.body.size();
        const auto body = nlohmann::json::parse(req.body, nullptr, false);
        const auto& messages = body.is_object() && body.contains("messages")
                                   ? body["messages"]
                                   : nlohmann::json::array();
        if (!history_is_valid(messages))
            ++invalid_history_requests;

        if (mode_ == ReplyMode::stream_10mb) {
            res.set_chunked_content_provider(
                "text/event-stream",
                [sent = std::size_t{0}](std::size_t, httplib::DataSink& sink) mutable {
                    static const std::string chunk = text_delta_event(std::string(kChunk, 'x'));
                    constexpr std::size_t total = 10u * 1024u * 1024u;
                    if (sent >= total) {
                        const std::string done = "data: [DONE]\n\n";
                        sink.write(done.data(), done.size());
                        sink.done();
                        return true;
                    }
                    sent += kChunk;
                    return sink.write(chunk.data(), chunk.size());
                });
            return;
        }

        std::string reply;
        const std::string last_role =
            messages.is_array() && !messages.empty() ? messages.back().value("role", "") : "";
        if (mode_ == ReplyMode::tool_then_text && last_role == "user") {
            reply = tool_call_event("call_" + std::to_string(requests.load()), "bench_tool",
                                    R"({"n":1})");
        } else {
            reply = text_delta_event("ok");
        }
        reply += "data: [DONE]\n\n";
        res.set_content(reply, "text/event-stream");
    }

    ReplyMode mode_;
    httplib::Server server_;
    int port_{0};
    std::thread thread_;
};

// Concrete OpenAI-compatible provider (the base class leaves identity abstract).
class BenchProvider final : public core::OpenAiCompatibleProvider {
public:
    explicit BenchProvider(std::string endpoint)
        : OpenAiCompatibleProvider({.endpoint = std::move(endpoint), .api_path_prefix = "/v1"}) {}
    core::ProviderType type() const noexcept override { return core::ProviderType::custom; }
    std::string_view name() const noexcept override { return "Bench"; }
    std::string preferred_model(const std::vector<std::string>& models) const override {
        return models.empty() ? std::string{} : models.front();
    }
};

class PayloadTool final : public core::ITool {
public:
    explicit PayloadTool(std::size_t bytes)
        : payload_(bytes, 'y'),
          definition_{"bench_tool", "Returns a fixed-size payload",
                      {{"type", "object"}, {"properties", {{"n", {{"type", "number"}}}}}}} {}
    const core::ToolDefinition& definition() const noexcept override { return definition_; }
    core::ToolResult execute(const nlohmann::json&, const core::ToolContext&) override {
        return core::ToolResult::success(payload_);
    }

private:
    std::string payload_;
    core::ToolDefinition definition_;
};

struct Report {
    std::string scenario;
    std::string description;
    std::map<std::string, std::string> extra;
    bench::HeapStats heap{};
    bench::ProcessMemory process{};
    double seconds{0};
    bool ok{true};
    std::string error;
};

std::string mib(std::int64_t bytes) {
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out.precision(2);
    out << static_cast<double>(bytes) / (1024.0 * 1024.0) << " MiB";
    return out.str();
}

void print(const Report& report) {
    const auto env = bench::environment_info();
    const auto labels = bench::process_memory_labels();
    std::cout << "== " << report.scenario << " ==\n"
              << report.description << "\n"
              << "status: " << (report.ok ? "ok" : "FAILED: " + report.error) << "\n"
              << "env: " << env.compiler << " | " << env.build_config << " | " << env.os << "\n"
              << "wall time: " << report.seconds << " s\n"
              << "tracked heap (client thread, measured window):\n"
              << "  allocations: " << report.heap.allocations << "\n"
              << "  bytes allocated: " << mib(static_cast<std::int64_t>(report.heap.bytes_total))
              << "\n"
              << "  peak live: " << mib(report.heap.peak_live_bytes) << "\n"
              << "  live at end: " << mib(report.heap.live_bytes) << "\n"
              << "process (whole process incl. mock server, at end of scenario):\n"
              << "  " << labels[0] << ": " << mib(static_cast<std::int64_t>(report.process.working_set)) << "\n"
              << "  " << labels[1] << ": " << mib(static_cast<std::int64_t>(report.process.peak_working_set)) << "\n"
              << "  " << labels[2] << ": " << mib(static_cast<std::int64_t>(report.process.private_bytes)) << "\n"
              << "  " << labels[3] << ": " << mib(static_cast<std::int64_t>(report.process.peak_commit)) << "\n";
    for (const auto& [key, value] : report.extra)
        std::cout << "  " << key << ": " << value << "\n";

    nlohmann::json line = {
        {"scenario", report.scenario}, {"ok", report.ok}, {"seconds", report.seconds},
        {"compiler", env.compiler}, {"config", env.build_config}, {"os", env.os},
        {"heap_allocations", report.heap.allocations},
        {"heap_bytes_total", report.heap.bytes_total},
        {"heap_peak_live", report.heap.peak_live_bytes},
        {"heap_live_end", report.heap.live_bytes},
        {"process_working_set", report.process.working_set},
        {"process_peak_working_set", report.process.peak_working_set},
        {"process_private", report.process.private_bytes},
        {"process_peak_commit", report.process.peak_commit}};
    for (const auto& [key, value] : report.extra)
        line[key] = value;
    std::cout << "RESULT " << line.dump() << "\n";
}

// Runs `body` with heap tracking enabled on this thread and fills timing/heap.
template <class Fn>
void measure(Report& report, Fn&& body) {
    bench::reset_heap_window();
    const auto base_live = bench::heap_stats().live_bytes;
    const auto start = Clock::now();
    bench::set_heap_tracking(true);
    try {
        body();
    } catch (const std::exception& error) {
        report.ok = false;
        report.error = error.what();
    }
    bench::set_heap_tracking(false);
    report.seconds = std::chrono::duration<double>(Clock::now() - start).count();
    report.heap = bench::heap_stats();
    // Report the window's peak and end relative to the starting live level, so
    // fixture objects created before the window do not count.
    report.heap.peak_live_bytes -= base_live;
    report.heap.live_bytes -= base_live;
}

void require(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

std::string user_text(std::size_t bytes, std::size_t salt) {
    std::string text = "message " + std::to_string(salt) + ": ";
    text.resize(bytes, 'u');
    return text;
}

Report scenario_idle() {
    Report report{"idle", "Construct AgentSession, ToolRegistry and every built-in provider; "
                          "no network, no model loaded."};
    std::vector<std::unique_ptr<core::IModelProvider>> providers;
    std::unique_ptr<core::AgentSession> session;
    measure(report, [&] {
        providers.push_back(std::make_unique<core::GeminiProvider>());
        providers.push_back(std::make_unique<core::DeepSeekProvider>());
        providers.push_back(std::make_unique<core::OpenRouterProvider>());
        providers.push_back(std::make_unique<core::OmniRouteProvider>());
        providers.push_back(std::make_unique<BenchProvider>("http://127.0.0.1:8000"));
        auto tools = std::make_shared<core::ToolRegistry>();
        tools->register_tool(std::make_shared<PayloadTool>(16));
        session = std::make_unique<core::AgentSession>();
        session->set_tools(tools);
    });
    report.process = bench::sample_process_memory();
    return report;
}

Report scenario_history_32k_retry() {
    Report report{"history_32k_retry",
                  "Same ~128 KB history as history_32k, but the final request first gets HTTP 503 "
                  "(Retry-After: 0) and is retried once. Measured window = the final turn including "
                  "the retry. Also checks that the retried body is byte-identical."};
    MockServer server(ReplyMode::short_text);
    BenchProvider provider(server.endpoint());
    const core::ToolRegistry tools;
    for (std::size_t i = 0; i < 32; ++i) {
        const auto turn = provider.start_turn("k", "bench-model", "system", user_text(4000, i), tools);
        require(turn.ok, "priming turn failed: " + turn.error_message);
    }
    server.fail_next = true;
    measure(report, [&] {
        const auto turn = provider.start_turn("k", "bench-model", "system", "final question", tools);
        require(turn.ok, "final turn failed: " + turn.error_message);
    });
    report.process = bench::sample_process_memory();
    require(!server.first_failed_body.empty() && server.first_failed_body == server.retried_body,
            "retried request body differs from the first attempt");
    report.extra["retried_body_identical"] = "true";
    report.extra["final_request_body_bytes"] = std::to_string(server.retried_body.size());
    return report;
}

Report scenario_history_32k() {
    Report report{"history_32k",
                  "One turn on an OpenAI-compatible provider whose history holds ~32k tokens: "
                  "32 prior user messages of 4,000 chars each (~128 KB, ~4 chars/token "
                  "approximation; no tokenizer is available). Measured window = the final turn only."};
    MockServer server(ReplyMode::short_text);
    BenchProvider provider(server.endpoint());
    const core::ToolRegistry tools;
    for (std::size_t i = 0; i < 32; ++i) {
        const auto turn = provider.start_turn("k", "bench-model", "system", user_text(4000, i), tools);
        require(turn.ok, "priming turn failed: " + turn.error_message);
    }
    measure(report, [&] {
        const auto turn = provider.start_turn("k", "bench-model", "system", "final question", tools);
        require(turn.ok, "final turn failed: " + turn.error_message);
    });
    report.process = bench::sample_process_memory();
    report.extra["history_entries"] = std::to_string(provider.session_entries());
    report.extra["final_request_body_bytes"] = std::to_string(server.last_request_bytes.load());
    return report;
}

Report scenario_tool_output_1mb() {
    Report report{"tool_output_1mb",
                  "AgentSession prompt: the model requests one tool call, the tool returns a 1 MiB "
                  "string, the result is sent back and the model answers. Measured window = the "
                  "whole prompt."};
    MockServer server(ReplyMode::tool_then_text);
    auto provider = std::make_shared<BenchProvider>(server.endpoint());
    auto tools = std::make_shared<core::ToolRegistry>();
    tools->register_tool(std::make_shared<PayloadTool>(1024 * 1024));
    core::AgentSession session;
    session.set_tools(tools);
    require(session.configure_provider(provider, "k").ok, "configure failed");
    measure(report, [&] {
        const auto result = session.prompt("call the tool");
        require(result.ok, "prompt failed: " + result.message);
    });
    report.process = bench::sample_process_memory();
    report.extra["requests"] = std::to_string(server.requests.load());
    report.extra["max_request_body_bytes"] = std::to_string(server.max_request_bytes.load());
    return report;
}

Report scenario_sse_10mb() {
    Report report{"sse_10mb",
                  "One streamed turn whose SSE body is 10 MiB of text deltas (1 KiB per event, "
                  "~10,240 events). Measured window = the turn."};
    MockServer server(ReplyMode::stream_10mb);
    BenchProvider provider(server.endpoint());
    const core::ToolRegistry tools;
    std::uint64_t streamed = 0;
    measure(report, [&] {
        core::StreamCallbacks callbacks;
        callbacks.on_text = [&](std::string_view delta) { streamed += delta.size(); };
        const auto turn = provider.start_turn("k", "bench-model", "", "stream", tools, callbacks);
        require(turn.ok, "turn failed: " + turn.error_message);
    });
    report.process = bench::sample_process_memory();
    report.extra["streamed_text_bytes"] = std::to_string(streamed);
    return report;
}

Report scenario_soak_100() {
    Report report{"soak_100",
                  "100 AgentSession prompts (default max_history_entries = 40), each with one tool "
                  "call returning 2 KiB. The mock server validates every request's tool-message "
                  "pairing. Measured window = all 100 prompts."};
    MockServer server(ReplyMode::tool_then_text);
    auto provider = std::make_shared<BenchProvider>(server.endpoint());
    auto tools = std::make_shared<core::ToolRegistry>();
    tools->register_tool(std::make_shared<PayloadTool>(2048));
    core::AgentSession session;
    session.set_tools(tools);
    require(session.configure_provider(provider, "k").ok, "configure failed");
    int failures = 0;
    std::int64_t live_after_10 = 0, live_after_50 = 0;
    measure(report, [&] {
        for (int i = 1; i <= 100; ++i) {
            if (!session.prompt(user_text(512, static_cast<std::size_t>(i))).ok)
                ++failures;
            if (i == 10)
                live_after_10 = bench::heap_stats().live_bytes;
            if (i == 50)
                live_after_50 = bench::heap_stats().live_bytes;
        }
    });
    report.process = bench::sample_process_memory();
    report.extra["failed_prompts"] = std::to_string(failures);
    report.extra["invalid_history_requests"] =
        std::to_string(server.invalid_history_requests.load());
    report.extra["requests"] = std::to_string(server.requests.load());
    report.extra["session_entries_end"] = std::to_string(session.session_entries());
    report.extra["live_after_10_prompts"] = mib(live_after_10);
    report.extra["live_after_50_prompts"] = mib(live_after_50);
    return report;
}

// A well-formed history of `turns` turns: user, assistant tool call, tool
// result (`result_bytes`), assistant answer.
std::vector<core::ChatMessage> long_history(std::size_t turns, std::size_t result_bytes) {
    std::vector<core::ChatMessage> history;
    history.reserve(turns * 4);
    for (std::size_t i = 0; i < turns; ++i) {
        const std::string id = "call_" + std::to_string(i);
        history.push_back(core::ChatMessage::user_message(user_text(512, i)));
        history.push_back(core::ChatMessage::assistant_message(
            "", {core::ToolCall{.id = id, .name = "bench_tool", .arguments = {{"n", i}},
                                .argument_error = {}, .raw_arguments = R"({"n":1})"}}));
        history.push_back(core::ChatMessage::tool_message(id, "bench_tool", std::string(result_bytes, 'y')));
        history.push_back(core::ChatMessage::assistant_message("answer " + std::to_string(i)));
    }
    return history;
}

Report scenario_context_select_1000() {
    Report report{"context_select_1000",
                  "ContextBuilder::build() 100 times over a 1,000-message history (250 turns with "
                  "tool calls, 2 KiB results) and a 32k-token budget (heuristic estimator). "
                  "No network. Measured window = the 100 builds."};
    const auto history = long_history(250, 2048);
    const std::vector<core::ToolDefinition> tools{
        {"bench_tool", "Returns a fixed-size payload", {{"type", "object"}}}};
    const core::ContextBuilder builder({.max_context_tokens = 32768, .reserved_output_tokens = 2048});
    std::size_t selected = 0;
    std::size_t estimate = 0;
    measure(report, [&] {
        for (int i = 0; i < 100; ++i) {
            const auto built = builder.build({.model = "bench-model", .system_instruction = "system",
                                              .history = history, .tools = tools});
            require(built.has_value(), "build failed: " + (built ? std::string() : built.error().message));
            selected = built->request.messages.size();
            estimate = built->selection.estimated_input_tokens;
        }
    });
    report.process = bench::sample_process_memory();
    report.extra["history_messages"] = std::to_string(history.size());
    report.extra["selected_messages"] = std::to_string(selected);
    report.extra["estimated_input_tokens"] = std::to_string(estimate);
    report.extra["microseconds_per_build"] = std::to_string(report.seconds * 1e6 / 100);
    return report;
}

Report scenario_persist_200() {
    Report report{"persist_200",
                  "AgentSession save_conversation() + restore_conversation() of a 200-message "
                  "conversation (50 tool turns, 2 KiB results) through JsonFileConversationStore "
                  "in a temporary directory. Measured window = save + restore."};
    std::random_device random;
    const auto directory = std::filesystem::temp_directory_path() /
                           ("arn_core_bench_store_" + std::to_string(random()) + std::to_string(random()));
    core::JsonFileConversationStore store(directory);
    core::AgentSession session({.system_instruction = "system"});
    require(session.import_conversation({.id = "bench", .messages = long_history(50, 2048)}).has_value(),
            "import failed");
    measure(report, [&] {
        const auto saved = session.save_conversation(store, "bench");
        require(saved.has_value(), "save failed: " + (saved ? std::string() : saved.error().message));
        const auto restored = session.restore_conversation(store, "bench");
        require(restored.has_value(), "restore failed: " + (restored ? std::string() : restored.error().message));
    });
    report.process = bench::sample_process_memory();
    std::error_code code;
    report.extra["file_bytes"] = std::to_string(std::filesystem::file_size(store.path_for("bench"), code));
    report.extra["messages_restored"] = std::to_string(session.session_entries());
    std::filesystem::remove_all(directory, code);
    return report;
}


// A declared, read-only tool with a typical schema, for pipeline overhead.
class EchoTool final : public core::ITool {
public:
    const core::ToolDefinition& definition() const noexcept override {
        static const core::ToolDefinition definition{
            "lookup", "Looks up a record",
            {{"type", "object"},
             {"properties", {{"id", {{"type", "string"}, {"maxLength", 64}}},
                             {"fields", {{"type", "array"}, {"items", {{"type", "string"}}}}},
                             {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 100}}}}},
             {"required", {"id"}},
             {"additionalProperties", false}},
            core::ToolPermissions(core::ToolPermission::read)};
        return definition;
    }
    core::ToolResult execute(const nlohmann::json&, const core::ToolContext&) override {
        return core::ToolResult::success(true);
    }
};

Report scenario_tool_pipeline_10k() {
    Report report{"tool_pipeline_10k",
                  "10,000 tool calls through execute_tool_call() (validation, schema, policy, "
                  "context) versus 10,000 direct ToolRegistry::execute() calls, for a read-only "
                  "tool with a 3-property schema. No network. Measured window = the pipeline calls."};
    core::ToolRegistry registry;
    require(registry.register_tool(std::make_shared<EchoTool>()), "register");
    const core::ToolCall call{.id = "call_1", .name = "lookup",
                              .arguments = {{"id", "record-42"}, {"fields", {"name", "email"}}, {"limit", 10}},
                              .argument_error = {}, .raw_arguments = {}};
    const core::ToolPolicy policy;
    const core::ToolExecutionOptions options{.policy = &policy};

    const auto direct_start = Clock::now();
    for (int i = 0; i < 10000; ++i)
        require(registry.execute(call.name, call.arguments).ok, "direct execute failed");
    const double direct = std::chrono::duration<double>(Clock::now() - direct_start).count();

    measure(report, [&] {
        for (int i = 0; i < 10000; ++i)
            require(core::execute_tool_call(registry, call, options).status == core::ToolCallStatus::completed,
                    "pipeline call failed");
    });
    report.process = bench::sample_process_memory();
    report.extra["pipeline_microseconds_per_call"] = std::to_string(report.seconds * 1e6 / 10000);
    report.extra["direct_microseconds_per_call"] = std::to_string(direct * 1e6 / 10000);
    report.extra["allocations_per_call"] = std::to_string(report.heap.allocations / 10000.0);
    return report;
}


// A model endpoint that is never called (selection only).
class IdleModel final : public core::IChatModel {
public:
    core::Result<core::ChatResponse> chat(const core::ChatRequest&, const core::StreamCallbacks&,
                                          std::stop_token) override {
        return core::ChatResponse{.message = core::ChatMessage::assistant_message("ok")};
    }
};

Report scenario_route_plan_1k() {
    Report report{"route_plan_1k",
                  "1,000 ModelRouter::plan() calls over 5 providers x 10 declared models with a policy "
                  "(preferred model, 2 fallbacks, tools and context-window requirements, provider priority, "
                  "automatic candidates). No network. Measured window = the 1,000 plans."};
    auto registry = std::make_shared<core::ProviderRegistry>();
    for (int p = 0; p < 5; ++p) {
        core::ProviderRegistration registration{.id = "provider-" + std::to_string(p),
                                                .model = std::make_shared<IdleModel>(),
                                                .location = p < 2 ? core::ModelLocation::local : core::ModelLocation::cloud};
        for (int m = 0; m < 10; ++m)
            registration.models.push_back({.id = "model-" + std::to_string(m),
                                           .context_window = static_cast<std::size_t>(8192 * (m + 1)),
                                           .supports_tools = m % 3 != 0});
        require(registry->add(std::move(registration)).has_value(), "add provider");
    }
    const core::ModelRouter router(registry);
    const core::RoutingPolicy policy{.preferred_model = core::ModelRef{"provider-1", "model-4"},
                                     .fallback_models = {{"provider-3", "model-7"}, {"provider-4", "model-2"}},
                                     .preferred_providers = {"provider-4"},
                                     .required_tools = true,
                                     .min_context_window = 16384,
                                     .allow_automatic_candidates = true};
    std::size_t candidates = 0;
    measure(report, [&] {
        for (int i = 0; i < 1000; ++i) {
            auto plan = router.plan(policy);
            require(plan.has_value(), "plan failed");
            candidates = plan->candidates.size();
        }
    });
    report.process = bench::sample_process_memory();
    report.extra["candidates"] = std::to_string(candidates);
    report.extra["microseconds_per_plan"] = std::to_string(report.seconds * 1e6 / 1000);
    report.extra["allocations_per_plan"] = std::to_string(report.heap.allocations / 1000.0);
    return report;
}

Report scenario_resource_probe() {
    Report report{"resource_probe",
                  "10 probe_system_resources() calls (memory, CPU, GPU enumeration). Measured window = the 10 calls."};
    core::SystemResources last;
    measure(report, [&] {
        for (int i = 0; i < 10; ++i)
            last = core::probe_system_resources();
    });
    report.process = bench::sample_process_memory();
    report.extra["milliseconds_per_probe"] = std::to_string(report.seconds * 1e3 / 10);
    report.extra["gpus"] = std::to_string(last.gpus.size());
    report.extra["memory_known"] = last.total_memory_bytes ? "true" : "false";
    return report;
}

const std::vector<std::pair<std::string, std::function<Report()>>>& scenarios() {
    static const std::vector<std::pair<std::string, std::function<Report()>>> list = {
        {"idle", scenario_idle},
        {"history_32k", scenario_history_32k},
        {"history_32k_retry", scenario_history_32k_retry},
        {"tool_output_1mb", scenario_tool_output_1mb},
        {"sse_10mb", scenario_sse_10mb},
        {"soak_100", scenario_soak_100},
        {"context_select_1000", scenario_context_select_1000},
        {"persist_200", scenario_persist_200},
        {"tool_pipeline_10k", scenario_tool_pipeline_10k},
        {"route_plan_1k", scenario_route_plan_1k},
        {"resource_probe", scenario_resource_probe},
    };
    return list;
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::string(argv[1]) == "--list") {
        for (const auto& [name, _] : scenarios())
            std::cout << name << "\n";
        return 0;
    }
    if (argc >= 2) {
        for (const auto& [name, run] : scenarios()) {
            if (name == argv[1]) {
                const auto report = run();
                print(report);
                return report.ok ? 0 : 1;
            }
        }
        std::cerr << "unknown scenario: " << argv[1] << " (use --list)\n";
        return 2;
    }
    // Run every scenario in a fresh process so OS peak counters are per scenario.
    int status = 0;
    for (const auto& [name, _] : scenarios()) {
        const std::string command = "\"\"" + std::string(argv[0]) + "\" " + name + "\"";
#if defined(_WIN32)
        const int code = std::system(command.c_str());
#else
        const int code = std::system(("\"" + std::string(argv[0]) + "\" " + name).c_str());
#endif
        if (code != 0)
            status = 1;
        std::cout << std::endl;
    }
    return status;
}
