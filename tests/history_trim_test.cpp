// Regression tests for conversation-history trimming (ARN Core 2.0 Stage 0).
//
// Invariant under test: trimming never separates an assistant tool-call message
// from its tool results, never leaves a tool result without its call, never
// removes the leading system message, and respects the entry limit whenever
// that is possible without breaking the invariant.

#include "arn/core/agent/agent_session.hpp"
#include "arn/core/provider/deepseek_provider.hpp"
#include "arn/core/provider/gemini_provider.hpp"
#include "arn/core/provider/openai_provider.hpp"
#include "arn/core/tool/tool_registry.hpp"
#include "providers/provider_utils.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

using nlohmann::json;
namespace detail = arn::core::detail;

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

// ---- OpenAI-style message helpers ------------------------------------------

json sys() { return {{"role", "system"}, {"content", "S"}}; }
json user(const std::string& text) { return {{"role", "user"}, {"content", text}}; }
json assistant(const std::string& text) { return {{"role", "assistant"}, {"content", text}}; }
json assistant_calls(std::initializer_list<std::string> ids) {
    json calls = json::array();
    for (const auto& id : ids)
        calls.push_back({{"id", id}, {"type", "function"},
                         {"function", {{"name", "f"}, {"arguments", "{}"}}}});
    return {{"role", "assistant"}, {"content", nullptr}, {"tool_calls", calls}};
}
json tool(const std::string& id) {
    return {{"role", "tool"}, {"tool_call_id", id}, {"content", "r"}};
}

// Every tool message belongs to the nearest preceding assistant tool-call
// message, and every tool call has its result before the next non-tool message.
bool openai_valid(const json& messages) {
    std::set<std::string> open;
    bool in_block = false;
    for (std::size_t i = 0; i < messages.size(); ++i) {
        const auto& m = messages[i];
        const auto role = m.value("role", "");
        if (role == "system" && i != 0)
            return false;
        if (role == "tool") {
            if (!in_block || !open.erase(m.value("tool_call_id", "")))
                return false;
            continue;
        }
        if (in_block && !open.empty())
            return false;
        in_block = false;
        open.clear();
        if (role == "assistant" && m.contains("tool_calls")) {
            in_block = true;
            for (const auto& c : m["tool_calls"])
                open.insert(c.value("id", ""));
        }
    }
    return open.empty();
}

// After an optional system message, the history starts with a user prompt.
bool starts_with_prompt(const json& messages) {
    std::size_t i = (!messages.empty() && messages[0].value("role", "") == "system") ? 1 : 0;
    return i == messages.size() || messages[i].value("role", "") == "user";
}

// ---- Gemini content helpers ------------------------------------------------

json g_user(const std::string& text) { return {{"role", "user"}, {"parts", {{{"text", text}}}}}; }
json g_model(const std::string& text) { return {{"role", "model"}, {"parts", {{{"text", text}}}}}; }
json g_call(int count) {
    json parts = json::array();
    for (int i = 0; i < count; ++i)
        parts.push_back({{"functionCall", {{"name", "f"}, {"args", json::object()}}}});
    return {{"role", "model"}, {"parts", parts}};
}
json g_response(int count) {
    json parts = json::array();
    for (int i = 0; i < count; ++i)
        parts.push_back({{"functionResponse", {{"name", "f"}, {"response", {{"ok", true}}}}}});
    return {{"role", "user"}, {"parts", parts}};
}

bool has_part(const json& content, const char* key) {
    if (!content.contains("parts") || !content["parts"].is_array())
        return false;
    for (const auto& part : content["parts"])
        if (part.is_object() && part.contains(key))
            return true;
    return false;
}

bool gemini_valid(const json& contents) {
    bool expecting_response = false;
    for (std::size_t i = 0; i < contents.size(); ++i) {
        const auto& c = contents[i];
        const bool response = has_part(c, "functionResponse");
        if (response != expecting_response)
            return false;
        expecting_response = has_part(c, "functionCall");
    }
    // The history may not start with a function response or end with an open call.
    return !expecting_response &&
           (contents.empty() || !has_part(contents[0], "functionResponse"));
}

