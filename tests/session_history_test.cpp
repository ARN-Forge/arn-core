// Stage 3: AgentSession owns the conversation history and sends complete,
// stateless requests through built-in providers.

#include "arn/core/agent/agent_session.hpp"
#include "arn/core/provider/local_provider.hpp"
#include "arn/core/tool/tool_registry.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace {

using nlohmann::json;
namespace core = arn::core;
using core::ChatMessage;
using core::Role;

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

std::string sse(const json& chunk) { return "data: " + chunk.dump() + "\n\n"; }

json tool_call_chunk(const std::string& id, const std::string& name) {
    return {{"choices", {{{"delta", {{"tool_calls", {{{"index", 0}, {"id", id}, {"type", "function"},
                                                       {"function", {{"name", name}, {"arguments", "{}"}}}}}}}}}}}};
}

// Scripted OpenAI-compatible server. `reply` decides each answer from the
// request's messages; every request is recorded.
class Server {
public:
    using Reply = std::function<void(const json& messages, httplib::Response&)>;
    explicit Server(Reply reply) : reply_(std::move(reply)) {
        server_.Post("/v1/chat/completions", [this](const httplib::Request& req, httplib::Response& res) {
            const auto body = json::parse(req.body);
            {
                std::lock_guard lock(mutex);
                requests.push_back(body);
            }
            reply_(body["messages"], res);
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
    json last_messages() {
        std::lock_guard lock(mutex);
        return requests.back()["messages"];
    }
    std::mutex mutex;
    std::vector<json> requests;

private:
    Reply reply_;
    httplib::Server server_;
    int port_{0};
    std::thread thread_;
};

// Answers "echo:<last user text>" (or a fixed text after tool results).
void echo(const json& messages, httplib::Response& res) {
    const auto& last = messages.back();
    const std::string text = last["role"] == "user" ? "echo:" + last["content"].get<std::string>() : "after-tools";
    res.set_content(sse({{"choices", {{{"delta", {{"content", text}}}}}}}), "text/event-stream");
}

class CountingTool final : public core::ITool {
public:
    explicit CountingTool(std::string name) : definition_{std::move(name), "Counts", {{"type", "object"}}} {}
    const core::ToolDefinition& definition() const noexcept override { return definition_; }
    core::ToolResult execute(const json&, const core::ToolContext&) override {
        ++calls;
        return core::ToolResult::success({{"tool", definition_.name}, {"n", calls.load()}});
    }
    std::atomic<int> calls{0};

private:
    core::ToolDefinition definition_;
};

struct Fixture {
    explicit Fixture(Server::Reply reply, std::size_t max_entries = 40)
        : server(std::move(reply)),
          provider(core::ollama_config(server.endpoint()), "m"),
          session({.system_instruction = "S", .max_history_entries = max_entries}) {
        session.set_tools(tools);
        session.set_provider(&provider, "");
        session.select_model("m");
    }
    Server server;
    core::LocalInferenceProvider provider;
    std::shared_ptr<core::ToolRegistry> tools = std::make_shared<core::ToolRegistry>();
    core::AgentSession session;
};

// Every tool result directly follows the assistant message that requested it.
bool tool_pairs_complete(const std::vector<ChatMessage>& history) {
    for (std::size_t i = 0; i < history.size(); ++i) {
        if (history[i].role != Role::assistant || history[i].tool_calls.empty())
            continue;
        std::multiset<std::string> pending;
        for (const auto& call : history[i].tool_calls)
            pending.insert(call.id);
        std::size_t j = i + 1;
        for (; j < history.size() && history[j].role == Role::tool; ++j)
            if (!pending.erase(history[j].tool_call_id))
                return false;
        if (!pending.empty())
            return false;
    }
    for (std::size_t i = 0; i < history.size(); ++i)
        if (history[i].role == Role::tool &&
            (i == 0 || (history[i - 1].role != Role::tool && history[i - 1].tool_calls.empty())))
            return false;
    return true;
}

void test_history_is_session_owned() {
    Fixture f(echo);
    auto first = f.session.send("one");
    check(first && *first == "echo:one", "first prompt");
    auto second = f.session.send("two");
    check(second && *second == "echo:two", "second prompt");

    const auto history = f.session.history();
    check(history.size() == 4 && history[0].text == "one" && history[1].text == "echo:one" &&
              history[2].text == "two" && history[3].role == Role::assistant,
          "session history holds both turns");
    check(f.session.session_entries() == 4, "session_entries counts session messages");
    check(f.provider.session_entries() == 0, "the provider kept nothing");
    const auto sent = f.server.last_messages();
    check(sent.size() == 4 && sent[0] == json{{"role", "system"}, {"content", "S"}} && sent[3]["content"] == "two",
          "each request carries system + the complete history");

    f.session.set_system_instruction("S2");
    check(f.session.send("three").has_value(), "third prompt");
    check(f.server.last_messages()[0]["content"] == "S2", "a changed system instruction applies to the next turn");
    check(f.session.history().front().role == Role::user, "the system instruction is not part of history()");

    f.session.reset_session();
    check(f.session.history().empty() && f.session.session_entries() == 0, "reset clears the history");
}

void test_tool_round_trips() {
    Fixture f([](const json& messages, httplib::Response& res) {
        // Two consecutive tool rounds, then an answer.
        int tool_results = 0;
        for (const auto& m : messages)
            tool_results += m["role"] == "tool" ? 1 : 0;
        if (tool_results == 0)
            res.set_content(sse(tool_call_chunk("c1", "alpha")), "text/event-stream");
        else if (tool_results == 1)
            res.set_content(sse(tool_call_chunk("c2", "beta")), "text/event-stream");
        else
            res.set_content(sse({{"choices", {{{"delta", {{"content", "done"}}}}}}}), "text/event-stream");
    });
    auto alpha = std::make_shared<CountingTool>("alpha");
    auto beta = std::make_shared<CountingTool>("beta");
    f.tools->register_tool(alpha);
    f.tools->register_tool(beta);
    auto result = f.session.send("go");
    check(result && *result == "done", "tool rounds: final answer");
    check(alpha->calls == 1 && beta->calls == 1, "tool rounds: each tool ran once");
    const auto history = f.session.history();
    check(history.size() == 6, "tool rounds: user, call, result, call, result, answer");
    check(history[1].tool_calls[0].id == "c1" && history[2].tool_call_id == "c1" &&
              history[3].tool_calls[0].id == "c2" && history[4].tool_call_id == "c2",
          "tool rounds: ids preserved in history");
    check(history[2].tool_result["tool"] == "alpha", "tool rounds: result stored as JSON");
    check(tool_pairs_complete(history), "tool rounds: calls and results stay paired");
}

void test_failures_do_not_corrupt_history() {
    std::atomic<bool> fail_next{false};
    Fixture f([&](const json& messages, httplib::Response& res) {
        if (fail_next) {
            res.status = 400;
            res.set_content(R"({"error":{"message":"bad request"}})", "application/json");
            return;
        }
        echo(messages, res);
    });
    check(f.session.send("one").has_value(), "baseline turn");
    const auto before = f.session.history();

    fail_next = true;
    auto failed = f.session.send("two");
    check(!failed && failed.error().code == core::ErrorCode::invalid_request, "failed turn reported");
    check(f.session.history().size() == before.size(), "failed turn: history unchanged");

    // A failure after a tool already ran also rolls the whole prompt back.
    fail_next = false;
    Fixture g([&](const json& messages, httplib::Response& res) {
        if (messages.back()["role"] == "tool") {
            res.status = 500;
            res.set_content(R"({"error":{"message":"boom"}})", "application/json");
            return;
        }
        res.set_content(sse(tool_call_chunk("c1", "alpha")), "text/event-stream");
    });
    g.tools->register_tool(std::make_shared<CountingTool>("alpha"));
    auto mid = g.session.send("go");
    check(!mid && mid.error().code == core::ErrorCode::provider_error, "failure after a tool call");
    check(g.session.history().empty(), "failure after a tool call: no dangling tool call kept");

    // Cancellation behaves the same.
    std::stop_source stop;
    stop.request_stop();
    auto canceled = f.session.send("three", {}, stop.get_token());
    check(!canceled && canceled.error().code == core::ErrorCode::canceled, "canceled turn");
    check(f.session.history().size() == before.size(), "canceled turn: history unchanged");

    // The next prompt still works and sends a consistent history.
    check(f.session.send("four").has_value(), "turn after failures");
    check(f.session.history().size() == before.size() + 2, "turn after failures appended normally");
}

void test_independent_sessions_share_a_provider() {
    Server server(echo);
    core::LocalInferenceProvider provider(core::ollama_config(server.endpoint()), "m");
    core::AgentSession a;
    core::AgentSession b;
    for (auto* session : {&a, &b}) {
        session->set_provider(&provider, "");
        session->select_model("m");
    }
    check(a.send("from-a").has_value() && b.send("from-b").has_value() && a.send("again-a").has_value(),
          "interleaved prompts");
    check(a.history().size() == 4 && b.history().size() == 2, "each session has its own history");
    check(server.last_messages().size() == 3 && server.last_messages()[0]["content"] == "from-a",
          "a stateless provider serves both sessions without mixing them");
    for (const auto& message : a.history())
        check(message.text.find("from-b") == std::string::npos, "no messages leak between sessions");
}

void test_trimming_keeps_complete_turns() {
    Fixture f(
        [](const json& messages, httplib::Response& res) {
            if (messages.back()["role"] == "user")
                res.set_content(sse(tool_call_chunk("c" + std::to_string(messages.size()), "alpha")),
                                "text/event-stream");
            else
                res.set_content(sse({{"choices", {{{"delta", {{"content", "ok"}}}}}}}), "text/event-stream");
        },
        /*max_entries=*/7);
    f.tools->register_tool(std::make_shared<CountingTool>("alpha"));
    for (int i = 0; i < 6; ++i) {
        check(f.session.send("q" + std::to_string(i)).has_value(), "trim: prompt");
        const auto history = f.session.history();
        check(tool_pairs_complete(history), "trim: history stays consistent");
        check(history.front().role == Role::user, "trim: history starts at a user prompt");
    }
    // 7 entries including the system slot -> at most one complete 4-message turn kept before a new one.
    std::lock_guard lock(f.server.mutex);
    for (const auto& request : f.server.requests) {
        const auto& messages = request["messages"];
        check(messages[0]["role"] == "system" && messages[1]["role"] == "user", "trim: every request well-formed");
    }
}

void test_session_generation_settings() {
    Fixture f(echo);
    check(f.session.send("a").has_value(), "default settings");
    check(!f.server.requests.back().contains("max_tokens"), "no settings sent by default");
    check(f.session.set_generation_settings(core::GenerationSettings{.max_tokens = 64, .temperature = 0.1}).has_value(),
          "set session settings");
    check(f.session.send("b").has_value(), "prompt with settings");
    check(f.server.requests.back()["max_tokens"] == 64 && f.server.requests.back()["temperature"] == 0.1,
          "session settings sent with the request");
    auto invalid = f.session.set_generation_settings(core::GenerationSettings{.max_tokens = {}, .temperature = 5.0});
    check(!invalid && invalid.error().code == core::ErrorCode::invalid_argument, "invalid settings rejected");
    check(f.session.config().generation->max_tokens == 64, "previous settings kept");
    check(f.session.set_generation_settings(std::nullopt).has_value() && !f.session.config().generation,
          "settings cleared");
}

void test_old_prompt_api_uses_session_history() {
    Fixture f(echo);
    const auto result = f.session.prompt("legacy entry point");
    check(result.ok && result.message == "echo:legacy entry point", "prompt() still works");
    check(f.session.history().size() == 2, "prompt() also records into the session history");
}

} // namespace

int main() {
    try {
        test_history_is_session_owned();
        test_tool_round_trips();
        test_failures_do_not_corrupt_history();
        test_independent_sessions_share_a_provider();
        test_trimming_keeps_complete_turns();
        test_session_generation_settings();
        test_old_prompt_api_uses_session_history();
        std::cout << "All session history tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "session history test failed: " << error.what() << '\n';
        return 1;
    }
}
