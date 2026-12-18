// Stage 3: provider-neutral messages and the stateless IChatModel interface,
// with request/response mapping for every built-in provider.

#include "arn/core/model/chat_model.hpp"
#include "arn/core/provider/deepseek_provider.hpp"
#include "arn/core/provider/gemini_provider.hpp"
#include "arn/core/provider/local_provider.hpp"
#include "providers/provider_utils.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <functional>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace {

using nlohmann::json;
namespace core = arn::core;
namespace detail = arn::core::detail;
using core::ChatMessage;

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

class Server {
public:
    using Handler = std::function<void(const json& body, httplib::Response&)>;
    explicit Server(Handler handler) : handler_(std::move(handler)) {
        const auto wrapped = [this](const httplib::Request& req, httplib::Response& res) {
            const auto body = json::parse(req.body, nullptr, false);
            {
                std::lock_guard lock(mutex);
                bodies.push_back(body);
                paths.push_back(req.path);
            }
            handler_(body, res);
        };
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
    json last() {
        std::lock_guard lock(mutex);
        check(!bodies.empty(), "no request");
        return bodies.back();
    }
    std::size_t count() {
        std::lock_guard lock(mutex);
        return bodies.size();
    }
    std::mutex mutex;
    std::vector<json> bodies;
    std::vector<std::string> paths;

private:
    Handler handler_;
    httplib::Server server_;
    int port_{0};
    std::thread thread_;
};

std::string sse(const json& chunk) { return "data: " + chunk.dump() + "\n\n"; }

// ---- Message model ---------------------------------------------------------------------

std::vector<ChatMessage> sample_conversation() {
    return {
        ChatMessage::system_message("Be brief."),
        ChatMessage::user_message("Weather in Kyiv and Lviv?"),
        ChatMessage::assistant_message(
            "Checking.", {core::ToolCall{.id = "call_a", .name = "weather", .arguments = {{"city", "Kyiv"}}},
                          core::ToolCall{.id = "call_b", .name = "weather", .arguments = {{"city", "Lviv"}}}}),
        ChatMessage::tool_message("call_a", "weather", json{{"temp", 3}}),
        ChatMessage::tool_message("call_b", "weather", "sunny"),
        ChatMessage::assistant_message("Kyiv 3 C, Lviv sunny."),
    };
}

void test_message_model() {
    const auto conversation = sample_conversation();
    check(conversation[0].role == core::Role::system && conversation[1].role == core::Role::user &&
              conversation[2].role == core::Role::assistant && conversation[3].role == core::Role::tool,
          "roles");
    check(conversation[2].tool_calls.size() == 2 && conversation[2].tool_calls[1].id == "call_b",
          "multiple tool calls keep order and ids");
    check(conversation[3].tool_call_id == "call_a" && conversation[3].tool_name == "weather",
          "tool result refers to its call");
    check(!conversation[1].provider_data, "no provider data by default");
}

void test_openai_mapping() {
    const auto wire = detail::openai_messages(sample_conversation(), true);
    check(wire.size() == 6, "openai: one wire message per neutral message");
    check(wire[0] == json{{"role", "system"}, {"content", "Be brief."}}, "openai: system");
    check(wire[2]["content"] == "Checking." && wire[2]["tool_calls"].size() == 2, "openai: assistant + calls");
    check(wire[2]["tool_calls"][1]["id"] == "call_b" &&
              json::parse(wire[2]["tool_calls"][1]["function"]["arguments"].get<std::string>()) ==
                  json{{"city", "Lviv"}},
          "openai: call id and arguments");
    check(wire[3] == json{{"role", "tool"}, {"tool_call_id", "call_a"}, {"content", R"({"temp":3})"}},
          "openai: JSON tool result serialized");
    check(wire[4]["content"] == "sunny", "openai: string tool result kept as text");

    // Without a system role the instruction is merged into the first user message.
    const auto merged = detail::openai_messages(sample_conversation(), false);
    check(merged[0]["role"] == "user" && merged[0]["content"] == "Be brief.\n\nWeather in Kyiv and Lviv?",
          "openai: system merged when unsupported");

    // Round trip: wire tool calls -> neutral -> wire keeps raw (even malformed) arguments.
    const json streamed = json::array({
        {{"id", "x"}, {"type", "function"}, {"function", {{"name", "f"}, {"arguments", R"({"a": 1})"}}}},
        {{"id", "y"}, {"type", "function"}, {"function", {{"name", "g"}, {"arguments", "{broken"}}}},
    });
    const auto calls = detail::tool_calls_from_openai(streamed);
    check(calls.size() == 2 && calls[0].arguments == json{{"a", 1}} && calls[0].raw_arguments == R"({"a": 1})",
          "round trip: valid arguments parsed, raw kept");
    check(!calls[1].argument_error.empty() && calls[1].raw_arguments == "{broken", "round trip: malformed kept raw");
    const std::vector<ChatMessage> replay{ChatMessage::assistant_message("", calls)};
    const auto again = detail::openai_messages(replay, true);
    check(again[0]["content"].is_null(), "round trip: empty text becomes null content");
    check(again[0]["tool_calls"][0]["function"]["arguments"] == R"({"a": 1})" &&
              again[0]["tool_calls"][1]["function"]["arguments"] == "{broken",
          "round trip: exact argument text replayed");
}

void test_gemini_mapping() {
    std::string system;
    const auto contents = detail::gemini_contents(sample_conversation(), system);
    check(system == "Be brief.", "gemini: system becomes systemInstruction");
    check(contents.size() == 4, "gemini: user, model, one grouped tool turn, model");
    check(contents[1]["role"] == "model" && contents[1]["parts"].size() == 3 &&
              contents[1]["parts"][1]["functionCall"]["name"] == "weather" &&
              contents[1]["parts"][1]["functionCall"]["id"] == "call_a",
          "gemini: model text + function calls with ids");
    check(contents[2]["role"] == "user" && contents[2]["parts"].size() == 2 &&
              contents[2]["parts"][0]["functionResponse"]["id"] == "call_a" &&
              contents[2]["parts"][1]["functionResponse"]["response"] == "sunny",
          "gemini: consecutive tool results grouped in one turn");

    // Gemini's own parts are replayed unchanged; other providers' data is ignored.
    auto replay = ChatMessage::assistant_message("ignored text");
    replay.provider_data = core::ProviderData{"Gemini", json::array({{{"text", "raw"}, {"thoughtSignature", "sig"}}})};
    auto foreign = ChatMessage::assistant_message("own text");
    foreign.provider_data = core::ProviderData{"Other", json::array({{{"text", "x"}}})};
    std::string unused;
    const auto replayed = detail::gemini_contents(std::vector<ChatMessage>{replay, foreign}, unused);
    check(replayed[0]["parts"][0]["thoughtSignature"] == "sig", "gemini: provider data replayed verbatim");
    check(replayed[1]["parts"][0]["text"] == "own text", "gemini: foreign provider data ignored");
}

void test_neutral_trimming() {
    std::vector<ChatMessage> history{ChatMessage::system_message("S")};
    for (int i = 0; i < 3; ++i) {
        const auto id = "c" + std::to_string(i);
        history.push_back(ChatMessage::user_message("q" + std::to_string(i)));
        history.push_back(ChatMessage::assistant_message("", {core::ToolCall{.id = id, .name = "t"}}));
        history.push_back(ChatMessage::tool_message(id, "t", "r"));
        history.push_back(ChatMessage::assistant_message("a"));
    }
    detail::trim_messages(history, 7);
    check(history.size() == 5 && history[0].role == core::Role::system && history[1].text == "q2",
          "trim: whole oldest turns removed, system kept");
    // An unanswered call is dropped.
    history.push_back(ChatMessage::user_message("q3"));
    history.push_back(ChatMessage::assistant_message("", {core::ToolCall{.id = "open", .name = "t"}}));
    detail::trim_messages(history, 40);
    check(history.back().role == core::Role::user, "trim: open tool call removed");
}

// ---- IChatModel ---------------------------------------------------------------------------

// OpenAI-style reply: text, plus usage and finish_reason in the final chunk.
void openai_text(const json& body, httplib::Response& res) {
    if (!body.value("stream", true)) {
        res.set_content(json{{"choices", {{{"message", {{"role", "assistant"}, {"content", "full"}}},
                                           {"finish_reason", "length"}}}},
                             {"usage", {{"prompt_tokens", 11}, {"completion_tokens", 4}, {"total_tokens", 15}}}}
                            .dump(),
                        "application/json");
        return;
    }
    res.set_content(sse({{"choices", {{{"delta", {{"content", "Hel"}}}}}}}) +
                        sse({{"choices", {{{"delta", {{"content", "lo"}}}, {"finish_reason", "stop"}}}},
                             {"usage", {{"prompt_tokens", 7}, {"completion_tokens", 2}, {"total_tokens", 9}}}}) +
                        "data: [DONE]\n\n",
                    "text/event-stream");
}

void test_stateless_requests() {
    Server server(openai_text);
    core::LocalInferenceProvider provider(core::ollama_config(server.endpoint()), "m");
    core::IChatModel& model = provider;

    const std::vector<ChatMessage> first{ChatMessage::user_message("one")};
    const std::vector<ChatMessage> second{ChatMessage::system_message("S"), ChatMessage::user_message("two"),
                                          ChatMessage::assistant_message("earlier"),
                                          ChatMessage::user_message("three")};
    std::string streamed;
    auto a = model.chat({.model = "m", .messages = first}, {.on_text = [&](std::string_view d) { streamed += d; }});
    check(a && a->message.role == core::Role::assistant && a->message.text == "Hello" && streamed == "Hello",
          "chat: streamed answer");
    check(a->usage.input_tokens == 7 && a->usage.output_tokens == 2 && a->usage.total_tokens == 9,
          "chat: usage from the final chunk");
    check(a->finish_reason == core::FinishReason::stop, "chat: finish reason");
    check(server.last()["messages"] == json::array({{{"role", "user"}, {"content", "one"}}}),
          "chat: request contains exactly the given conversation");

    auto b = model.chat({.model = "m", .messages = second});
    check(b.has_value(), "chat: second independent request");
    check(server.last()["messages"].size() == 4, "chat: second request sent its own conversation only");
    check(provider.session_entries() == 0, "chat: the provider kept no history");

    // Non-streaming responses carry usage too.
    auto config = core::ollama_config(server.endpoint());
    config.stream = false;
    core::LocalInferenceProvider non_streaming(config, "m");
    auto c = non_streaming.chat({.model = "m", .messages = first});
    check(c && c->message.text == "full" && c->finish_reason == core::FinishReason::length &&
              c->usage.total_tokens == 15,
          "chat: non-streaming usage and finish reason");

    // No usage reported -> nothing invented.
    Server bare([](const json&, httplib::Response& res) {
        res.set_content(sse({{"choices", {{{"delta", {{"content", "x"}}}}}}}), "text/event-stream");
    });
    core::LocalInferenceProvider bare_provider(core::ollama_config(bare.endpoint()), "m");
    auto d = bare_provider.chat({.model = "m", .messages = first});
    check(d && !d->usage.input_tokens && !d->usage.output_tokens && !d->usage.total_tokens &&
              d->finish_reason == core::FinishReason::unknown,
          "chat: unreported usage stays unset");
}

void test_generation_and_errors() {
    Server server(openai_text);
    core::DeepSeekProvider deepseek(server.endpoint());
    const std::vector<ChatMessage> messages{ChatMessage::user_message("hi")};

    check(deepseek.chat({.model = "deepseek-chat", .messages = messages, .api_key = "k"}).has_value(), "deepseek chat");
    check(server.last()["max_tokens"] == 2048, "generation: provider default when the request sets none");
    check(server.paths.back() == "/chat/completions", "deepseek: path");

    check(deepseek.chat({.model = "deepseek-chat", .messages = messages,
                         .generation = core::GenerationSettings{.max_tokens = 100, .temperature = 0.3},
                         .api_key = "k"}).has_value(), "deepseek chat with settings");
    check(server.last()["max_tokens"] == 100 && server.last()["temperature"] == 0.3,
          "generation: request-level settings win");

    const auto before = server.count();
    auto invalid = deepseek.chat({.model = "deepseek-chat", .messages = messages,
                                  .generation = core::GenerationSettings{.max_tokens = 0, .temperature = {}},
                                  .api_key = "k"});
    check(!invalid && invalid.error().code == core::ErrorCode::invalid_argument, "generation: invalid rejected");
    auto no_key = deepseek.chat({.model = "deepseek-chat", .messages = messages});
    check(!no_key && no_key.error().code == core::ErrorCode::authentication, "chat: missing key");
    std::stop_source stop;
    stop.request_stop();
    auto canceled = deepseek.chat({.model = "deepseek-chat", .messages = messages, .api_key = "k"}, {},
                                  stop.get_token());
    check(!canceled && canceled.error().code == core::ErrorCode::canceled, "chat: cancellation");
    check(server.count() == before, "chat: refused requests sent nothing");

    Server failing([](const json&, httplib::Response& res) {
        res.status = 401;
        res.set_content(R"({"error":{"message":"bad key"}})", "application/json");
    });
    core::LocalInferenceProvider local(core::ollama_config(failing.endpoint()), "m");
    auto unauthorized = local.chat({.model = "m", .messages = messages, .api_key = "k"});
    check(!unauthorized && unauthorized.error().code == core::ErrorCode::authentication &&
              unauthorized.error().http_status == 401 && unauthorized.error().provider == "Ollama",
          "chat: HTTP error propagated as Error");
}

void test_tool_round_trip_openai() {
    Server server([](const json& body, httplib::Response& res) {
        if (body["messages"].back()["role"] == "user") {
            res.set_content(sse({{"choices", {{{"delta", {{"tool_calls", {{{"index", 0}, {"id", "c1"},
                                     {"type", "function"}, {"function", {{"name", "add"},
                                     {"arguments", R"({"a":1,"b":2})"}}}}}}}},
                                   {"finish_reason", "tool_calls"}}}}}),
                            "text/event-stream");
        } else {
            res.set_content(sse({{"choices", {{{"delta", {{"content", "3"}}}}}}}), "text/event-stream");
        }
    });
    core::LocalInferenceProvider provider(core::llama_cpp_config(server.endpoint()), "m");
    const std::vector<core::ToolDefinition> tools{{"add", "Adds", {{"type", "object"}}}};
    std::vector<ChatMessage> conversation{ChatMessage::user_message("1+2?")};
    auto first = provider.chat({.model = "m", .messages = conversation, .tools = tools});
    check(first && first->finish_reason == core::FinishReason::tool_calls && first->message.tool_calls.size() == 1,
          "tool round trip: call requested");
    check(server.last()["tools"][0]["function"]["name"] == "add", "tool round trip: tools sent");
    const auto call = first->message.tool_calls[0];
    conversation.push_back(std::move(first->message));
    conversation.push_back(ChatMessage::tool_message(call.id, call.name, json{{"sum", 3}}));
    auto second = provider.chat({.model = "m", .messages = conversation, .tools = tools});
    check(second && second->message.text == "3", "tool round trip: answer");
    const auto sent = server.last()["messages"];
    check(sent[1]["tool_calls"][0]["id"] == "c1" && sent[2]["tool_call_id"] == "c1",
          "tool round trip: ids preserved on the wire");
}

void test_gemini_round_trip() {
    Server server([](const json& body, httplib::Response& res) {
        const auto& contents = body["contents"];
        const bool answered = contents.back()["parts"][0].contains("functionResponse");
        const json part = answered
            ? json{{"text", "done"}}
            : json{{"functionCall", {{"name", "lookup"}, {"args", {{"q", "x"}}}, {"id", "g1"}}},
                   {"thoughtSignature", "SIG-123"}};
        res.set_content(sse({{"candidates", {{{"content", {{"role", "model"}, {"parts", {part}}}},
                                              {"finishReason", "STOP"}}}},
                             {"usageMetadata", {{"promptTokenCount", 20}, {"candidatesTokenCount", 5},
                                                {"totalTokenCount", 25}}}}),
                        "text/event-stream");
    });
    core::GeminiProvider gemini(server.endpoint());
    const std::vector<core::ToolDefinition> tools{{"lookup", "Looks up", {{"type", "object"}}}};
    std::vector<ChatMessage> conversation{ChatMessage::system_message("S"), ChatMessage::user_message("go")};
    auto first = gemini.chat({.model = "gemini-2.5-flash", .messages = conversation, .tools = tools, .api_key = "k"});
    check(first && first->message.tool_calls.size() == 1 && first->message.tool_calls[0].id == "g1",
          "gemini: function call with id");
    check(first->usage.input_tokens == 20 && first->usage.total_tokens == 25 &&
              first->finish_reason == core::FinishReason::stop,
          "gemini: usage and finish reason");
    check(first->message.provider_data && first->message.provider_data->provider == "Gemini",
          "gemini: raw parts kept as provider data");
    check(server.last()["systemInstruction"]["parts"][0]["text"] == "S", "gemini: system instruction");
    check(server.paths.back().starts_with("/v1beta/models/gemini-2.5-flash:streamGenerateContent"), "gemini: path");

    const auto call = first->message.tool_calls[0];
    conversation.push_back(std::move(first->message));
    conversation.push_back(ChatMessage::tool_message(call.id, call.name, json{{"answer", 42}}));
    auto second = gemini.chat({.model = "gemini-2.5-flash", .messages = conversation, .tools = tools, .api_key = "k"});
    check(second && second->message.text == "done", "gemini: answer after tool");
    const auto sent = server.last()["contents"];
    check(sent[1]["parts"][0]["thoughtSignature"] == "SIG-123", "gemini: signature replayed unchanged");
    check(sent[2]["parts"][0]["functionResponse"]["id"] == "g1" &&
              sent[2]["parts"][0]["functionResponse"]["response"] == json{{"answer", 42}},
          "gemini: function response with id");
    check(gemini.session_entries() == 0, "gemini: provider kept no history");
}

// Stage 4: ChatRequest::system_instruction and the model's context window.
void test_request_system_instruction() {
    const std::vector<ChatMessage> window{ChatMessage::user_message("hi")};
    // OpenAI: a leading system message, before system messages in the conversation.
    auto messages = detail::openai_messages("Rules.", window, true);
    check(messages.size() == 2 && messages[0] == json{{"role", "system"}, {"content", "Rules."}},
          "openai: system_instruction first");
    const std::vector<ChatMessage> with_system{ChatMessage::system_message("More."), ChatMessage::user_message("hi")};
    messages = detail::openai_messages("Rules.", with_system, false);
    check(messages.size() == 1 && messages[0]["content"] == "Rules.\n\nMore.\n\nhi",
          "openai: merged into the first user message without a system role");
    check(detail::openai_messages("", window, true).size() == 1, "openai: empty instruction sends nothing");

    // Providers use it end to end.
    Server server(openai_text);
    core::LocalInferenceProvider provider(core::ollama_config(server.endpoint()), "m");
    check(provider.chat({.model = "m", .messages = window, .system_instruction = "Rules."}).has_value(), "chat");
    check(server.last()["messages"][0] == json{{"role", "system"}, {"content", "Rules."}},
          "local: system_instruction sent");

    Server gemini_server([](const json&, httplib::Response& res) {
        res.set_content(sse({{"candidates", {{{"content", {{"role", "model"}, {"parts", {{{"text", "ok"}}}}}}}}}}),
                        "text/event-stream");
    });
    core::GeminiProvider gemini(gemini_server.endpoint());
    check(gemini.chat({.model = "g", .messages = with_system, .api_key = "k", .system_instruction = "Rules."})
              .has_value(),
          "gemini chat");
    check(gemini_server.last()["systemInstruction"]["parts"][0]["text"] == "Rules.\n\nMore.",
          "gemini: instruction joined with system messages");
}

void test_catalog_context_window() {
    const auto entries = detail::parse_openrouter_model_catalog(R"({"data":[
        {"id":"a","context_length":131072},
        {"id":"b","top_provider":{"context_length":8192}},
        {"id":"c"},
        {"id":"d","context_length":"big"}]})");
    check(entries.size() == 4, "catalog entries");
    check(entries[0].capabilities.context_window == 131072u, "context_length parsed");
    check(entries[1].capabilities.context_window == 8192u, "top_provider.context_length parsed");
    check(!entries[2].capabilities.context_window && !entries[3].capabilities.context_window,
          "missing or invalid context_length stays unset");
}

} // namespace

int main() {
    try {
        test_message_model();
        test_openai_mapping();
        test_gemini_mapping();
        test_neutral_trimming();
        test_stateless_requests();
        test_generation_and_errors();
        test_tool_round_trip_openai();
        test_gemini_round_trip();
        test_request_system_instruction();
        test_catalog_context_window();
        std::cout << "All chat model tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "chat model test failed: " << error.what() << '\n';
        return 1;
    }
}