// ---- Unit tests: OpenAI-style trimming --------------------------------------

void test_normal_history() {
    json h = json::array({sys()});
    for (int i = 0; i < 10; ++i) {
        h.push_back(user("u" + std::to_string(i)));
        h.push_back(assistant("a" + std::to_string(i)));
    }
    detail::trim_openai_history(h, 7);
    check(h.size() == 7, "normal: trimmed to the limit");
    check(h[0] == sys(), "normal: system kept");
    check(h[1] == user("u7"), "normal: oldest whole pairs removed");
    check(h.back() == assistant("a9"), "normal: newest kept");

    json short_history = json::array({sys(), user("u"), assistant("a")});
    const json before = short_history;
    detail::trim_openai_history(short_history, 40);
    check(short_history == before, "normal: history under the limit is unchanged");
}

void test_tool_call_followed_by_result() {
    json h = json::array({sys(), user("u1"), assistant_calls({"c1"}), tool("c1"),
                          assistant("a1"), user("u2"), assistant("a2")});
    for (std::size_t limit = 7; limit-- > 0;) {
        json copy = h;
        detail::trim_openai_history(copy, limit);
        check(openai_valid(copy), "tool pair: valid at limit " + std::to_string(limit));
        check(starts_with_prompt(copy), "tool pair: starts with a prompt at limit " +
                                            std::to_string(limit));
        check(copy.size() <= std::max<std::size_t>(limit, 1),
              "tool pair: limit respected at " + std::to_string(limit));
        check(copy[0] == sys(), "tool pair: system kept");
    }
}

void test_multiple_tool_calls_in_one_message() {
    json h = json::array({sys(), user("u1"), assistant_calls({"a", "b", "c"}), tool("a"),
                          tool("b"), tool("c"), assistant("final")});
    for (std::size_t limit = 7; limit-- > 0;) {
        json copy = h;
        detail::trim_openai_history(copy, limit);
        check(openai_valid(copy), "multi: valid at limit " + std::to_string(limit));
        check(copy.size() <= std::max<std::size_t>(limit, 1), "multi: limit respected");
    }
    json copy = h;
    detail::trim_openai_history(copy, 6);
    check(copy == json::array({sys(), user("u1"), assistant("final")}),
          "multi: the whole tool block is dropped, the question and answer are kept");
}

void test_oldest_messages_are_tool_interactions() {
    json h = json::array({user("u1"), assistant_calls({"x"}), tool("x"), assistant("a1"),
                          user("u2"), assistant_calls({"y"}), tool("y"), assistant("a2"),
                          user("u3"), assistant("a3")});
    for (std::size_t limit = 10; limit-- > 0;) {
        json copy = h;
        detail::trim_openai_history(copy, limit);
        check(openai_valid(copy), "oldest: valid at limit " + std::to_string(limit));
        check(starts_with_prompt(copy), "oldest: starts with a prompt");
        check(copy.size() <= limit, "oldest: limit respected at " + std::to_string(limit));
    }
    json copy = h;
    detail::trim_openai_history(copy, 6);
    check(copy.size() == 6 && copy[0] == user("u2"), "oldest: whole first turn removed");
}

void test_history_that_cannot_fit() {
    const json turn = json::array({sys(), user("u1"), assistant_calls({"a"}), tool("a"),
                                   assistant_calls({"b"}), tool("b"), assistant("final")});
    json copy = turn;
    detail::trim_openai_history(copy, 3);
    check(copy == json::array({sys(), user("u1"), assistant("final")}),
          "cannot fit: oldest tool rounds inside the only turn are removed as units");

    copy = turn;
    detail::trim_openai_history(copy, 2);
    check(copy == json::array({sys()}),
          "cannot fit: a turn that cannot keep a complete response is removed entirely");

    copy = turn;
    detail::trim_openai_history(copy, 0);
    check(copy == json::array({sys()}), "cannot fit: the system message is never removed");

    json no_system = json::array({user("u"), assistant_calls({"a"}), tool("a")});
    detail::trim_openai_history(no_system, 0);
    check(no_system.empty(), "cannot fit: limit 0 without system message empties history");

    // A single tool block larger than the limit is never split.
    json big = json::array({user("u"), assistant_calls({"1", "2", "3", "4"}), tool("1"),
                            tool("2"), tool("3"), tool("4"), assistant("done")});
    detail::trim_openai_history(big, 4);
    check(openai_valid(big) && big.size() <= 4, "cannot fit: oversized tool block not split");
}

