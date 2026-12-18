// Stage 2: std::stop_token cancellation through AgentSession::send(),
// AgentRuntime::execute() and ToolContext::stop_token.

#include "arn/core/agent/agent_runtime.hpp"
#include "arn/core/agent/agent_session.hpp"
#include "arn/core/provider/local_provider.hpp"
#include "arn/core/tool/tool_registry.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>

namespace {

using namespace std::chrono_literals;
namespace core = arn::core;
using Clock = std::chrono::steady_clock;

// Fails fast: blocked futures must not hang the test during unwinding.
void check(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "cancellation test failed: " << message << std::endl;
        std::quick_exit(1);
    }
}

const std::string token_chunk = "data: {\"choices\":[{\"delta\":{\"content\":\"tok \"}}]}\n\n";

class Server {
public:
    using Handler = std::function<void(const httplib::Request&, httplib::Response&)>;
    explicit Server(Handler handler) {
        server_.Post("/v1/chat/completions", [this, handler](const httplib::Request& req, httplib::Response& res) {
            ++requests;
            handler(req, res);
        });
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

// First chunk at once; then either keeps sending tokens or goes silent.
Server::Handler streaming(bool keep_streaming, std::atomic<bool>& first_sent) {
    return [keep_streaming, &first_sent](const httplib::Request&, httplib::Response& res) {
        res.set_chunked_content_provider(
            "text/event-stream", [keep_streaming, &first_sent](std::size_t offset, httplib::DataSink& sink) {
                if (offset == 0) {
                    first_sent = true;
                    return sink.write(token_chunk.data(), token_chunk.size());
                }
                std::this_thread::sleep_for(20ms);
                if (keep_streaming)
                    return sink.write(token_chunk.data(), token_chunk.size());
                return sink.is_writable();
            });
    };
}

void wait_for(const std::atomic<bool>& flag) {
    const auto deadline = Clock::now() + 5s;
    while (!flag && Clock::now() < deadline)
        std::this_thread::sleep_for(2ms);
    check(flag.load(), "timed out waiting for the server");
}

struct SessionUnderTest {
    explicit SessionUnderTest(const std::string& endpoint)
        : provider(core::ollama_config(endpoint), "m") {
        session.set_tools(std::make_shared<core::ToolRegistry>());
        session.set_provider(&provider, "");
        session.select_model("m");
    }
    core::LocalInferenceProvider provider;
    core::AgentSession session;
};

void expect_canceled_promptly(const core::Result<std::string>& result, Clock::time_point stopped,
                              const std::string& name) {
    const auto elapsed = Clock::now() - stopped;
    check(!result, name + ": expected a failure");
    check(result.error().code == core::ErrorCode::canceled, name + ": code is canceled, got " +
                                                                std::string(core::to_string(result.error().code)));
    check(!result.error().retryable, name + ": cancellation is not retryable");
    check(elapsed < 3s, name + ": did not return promptly");
}

void test_cancel_while_streaming() {
    std::atomic<bool> first{false};
    Server server(streaming(true, first));
    SessionUnderTest s(server.endpoint());
    std::stop_source stop;
    std::string streamed;
    auto running = std::async(std::launch::async, [&] {
        return s.session.send("hi", {.on_text = [&](std::string_view d) { streamed += d; }}, stop.get_token());
    });
    wait_for(first);
    std::this_thread::sleep_for(50ms);
    const auto stopped = Clock::now();
    stop.request_stop();
    expect_canceled_promptly(running.get(), stopped, "streaming");
    check(streamed.starts_with("tok "), "streaming: partial text delivered");
    check(server.requests == 1, "streaming: not retried");
}

void test_cancel_while_silent() {
    // A model still processing a long prompt sends nothing. stop_token must
    // wake the blocked read on every platform (Linux included).
    std::atomic<bool> first{false};
    Server server(streaming(false, first));
    SessionUnderTest s(server.endpoint());
    std::stop_source stop;
    auto running = std::async(std::launch::async, [&] { return s.session.send("hi", {}, stop.get_token()); });
    wait_for(first);
    std::this_thread::sleep_for(100ms);
    const auto stopped = Clock::now();
    stop.request_stop();
    expect_canceled_promptly(running.get(), stopped, "silent");
    check(server.requests == 1, "silent: not retried");
}

void test_cancel_during_retry_backoff() {
    std::atomic<bool> first{false};
    Server server([&](const httplib::Request&, httplib::Response& res) {
        first = true;
        res.status = 503;
        res.set_header("Retry-After", "30"); // a 30 s backoff before the next attempt
        res.set_content(R"({"error":{"message":"Loading model"}})", "application/json");
    });
    SessionUnderTest s(server.endpoint());
    std::stop_source stop;
    auto running = std::async(std::launch::async, [&] { return s.session.send("hi", {}, stop.get_token()); });
    wait_for(first);
    std::this_thread::sleep_for(200ms);
    const auto stopped = Clock::now();
    stop.request_stop();
    expect_canceled_promptly(running.get(), stopped, "retry backoff");
    check(server.requests == 1, "retry backoff: no further attempt after cancellation");
}

void test_stop_before_send() {
    std::atomic<bool> first{false};
    Server server(streaming(true, first));
    SessionUnderTest s(server.endpoint());
    std::stop_source stop;
    stop.request_stop();
    const auto result = s.session.send("hi", {}, stop.get_token());
    check(!result && result.error().code == core::ErrorCode::canceled, "pre-stopped: canceled");
    check(server.requests == 0, "pre-stopped: no request sent");
    check(s.session.session_entries() == 0, "pre-stopped: history untouched");
}

void test_stop_from_inside_callback() {
    std::atomic<bool> first{false};
    Server server(streaming(true, first));
    SessionUnderTest s(server.endpoint());
    std::stop_source stop;
    auto running = std::async(std::launch::async, [&] {
        return s.session.send("hi", {.on_text = [&](std::string_view) { stop.request_stop(); }},
                              stop.get_token());
    });
    check(running.wait_for(5s) == std::future_status::ready, "stop inside callback deadlocked");
    const auto result = running.get();
    check(!result && result.error().code == core::ErrorCode::canceled, "stop inside callback: canceled");
}

// A tool that blocks until its stop token fires (or 10 s pass).
class WaitingTool final : public core::ITool {
public:
    const core::ToolDefinition& definition() const noexcept override {
        static const core::ToolDefinition def{"wait", "Waits", {{"type", "object"}}};
        return def;
    }
    core::ToolResult execute(const nlohmann::json&, const core::ToolContext& context) override {
        std::mutex mutex;
        std::condition_variable cv;
        bool stopped = false;
        std::stop_callback on_stop(context.stop_token, [&] {
            std::lock_guard lock(mutex);
            stopped = true;
            cv.notify_all();
        });
        started = true;
        std::unique_lock lock(mutex);
        saw_stop = cv.wait_for(lock, 10s, [&] { return stopped; });
        return core::ToolResult::success("interrupted");
    }
    std::atomic<bool> started{false};
    std::atomic<bool> saw_stop{false};
};

void test_cancel_during_tool() {
    Server server([](const httplib::Request&, httplib::Response& res) {
        res.set_content("data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c1\","
                        "\"type\":\"function\",\"function\":{\"name\":\"wait\",\"arguments\":\"{}\"}}]}}]}\n\n"
                        "data: [DONE]\n\n",
                        "text/event-stream");
    });
    SessionUnderTest s(server.endpoint());
    auto tool = std::make_shared<WaitingTool>();
    auto tools = std::make_shared<core::ToolRegistry>();
    tools->register_tool(tool);
    s.session.set_tools(tools);
    std::stop_source stop;
    auto running = std::async(std::launch::async, [&] { return s.session.send("hi", {}, stop.get_token()); });
    wait_for(tool->started);
    const auto stopped = Clock::now();
    stop.request_stop();
    expect_canceled_promptly(running.get(), stopped, "tool");
    check(tool->saw_stop, "tool: ToolContext::stop_token fired");
    check(server.requests == 1, "tool: the tool result was not sent after cancellation");
}

void test_independent_sessions() {
    std::atomic<bool> first_a{false};
    std::atomic<bool> first_b{false};
    std::atomic<bool> release_b{false};
    Server a(streaming(false, first_a));
    Server b([&](const httplib::Request&, httplib::Response& res) {
        res.set_chunked_content_provider("text/event-stream", [&](std::size_t offset, httplib::DataSink& sink) {
            if (offset == 0) {
                first_b = true;
                return sink.write(token_chunk.data(), token_chunk.size());
            }
            while (!release_b)
                std::this_thread::sleep_for(5ms);
            const std::string done = "data: {\"choices\":[{\"delta\":{\"content\":\"done\"}}]}\n\ndata: [DONE]\n\n";
            sink.write(done.data(), done.size());
            sink.done();
            return true;
        });
    });
    SessionUnderTest sa(a.endpoint());
    SessionUnderTest sb(b.endpoint());
    std::stop_source stop_a;
    std::stop_source stop_b;
    auto running_a = std::async(std::launch::async, [&] { return sa.session.send("hi", {}, stop_a.get_token()); });
    auto running_b = std::async(std::launch::async, [&] { return sb.session.send("hi", {}, stop_b.get_token()); });
    wait_for(first_a);
    wait_for(first_b);
    stop_a.request_stop();
    const auto result_a = running_a.get();
    check(!result_a && result_a.error().code == core::ErrorCode::canceled, "independent: A canceled");
    check(running_b.wait_for(200ms) == std::future_status::timeout, "independent: B kept running");
    release_b = true;
    const auto result_b = running_b.get();
    check(result_b && *result_b == "tok done", "independent: B completed normally");
}

void test_cancellation_is_not_a_network_error() {
    // A refused connection is a network error, distinguishable from cancellation.
    httplib::Server probe;
    const int port = probe.bind_to_any_port("127.0.0.1");
    std::thread loop([&] { probe.listen_after_bind(); });
    probe.wait_until_ready();
    probe.stop();
    loop.join();
    SessionUnderTest s("http://127.0.0.1:" + std::to_string(port));
    const auto result = s.session.send("hi");
    check(!result && result.error().code == core::ErrorCode::network && result.error().retryable,
          "closed port: network error, got " + std::string(core::to_string(result.error().code)));
}

void test_runtime_stop_token() {
    std::atomic<bool> first{false};
    Server server(streaming(false, first));
    core::AgentRuntime runtime(std::make_unique<core::LocalInferenceProvider>(
                                   core::ollama_config(server.endpoint()), "m"),
                               "", "m");
    core::AgentContext context;
    context.profile.id = "agent";
    context.task.id = "t";
    context.task.objective = "o";
    context.task.working_directory = ".";
    std::stop_source stop;
    auto running = std::async(std::launch::async, [&] { return runtime.execute(context, {}, {}, stop.get_token()); });
    wait_for(first);
    const auto stopped = Clock::now();
    stop.request_stop();
    const auto result = running.get();
    check(result.status == core::AgentStatus::cancelled, "runtime: cancelled status");
    check(Clock::now() - stopped < 3s, "runtime: returned promptly");
}

} // namespace

int main() {
    test_cancel_while_streaming();
    test_cancel_while_silent();
    test_cancel_during_retry_backoff();
    test_stop_before_send();
    test_stop_from_inside_callback();
    test_cancel_during_tool();
    test_independent_sessions();
    test_cancellation_is_not_a_network_error();
    test_runtime_stop_token();
    std::cout << "All cancellation tests passed.\n";
    return 0;
}
