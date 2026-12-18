// Stage 4: conversation serialization and JsonFileConversationStore.

#include "arn/core/persistence/conversation_store.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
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

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

// A fresh directory under the system temp directory, removed afterwards.
struct TempDir {
    TempDir() {
        std::random_device random;
        path = fs::temp_directory_path() /
               ("arn_core_store_test_" + std::to_string(random()) + "_" + std::to_string(random()));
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

void write_all(const fs::path& path, const std::string& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << data;
}

core::Conversation sample(std::string id = "chat-1") {
    core::ToolCall good{.id = "call_1", .name = "weather", .arguments = {{"city", "Kyiv"}},
                        .argument_error = {}, .raw_arguments = R"({"city": "Kyiv"})"};
    core::ToolCall bad{.id = "call_2", .name = "lookup", .arguments = nullptr,
                       .argument_error = "invalid JSON", .raw_arguments = "{oops"};
    auto calling = ChatMessage::assistant_message("Checking.", {good, bad});
    calling.provider_data = core::ProviderData{
        "Gemini", json::array({{{"text", "Checking."}},
                               {{"functionCall", {{"name", "weather"}, {"args", {{"city", "Kyiv"}}}}},
                                {"thoughtSignature", "c2lnbmF0dXJl"}}})};
    return core::Conversation{
        .id = std::move(id),
        .system_instruction = "You are concise. Відповідай українською.",
        .messages = {ChatMessage::user_message("Погода в Києві? \"quoted\" \\ \n"),
                     std::move(calling),
                     ChatMessage::tool_message("call_1", "weather", {{"temp", 3}, {"nested", {{"deep", {1, 2.5, nullptr}}}}}),
                     ChatMessage::tool_message("call_2", "lookup", "plain string result"),
                     ChatMessage::assistant_message("3 °C.")},
        .metadata = {.title = "Weather", .model = "gemini-2.5-flash", .created_at = {}, .updated_at = {},
                     .custom = {{"tags", {"demo"}}}}};
}

void check_same(const core::Conversation& a, const core::Conversation& b, const std::string& what) {
    check(a.id == b.id && a.system_instruction == b.system_instruction, what + ": id/system");
    check(a.metadata.title == b.metadata.title && a.metadata.model == b.metadata.model &&
              a.metadata.custom == b.metadata.custom,
          what + ": metadata");
    check(a.messages.size() == b.messages.size(), what + ": message count");
    for (std::size_t i = 0; i < a.messages.size(); ++i) {
        const auto& x = a.messages[i];
        const auto& y = b.messages[i];
        const std::string at = what + ": messages[" + std::to_string(i) + "] ";
        check(x.role == y.role && x.text == y.text, at + "role/text");
        check(x.tool_call_id == y.tool_call_id && x.tool_name == y.tool_name && x.tool_result == y.tool_result,
              at + "tool result");
        check(x.tool_calls.size() == y.tool_calls.size(), at + "tool call count");
        for (std::size_t c = 0; c < x.tool_calls.size(); ++c) {
            const auto& p = x.tool_calls[c];
            const auto& q = y.tool_calls[c];
            check(p.id == q.id && p.name == q.name && p.arguments == q.arguments &&
                      p.raw_arguments == q.raw_arguments && p.argument_error == q.argument_error,
                  at + "tool call");
        }
        check(x.provider_data.has_value() == y.provider_data.has_value(), at + "provider data presence");
        if (x.provider_data)
            check(x.provider_data->provider == y.provider_data->provider &&
                      x.provider_data->data == y.provider_data->data,
                  at + "provider data");
    }
}

void test_ids() {
    for (const char* good : {"a", "chat-1", "Chat_2026_11_15", "ABC-def_123"})
        check(core::validate_conversation_id(good).has_value(), std::string("valid id ") + good);
    check(core::validate_conversation_id(std::string(128, 'a')).has_value(), "128 characters allowed");
    for (const std::string bad : {std::string(), std::string(129, 'a'), std::string(".."), std::string("../x"),
                                  std::string("a/b"), std::string("a\\b"), std::string("C:x"), std::string("a.json"),
                                  std::string("a b"), std::string("ім'я"), std::string("x\0y", 3), std::string("CON"),
                                  std::string("nul"), std::string("Com1"), std::string("LPT9"), std::string(".hidden")}) {
        const auto result = core::validate_conversation_id(bad);
        check(!result && result.error().code == ErrorCode::invalid_argument, "rejected id '" + bad + "'");
    }
    check(core::validate_conversation_id("CON1").has_value() && core::validate_conversation_id("COMX").has_value(),
          "only exact device names reserved");
}

void test_round_trip() {
    TempDir dir;
    core::JsonFileConversationStore store(dir.path / "nested" / "store");
    const auto original = sample();
    const auto saved = store.save(original);
    check(saved.has_value(), "save: " + (saved ? std::string() : saved.error().message));
    check(fs::exists(store.path_for("chat-1")), "file created in a new directory");

    const auto loaded = store.load("chat-1");
    check(loaded.has_value(), "load: " + (loaded ? std::string() : loaded.error().message));
    check_same(original, *loaded, "round trip");
    check(loaded->metadata.created_at.size() == 20 && loaded->metadata.created_at.back() == 'Z',
          "created_at filled: " + loaded->metadata.created_at);
    check(!loaded->metadata.updated_at.empty(), "updated_at filled");

    // The file states its format and version.
    const auto document = json::parse(read_all(store.path_for("chat-1")));
    check(document["format"] == "arn.conversation" && document["version"] == 1, "format and version");
    check(document["messages"][1]["tool_calls"][1]["argument_error"] == "invalid JSON", "argument_error stored");
    check(document["messages"][1]["provider_data"]["data"][1]["thoughtSignature"] == "c2lnbmF0dXJl",
          "Gemini thought signature stored");

    // Saving again keeps created_at when given, and replaces the file.
    auto second = *loaded;
    second.messages.push_back(ChatMessage::user_message("again"));
    second.messages.push_back(ChatMessage::assistant_message("ok"));
    check(store.save(second).has_value(), "overwrite");
    const auto reloaded = store.load("chat-1");
    check(reloaded && reloaded->messages.size() == 7 && reloaded->metadata.created_at == loaded->metadata.created_at,
          "overwritten, created_at kept");

    // In-memory form agrees with the file form.
    const auto from_json = core::conversation_from_json(core::conversation_to_json(original));
    check(from_json.has_value(), "conversation_from_json");
    check_same(original, *from_json, "json round trip");
}

void test_no_temporary_files_left() {
    TempDir dir;
    core::JsonFileConversationStore store(dir.path);
    for (int i = 0; i < 20; ++i)
        check(store.save(sample("c" + std::to_string(i % 3))).has_value(), "save");
    std::size_t files = 0;
    for (const auto& entry : fs::directory_iterator(dir.path)) {
        ++files;
        check(entry.path().extension() == ".json" && entry.path().filename().string()[0] != '.',
              "only final files remain: " + entry.path().filename().string());
    }
    check(files == 3, "three conversations");
}

void test_list_and_remove() {
    TempDir dir;
    core::JsonFileConversationStore store(dir.path);
    check(core::JsonFileConversationStore(dir.path / "missing").list().value().empty(), "missing directory lists nothing");
    for (const char* id : {"zeta", "alpha", "mid-1"})
        check(store.save(sample(id)).has_value(), "save");
    // Unrelated and temporary files are ignored.
    write_all(dir.path / "notes.txt", "x");
    write_all(dir.path / ".alpha.json.tmp-123", "partial");
    write_all(dir.path / "bad name.json", "{}");
    fs::create_directories(dir.path / "folder.json");
    const auto ids = store.list();
    check(ids && *ids == std::vector<std::string>{"alpha", "mid-1", "zeta"}, "sorted ids, others ignored");

    check(store.remove("mid-1").has_value(), "remove");
    check(!fs::exists(store.path_for("mid-1")), "file removed");
    const auto again = store.remove("mid-1");
    check(!again && again.error().code == ErrorCode::not_found, "remove missing -> not_found");
    const auto unsafe = store.remove("../alpha");
    check(!unsafe && unsafe.error().code == ErrorCode::invalid_argument, "remove with unsafe id rejected");
    check(fs::exists(store.path_for("alpha")), "nothing else removed");
}

void test_load_errors() {
    TempDir dir;
    core::JsonFileConversationStore store(dir.path);
    const auto expect = [&](std::string_view id, ErrorCode code, const std::string& what) {
        const auto result = store.load(id);
        check(!result, what + ": should fail");
        check(result.error().code == code,
              what + ": got " + std::string(core::to_string(result.error().code)) + " " + result.error().message);
    };
    expect("absent", ErrorCode::not_found, "missing file");
    expect("../etc/passwd", ErrorCode::invalid_argument, "path traversal");

    write_all(store.path_for("broken"), R"({"format":"arn.conversation","version":1,"id":"bro)");
    expect("broken", ErrorCode::invalid_data, "truncated JSON");
    write_all(store.path_for("binary"), std::string("\xff\xfe\x00garbage", 10));
    expect("binary", ErrorCode::invalid_data, "binary garbage");
    write_all(store.path_for("empty"), "");
    expect("empty", ErrorCode::invalid_data, "empty file");

    auto document = core::conversation_to_json(sample("future"));
    document["version"] = 2;
    write_all(store.path_for("future"), document.dump());
    expect("future", ErrorCode::invalid_data, "unsupported version");
    const auto future = store.load("future");
    check(future.error().message.find("version 2") != std::string::npos, "version named in the error");

    document = core::conversation_to_json(sample("other"));
    document["format"] = "something.else";
    write_all(store.path_for("other"), document.dump());
    expect("other", ErrorCode::invalid_data, "wrong format");

    document = core::conversation_to_json(sample("renamed"));
    write_all(store.path_for("copy"), document.dump());
    expect("copy", ErrorCode::invalid_data, "id does not match the file name");

    document = core::conversation_to_json(sample("orphan"));
    document["messages"].erase(1); // drops the tool call; its results become orphans
    write_all(store.path_for("orphan"), document.dump());
    expect("orphan", ErrorCode::invalid_data, "malformed history");

    document = core::conversation_to_json(sample("types"));
    document["messages"][0]["text"] = 42;
    write_all(store.path_for("types"), document.dump());
    expect("types", ErrorCode::invalid_data, "wrong field type");

    document = core::conversation_to_json(sample("role"));
    document["messages"][0]["role"] = "wizard";
    write_all(store.path_for("role"), document.dump());
    expect("role", ErrorCode::invalid_data, "unknown role");

    document = core::conversation_to_json(sample("system"));
    document["messages"][0]["role"] = "system";
    write_all(store.path_for("system"), document.dump());
    expect("system", ErrorCode::invalid_data, "system message inside messages");

    // Size limit.
    core::JsonFileConversationStore small(dir.path, {.max_file_bytes = 64});
    check(store.save(sample("big")).has_value(), "save big");
    const auto big = small.load("big");
    check(!big && big.error().code == ErrorCode::invalid_data, "file above max_file_bytes rejected on load");
    const auto too_big = small.save(sample("big2"));
    check(!too_big && too_big.error().code == ErrorCode::resource_exhausted, "save above max_file_bytes rejected");
    check(!fs::exists(small.path_for("big2")), "nothing written");
}

void test_save_validation() {
    TempDir dir;
    core::JsonFileConversationStore store(dir.path);
    auto bad_id = sample("../escape");
    const auto escaped = store.save(bad_id);
    check(!escaped && escaped.error().code == ErrorCode::invalid_argument, "unsafe id rejected on save");
    check(!fs::exists(dir.path.parent_path() / "escape.json"), "nothing written outside the directory");

    auto unanswered = sample("unanswered");
    unanswered.messages.resize(2); // tool calls without results
    const auto result = store.save(unanswered);
    check(!result && result.error().code == ErrorCode::invalid_argument, "malformed history rejected on save");

    auto bad_utf8 = sample("utf8");
    bad_utf8.messages[0].text = "\xc3\x28";
    const auto utf8 = store.save(bad_utf8);
    check(!utf8 && utf8.error().code == ErrorCode::invalid_argument, "invalid UTF-8 rejected");
    check(!fs::exists(store.path_for("utf8")), "nothing written for invalid UTF-8");

    auto bad_custom = sample("custom");
    bad_custom.metadata.custom = 5;
    check(!store.save(bad_custom), "custom metadata must be an object");
}

void test_concurrent_save_and_load() {
    TempDir dir;
    core::JsonFileConversationStore store(dir.path);
    check(store.save(sample("shared")).has_value(), "initial save");
    std::atomic<bool> failed{false};
    std::atomic<int> loads{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 2; ++t)
        threads.emplace_back([&, t] {
            for (int i = 0; i < 25; ++i) {
                auto conversation = sample("shared");
                conversation.metadata.title = "writer " + std::to_string(t) + " " + std::to_string(i);
                if (!store.save(conversation))
                    failed = true;
            }
        });
    for (int t = 0; t < 2; ++t)
        threads.emplace_back([&] {
            for (int i = 0; i < 50; ++i) {
                // A reader sees a complete old or new version, never a partial file.
                auto loaded = store.load("shared");
                if (!loaded || loaded->messages.size() != 5)
                    failed = true;
                ++loads;
            }
        });
    for (auto& thread : threads)
        thread.join();
    check(!failed, "concurrent saves and loads all succeed with complete data");
    check(loads == 100, "all loads ran");
}

} // namespace

int main() {
    try {
        test_ids();
        test_round_trip();
        test_no_temporary_files_left();
        test_list_and_remove();
        test_load_errors();
        test_save_validation();
        test_concurrent_save_and_load();
        std::cout << "All conversation store tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "conversation store test failed: " << error.what() << '\n';
        return 1;
    }
}