void test_incomplete_trailing_tool_call_is_repaired() {
    // AgentSession leaves this shape behind when a prompt stops after the model
    // requested tools (cancellation, max_tool_rounds). Sending it again is
    // rejected by OpenAI-compatible APIs, so trimming drops the open block.
    json h = json::array({sys(), user("u1"), assistant("a1"), user("u2"),
                          assistant_calls({"p", "q"}), tool("p")});
    detail::trim_openai_history(h, 40);
    check(h == json::array({sys(), user("u1"), assistant("a1"), user("u2")}),
          "repair: incomplete tool-call block removed");

    json orphan = json::array({tool("zz"), user("u"), assistant("a")});
    detail::trim_openai_history(orphan, 40);
    check(orphan == json::array({user("u"), assistant("a")}),
          "repair: a leading orphan tool result is removed");
}

// ---- Unit tests: Gemini trimming --------------------------------------------

void test_gemini_trimming() {
    json h = json::array({g_user("u1"), g_call(2), g_response(2), g_model("a1"),
                          g_user("u2"), g_call(1), g_response(1), g_model("a2"),
                          g_user("u3"), g_model("a3")});
    for (std::size_t limit = 10; limit-- > 0;) {
        json copy = h;
        detail::trim_gemini_history(copy, limit);
        check(gemini_valid(copy), "gemini: valid at limit " + std::to_string(limit));
        check(copy.size() <= limit, "gemini: limit respected at " + std::to_string(limit));
        check(copy.empty() || copy[0].value("role", "") == "user", "gemini: starts with user");
    }
    json copy = h;
    detail::trim_gemini_history(copy, 6);
    check(copy.size() == 6 && copy[0] == g_user("u2"), "gemini: whole oldest turn removed");

    json open = json::array({g_user("u1"), g_model("a1"), g_user("u2"), g_call(1)});
    detail::trim_gemini_history(open, 40);
    check(open == json::array({g_user("u1"), g_model("a1"), g_user("u2")}),
          "gemini: open function call removed");
}

// ---- Integration: providers + AgentSession against a validating server ------

