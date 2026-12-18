// Stage 4: AgentSession with context selection, export/import and save/restore.

#include "arn/core/agent/agent_session.hpp"
#include "arn/core/provider/chat_model_provider.hpp"
#include "arn/core/tool/tool_registry.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using nlohmann::json;
namespace core = arn::core;
namespace fs = std::filesystem;
using core::ChatMessage;
using core::ErrorCode;
using core::Role;

constexpr const char* secret_key = "sk-test-SECRET-4242";

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

struct TempDir {
    TempDir() {
        std::random_device random;
        path = fs::temp_directory_path() /
               ("arn_core_session_test_" + std::to_string(random()) + "_" + std::to_string(random()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    fs::path path;
};

std::string read_all(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// 10 for a system instruction, 100 per message, 5 per tool.
class FixedEstimator final : public core::ITokenEstimator {
public:
    std::size_t estimate_system(std::string_view text) const noexcept override { return text.empty() ? 0 : 10; }
    std::size_t estimate_message(const ChatMessage&) const noexcept override { return 100; }
    std::size_t estimate_tools(std::span<const core::ToolDefinition> tools) const noexcept override {
        return 5 * tools.size();
    }
};

// A stateless in-process model: records every request and answers through `reply`.
class FakeChat final : public core::ChatModelProvider {
public:
    using Reply = std::function<core::Result<core::ChatResponse>(const core::ChatRequest&)>;
    struct Seen {
        std::string system;
        std::vector<ChatMessage> messages;
        std::optional<core::GenerationSettings> generation;
        std::string api_key;
    };

    explicit FakeChat(Reply reply = echo, std::optional<std::size_t> window = std::nullopt)
        : reply_(std::move(reply)), window_(window) {}

    core::ProviderType type() const noexcept override { return core::ProviderType::custom; }
    std::string_view name() const noexcept override { return "Fake"; }
    std::string preferred_model(const std::vector<std::string>&) const override { return "fake-model"; }
    core::ApiResult list_models(const std::string&, const std::atomic_bool*) override {
        return {true, "", {"fake-model"}};
    }
    void cancel_active_request() override {}
    core::ModelCapabilities model_capabilities(std::string_view) const override {
        core::ModelCapabilities caps;
        caps.context_window = window_;
        return caps;
    }

    // "echo:<last user text>"; after tool results "done".
    static core::Result<core::ChatResponse> echo(const core::ChatRequest& request) {
        const auto& last = request.messages.back();
        const std::string text = last.role == Role::user ? "echo:" + last.text : "done";
        return core::ChatResponse{.message = ChatMessage::assistant_message(text)};
    }

    std::mutex mutex;
    std::vector<Seen> seen;

protected:
    core::Result<core::ChatResponse> complete(const core::ChatRequest& request, const core::GenerationSettings&,
                                              const core::StreamCallbacks&, const std::atomic_bool*) override {
        {
            std::lock_guard lock(mutex);
            seen.push_back({std::string(request.system_instruction),
                            {request.messages.begin(), request.messages.end()},
                            request.generation,
                            std::string(request.api_key)});
        }
        return reply_(request);
    }

private:
    Reply reply_;
    std::optional<std::size_t> window_;
};

class CountingTool final : public core::ITool {
public:
    CountingTool() : definition_{"weather", "Weather", {{"type", "object"}}} {}
    const core::ToolDefinition& definition() const noexcept override { return definition_; }
    core::ToolResult execute(const json&, const core::ToolContext&) override {
        ++calls;
        return core::ToolResult::success({{"temp", 3}});
    }
    std::atomic<int> calls{0};

private:
    core::ToolDefinition definition_;
};

// First answer to a prompt starting with "tool" requests the weather tool
// (Gemini-style provider data and raw arguments included); then "done".
core::Result<core::ChatResponse> tool_reply(const core::ChatRequest& request) {
    const auto& last = request.messages.back();
    if (last.role == Role::user && last.text.starts_with("tool")) {
        core::ToolCall call{.id = "call-" + last.text, .name = "weather", .arguments = {{"city", "Kyiv"}},
                            .argument_error = {}, .raw_arguments = R"({"city":"Kyiv"})"};
        auto message = ChatMessage::assistant_message("", {std::move(call)});
        message.provider_data = core::ProviderData{"Gemini", json::array({{{"thoughtSignature", "sig-" + last.text}}})};
        return core::ChatResponse{.message = std::move(message), .finish_reason = core::FinishReason::tool_calls};
    }
    return FakeChat::echo(request);
}

core::ContextConfig budget_config(std::size_t budget) {
    return {.max_context_tokens = budget + 100,
            .reserved_output_tokens = 100,
            .safety_margin_percent = 0,
            .estimator = std::make_shared<FixedEstimator>()};
}

struct Fixture {
    explicit Fixture(FakeChat::Reply reply = FakeChat::echo, core::AgentConfig config = {.system_instruction = "S"},
                     std::optional<std::size_t> window = std::nullopt)
        : provider(std::move(reply), window), session(std::move(config)) {
        tools->register_tool(tool);
        session.set_tools(tools);
        session.set_provider(&provider, secret_key);
        session.select_model("fake-model");
    }
    FakeChat provider;
    std::shared_ptr<CountingTool> tool = std::make_shared<CountingTool>();
    std::shared_ptr<core::ToolRegistry> tools = std::make_shared<core::ToolRegistry>();
    core::AgentSession session;
};

void test_context_window_selects_recent_turns() {
    // Budget 510: system (10) + current prompt (100) + two earlier turns (400).
    Fixture f(FakeChat::echo, {.system_instruction = "S", .context = budget_config(515)});
    for (int i = 0; i < 5; ++i)
        check(f.session.send("p" + std::to_string(i)).has_value(), "prompt " + std::to_string(i));
    check(f.provider.seen.size() == 5, "five requests");
    for (std::size_t i = 0; i < 5; ++i) {
        const auto& seen = f.provider.seen[i];
        check(seen.system == "S", "system instruction sent separately");
        check(seen.messages.front().role == Role::user, "request starts at a prompt");
        check(seen.api_key == secret_key, "key passed to the model");
    }
    // 10 + 5 (tool) + 100 per message: current prompt + 2 earlier turns = 515.
    check(f.provider.seen[4].messages.size() == 5 && f.provider.seen[4].messages.front().text == "p2",
          "oldest turns left out of the request");
    // Stored history is not affected by the request window.
    check(f.session.history().size() == 10 && f.session.session_entries() == 10, "stored history kept whole");
}

void test_tool_groups_and_provider_data_sent_whole() {
    Fixture f(tool_reply, {.system_instruction = "S", .context = budget_config(100000)});
    check(f.session.send("tool-a").has_value(), "tool prompt");
    check(f.tool->calls == 1, "tool ran once");
    const auto& second = f.provider.seen[1].messages;
    check(second.size() == 3 && second[1].tool_calls.size() == 1 && second[2].role == Role::tool &&
              second[2].tool_call_id == "call-tool-a",
          "tool call and its result sent together");
    check(second[1].tool_calls[0].raw_arguments == R"({"city":"Kyiv"})", "raw arguments replayed");
    check(second[1].provider_data && second[1].provider_data->data[0]["thoughtSignature"] == "sig-tool-a",
          "Gemini provider data replayed");
}

void test_overflow_fails_and_rolls_back() {
    Fixture f(FakeChat::echo, {.system_instruction = "S", .context = budget_config(1000)});
    check(f.session.send("first").has_value(), "first prompt fits");
    f.session.set_system_instruction(std::string(10, 's'));
    core::AgentSession tiny({.system_instruction = "S", .context = budget_config(50)});
    tiny.set_provider(&f.provider, secret_key);
    tiny.select_model("fake-model");
    const auto requests = f.provider.seen.size();
    const auto overflow = tiny.send("too big");
    check(!overflow && overflow.error().code == ErrorCode::context_overflow, "context_overflow error");
    check(overflow.error().message.find(secret_key) == std::string::npos, "no key in the error");
    check(f.provider.seen.size() == requests, "provider never called");
    check(tiny.history().empty(), "failed prompt rolled back");

    // Overflow on the follow-up request after a tool call: the turn is rolled back.
    Fixture t(tool_reply, {.system_instruction = "S", .context = budget_config(120)});
    const auto result = t.session.send("tool-b");
    check(!result && result.error().code == ErrorCode::context_overflow, "overflow after tool results");
    check(t.session.history().empty(), "partial turn rolled back");
}

void test_generation_max_tokens_reserved() {
    core::AgentConfig config{.system_instruction = "S",
                             .generation = core::GenerationSettings{.max_tokens = 950, .temperature = {}},
                             .context = {.max_context_tokens = 1000, .reserved_output_tokens = 10,
                                         .safety_margin_percent = 0,
                                         .estimator = std::make_shared<FixedEstimator>()}};
    Fixture f(FakeChat::echo, config);
    const auto result = f.session.send("hello");
    check(!result && result.error().code == ErrorCode::context_overflow, "max_tokens raises the reserve");
    check(f.session.set_generation_settings(core::GenerationSettings{.max_tokens = 500, .temperature = {}}).has_value(),
          "settings");
    check(f.session.send("hello").has_value(), "fits with a smaller max_tokens");
}

void test_model_context_window_fallback() {
    core::AgentConfig config{.system_instruction = "S",
                             .context = {.reserved_output_tokens = 100, .safety_margin_percent = 0,
                                         .estimator = std::make_shared<FixedEstimator>()}};
    Fixture small(FakeChat::echo, config, 200);
    const auto result = small.session.send("hello");
    check(!result && result.error().code == ErrorCode::context_overflow, "model window 200 is too small");
    Fixture large(FakeChat::echo, config, 10000);
    check(large.session.send("hello").has_value(), "model window 10000 fits");
}

void test_save_and_restore() {
    TempDir dir;
    core::JsonFileConversationStore store(dir.path);
    Fixture f(tool_reply, {.system_instruction = "Original instruction"});
    check(f.session.send("tool-x").has_value(), "tool turn");
    check(f.session.send("plain").has_value(), "plain turn");
    const auto history = f.session.history();
    check(history.size() == 6, "history: u, a(call), tool, a, u, a");

    const auto saved = f.session.save_conversation(store, "chat-1");
    check(saved.has_value(), "save: " + (saved ? std::string() : saved.error().message));
    const auto text = read_all(store.path_for("chat-1"));
    check(text.find(secret_key) == std::string::npos, "API key never written");
    check(text.find("sk-test") == std::string::npos && text.find("uthorization") == std::string::npos,
          "no credentials of any kind");
    check(text.find("sig-tool-x") != std::string::npos, "provider data written");
    check(json::parse(text)["metadata"]["model"] == "fake-model", "model recorded");

    // A different session restores it; nothing runs.
    Fixture g(tool_reply, {.system_instruction = "Other"});
    const auto restored = g.session.restore_conversation(store, "chat-1");
    check(restored.has_value(), "restore: " + (restored ? std::string() : restored.error().message));
    check(g.tool->calls == 0 && g.provider.seen.empty(), "restore runs no tool and sends nothing");
    check(g.session.system_instruction() == "Original instruction", "system instruction restored");
    const auto copy = g.session.history();
    check(copy.size() == 6 && copy[1].tool_calls[0].id == "call-tool-x" &&
              copy[1].tool_calls[0].raw_arguments == R"({"city":"Kyiv"})" && copy[2].tool_result["temp"] == 3 &&
              copy[1].provider_data->data[0]["thoughtSignature"] == "sig-tool-x",
          "history restored exactly");

    // The next prompt continues the restored conversation.
    check(g.session.send("next").has_value(), "continue after restore");
    const auto& request = g.provider.seen.back();
    check(request.system == "Original instruction" && request.messages.size() == 7 &&
              request.messages[0].text == "tool-x",
          "restored history and instruction sent");

    // Export keeps the imported metadata (created_at) for the next save.
    const auto first = store.load("chat-1");
    check(g.session.save_conversation(store, "chat-1").has_value(), "save again");
    const auto second = store.load("chat-1");
    check(second && second->metadata.created_at == first->metadata.created_at && second->messages.size() == 8,
          "created_at kept across restore and save");

    g.session.reset_session();
    check(g.session.history().empty() && g.session.export_conversation("x")->metadata.created_at.empty(),
          "reset clears history and metadata");
}

void test_failed_restore_leaves_session_unchanged() {
    TempDir dir;
    core::JsonFileConversationStore store(dir.path);
    Fixture f(FakeChat::echo, {.system_instruction = "Keep me"});
    check(f.session.send("one").has_value(), "prompt");
    const auto before = f.session.history();

    const auto unchanged = [&](const std::string& what) {
        const auto now = f.session.history();
        check(now.size() == before.size() && now[0].text == "one" && now[1].text == "echo:one", what + ": history");
        check(f.session.system_instruction() == "Keep me", what + ": system instruction");
    };

    auto result = f.session.restore_conversation(store, "missing");
    check(!result && result.error().code == ErrorCode::not_found, "missing -> not_found");
    unchanged("missing");

    result = f.session.restore_conversation(store, "../../etc/passwd");
    check(!result && result.error().code == ErrorCode::invalid_argument, "unsafe id");
    unchanged("unsafe id");

    std::ofstream(store.path_for("corrupt"), std::ios::binary) << R"({"format":"arn.conversation","version":1,"messages":[)";
    result = f.session.restore_conversation(store, "corrupt");
    check(!result && result.error().code == ErrorCode::invalid_data, "corrupt -> invalid_data");
    unchanged("corrupt");

    core::Conversation future{.id = "future", .system_instruction = "X",
                              .messages = {ChatMessage::user_message("q")}};
    auto document = core::conversation_to_json(future);
    document["version"] = 99;
    std::ofstream(store.path_for("future"), std::ios::binary) << document.dump();
    result = f.session.restore_conversation(store, "future");
    check(!result && result.error().code == ErrorCode::invalid_data, "unsupported version -> invalid_data");
    unchanged("unsupported version");

    // import_conversation validates before replacing anything.
    core::Conversation broken{.id = "b", .system_instruction = "Replaced?",
                              .messages = {ChatMessage::user_message("q"),
                                           ChatMessage::tool_message("orphan", "weather", 1)}};
    const auto imported = f.session.import_conversation(broken);
    check(!imported && imported.error().code == ErrorCode::invalid_argument, "malformed import rejected");
    unchanged("malformed import");
    check(f.tool->calls == 0, "no tool executed");
}

// Minimal provider of the older stateful kind.
class LegacyProvider final : public core::IModelProvider {
public:
    core::ProviderType type() const noexcept override { return core::ProviderType::custom; }
    std::string_view name() const noexcept override { return "Legacy"; }
    std::string preferred_model(const std::vector<std::string>&) const override { return "m"; }
    core::ApiResult list_models(const std::string&, const std::atomic_bool*) override { return {true, "", {"m"}}; }
    core::ModelTurn start_turn(const std::string&, const std::string&, const std::string&, const std::string&,
                               const core::ToolRegistry&, const core::StreamCallbacks&,
                               const std::atomic_bool*) override {
        core::ModelTurn turn;
        turn.ok = true;
        turn.text = "legacy";
        return turn;
    }
    core::ModelTurn continue_turn(const std::string& key, const std::string& model, const std::string& system,
                                  const std::vector<core::ToolResponse>&, const core::ToolRegistry& tools,
                                  const core::StreamCallbacks& callbacks, const std::atomic_bool* cancel) override {
        return start_turn(key, model, system, {}, tools, callbacks, cancel);
    }
    void trim_history(std::size_t) override {}
    void cancel_active_request() override {}
    void reset_session() override {}
    std::size_t session_entries() const noexcept override { return 0; }
};

void test_legacy_provider_refused() {
    LegacyProvider legacy;
    core::AgentSession session;
    session.set_provider(&legacy, "k");
    const auto exported = session.export_conversation("x");
    check(!exported && exported.error().code == ErrorCode::invalid_configuration, "export refused");
    const auto imported = session.import_conversation({.id = "x", .messages = {ChatMessage::user_message("q")}});
    check(!imported && imported.error().code == ErrorCode::invalid_configuration, "import refused");
    // Without any provider, import is allowed (used once a provider is set).
    core::AgentSession empty;
    check(empty.import_conversation({.id = "x", .messages = {ChatMessage::user_message("q")}}).has_value(),
          "import without provider");
    check(empty.session_entries() == 1, "imported");
}

// A store whose operations block until released: proves that session locks
// are not held during store I/O.
class BlockingStore final : public core::IConversationStore {
public:
    core::Result<void> save(const core::Conversation& conversation) override {
        wait();
        saved = conversation;
        return {};
    }
    core::Result<core::Conversation> load(std::string_view) override {
        wait();
        return saved;
    }
    core::Result<std::vector<std::string>> list() override { return std::vector<std::string>{}; }
    core::Result<void> remove(std::string_view) override { return {}; }

    void release() {
        std::lock_guard lock(mutex);
        open = true;
        changed.notify_all();
    }
    void close() {
        std::lock_guard lock(mutex);
        open = false;
        entered = false;
    }
    bool wait_entered() {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(10), [&] { return entered; });
    }
    core::Conversation saved;

private:
    void wait() {
        std::unique_lock lock(mutex);
        entered = true;
        changed.notify_all();
        changed.wait(lock, [&] { return open; });
    }
    std::mutex mutex;
    std::condition_variable changed;
    bool open{false};
    bool entered{false};
};

void test_no_session_lock_during_store_io() {
    Fixture f;
    check(f.session.send("one").has_value(), "prompt");
    BlockingStore store;

    auto saving = std::async(std::launch::async, [&] { return f.session.save_conversation(store, "c"); });
    check(store.wait_entered(), "save reached the store");
    // The session stays usable while the store is busy.
    check(f.session.history().size() == 2, "history readable during save");
    check(f.session.send("two").has_value(), "prompt runs during save");
    store.release();
    check(saving.get().has_value(), "save finished");
    check(store.saved.messages.size() == 2, "the snapshot taken before the save");

    store.close();
    auto restoring = std::async(std::launch::async, [&] { return f.session.restore_conversation(store, "c"); });
    check(store.wait_entered(), "restore reached the store");
    check(f.session.send("three").has_value(), "prompt runs during restore");
    check(f.session.history().size() == 6, "unchanged until the load completes");
    store.release();
    check(restoring.get().has_value(), "restore finished");
    check(f.session.history().size() == 2, "replaced atomically by the loaded conversation");
}

} // namespace

int main() {
    try {
        test_context_window_selects_recent_turns();
        test_tool_groups_and_provider_data_sent_whole();
        test_overflow_fails_and_rolls_back();
        test_generation_max_tokens_reserved();
        test_model_context_window_fallback();
        test_save_and_restore();
        test_failed_restore_leaves_session_unchanged();
        test_legacy_provider_refused();
        test_no_session_lock_during_store_io();
        std::cout << "All session context tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "session context test failed: " << error.what() << '\n';
        return 1;
    }
}