class ValidatingServer {
public:
    enum class Wire { openai, gemini };
    ValidatingServer(Wire wire, bool always_call_tools) : wire_(wire), always_(always_call_tools) {
        const auto handler = [this](const httplib::Request& req, httplib::Response& res) {
            ++requests;
            const auto body = json::parse(req.body);
            if (wire_ == Wire::openai) {
                const auto& messages = body.at("messages");
                if (!openai_valid(messages) || !starts_with_prompt(messages))
                    ++invalid;
                const bool reply_tool = always_ || messages.back().value("role", "") == "user";
                const std::string id = "call_" + std::to_string(requests.load());
                const json delta = reply_tool
                    ? json{{"tool_calls", {{{"index", 0}, {"id", id}, {"type", "function"},
                                            {"function", {{"name", "echo"}, {"arguments", "{}"}}}}}}}
                    : json{{"content", "done"}};
                res.set_content("data: " + json{{"choices", {{{"delta", delta}}}}}.dump() +
                                    "\n\ndata: [DONE]\n\n",
                                "text/event-stream");
            } else {
                const auto& contents = body.at("contents");
                if (!gemini_valid(contents))
                    ++invalid;
                const bool reply_tool =
                    always_ || !has_part(contents.back(), "functionResponse");
                const json part = reply_tool
                    ? json{{"functionCall", {{"name", "echo"}, {"args", json::object()}}}}
                    : json{{"text", "done"}};
                res.set_content(
                    "data: " +
                        json{{"candidates", {{{"content", {{"role", "model"}, {"parts", {part}}}}}}}}
                            .dump() +
                        "\n\n",
                    "text/event-stream");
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
    ~ValidatingServer() {
        server_.stop();
        thread_.join();
    }
    std::string endpoint() const { return "http://127.0.0.1:" + std::to_string(port_); }
    std::atomic<int> requests{0};
    std::atomic<int> invalid{0};

private:
    Wire wire_;
    bool always_;
    httplib::Server server_;
    int port_{0};
    std::thread thread_;
};

class TestOpenAiProvider final : public arn::core::OpenAiCompatibleProvider {
public:
    explicit TestOpenAiProvider(std::string endpoint)
        : OpenAiCompatibleProvider({.endpoint = std::move(endpoint), .api_path_prefix = "/v1"}) {}
    arn::core::ProviderType type() const noexcept override { return arn::core::ProviderType::custom; }
    std::string_view name() const noexcept override { return "Test"; }
    std::string preferred_model(const std::vector<std::string>&) const override { return "m"; }
};

class EchoTool final : public arn::core::ITool {
public:
    const arn::core::ToolDefinition& definition() const noexcept override {
        static const arn::core::ToolDefinition def{"echo", "Echo", {{"type", "object"}}};
        return def;
    }
    arn::core::ToolResult execute(const json&, const arn::core::ToolContext&) override {
        return arn::core::ToolResult::success(json{{"ok", true}});
    }
};

void run_session(arn::core::IModelProvider& provider, ValidatingServer& server,
                 const std::string& name, std::size_t max_entries, int max_rounds, int prompts,
                 bool expect_ok) {
    auto tools = std::make_shared<arn::core::ToolRegistry>();
    tools->register_tool(std::make_shared<EchoTool>());
    arn::core::AgentSession session({.system_instruction = "S",
                                     .max_tool_rounds = max_rounds,
                                     .max_history_entries = max_entries});
    session.set_tools(tools);
    session.set_provider(&provider, "key");
    session.select_model("m");
    for (int i = 0; i < prompts; ++i) {
        const auto result = session.prompt("question " + std::to_string(i));
        check(result.ok == expect_ok, name + ": prompt " + std::to_string(i) + " result: " +
                                          result.message);
    }
    check(server.invalid.load() == 0,
          name + ": server received " + std::to_string(server.invalid.load()) +
              " request(s) with a broken tool-call history");
}

void test_providers_never_send_split_history() {
    {
        ValidatingServer server(ValidatingServer::Wire::openai, false);
        TestOpenAiProvider provider(server.endpoint());
        run_session(provider, server, "openai-compatible", 7, 12, 20, true);
    }
    {
        ValidatingServer server(ValidatingServer::Wire::openai, false);
        arn::core::DeepSeekProvider provider(server.endpoint());
        run_session(provider, server, "deepseek", 7, 12, 20, true);
    }
    {
        ValidatingServer server(ValidatingServer::Wire::gemini, false);
        arn::core::GeminiProvider provider(server.endpoint());
        run_session(provider, server, "gemini", 6, 12, 20, true);
    }
    // A model that never stops calling tools hits max_tool_rounds and leaves an
    // open tool-call block; the next prompt must still send a valid history.
    {
        ValidatingServer server(ValidatingServer::Wire::openai, true);
        TestOpenAiProvider provider(server.endpoint());
        run_session(provider, server, "openai max rounds", 40, 2, 3, false);
    }
    {
        ValidatingServer server(ValidatingServer::Wire::gemini, true);
        arn::core::GeminiProvider provider(server.endpoint());
        run_session(provider, server, "gemini max rounds", 40, 2, 3, false);
    }
}

} // namespace

int main() {
    try {
        test_normal_history();
        test_tool_call_followed_by_result();
        test_multiple_tool_calls_in_one_message();
        test_oldest_messages_are_tool_interactions();
        test_history_that_cannot_fit();
        test_incomplete_trailing_tool_call_is_repaired();
        test_gemini_trimming();
        test_providers_never_send_split_history();
        std::cout << "All history trimming tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "history trim test failed: " << error.what() << '\n';
        return 1;
    }
}
