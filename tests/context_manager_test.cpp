// Stage 4: token estimation, ContextManager selection and ContextBuilder.

#include "arn/core/context/context_manager.hpp"

#include <nlohmann/json.hpp>

#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using nlohmann::json;
namespace core = arn::core;
using core::ChatMessage;
using core::ErrorCode;
using core::Role;

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

// Exact, easy numbers: 10 for a system instruction, 100 per message, 5 per tool.
class FixedEstimator final : public core::ITokenEstimator {
public:
    std::size_t estimate_system(std::string_view text) const noexcept override { return text.empty() ? 0 : 10; }
    std::size_t estimate_message(const ChatMessage&) const noexcept override { return 100; }
    std::size_t estimate_tools(std::span<const core::ToolDefinition> tools) const noexcept override {
        return 5 * tools.size();
    }
};

core::ToolCall call(std::string id, std::string name, std::string raw = {}) {
    return core::ToolCall{.id = std::move(id), .name = std::move(name), .arguments = json::object(),
                          .argument_error = {}, .raw_arguments = std::move(raw)};
}

// 0 u, 1 a | 2 u, 3 a(c1,c2), 4 t, 5 t, 6 a | 7 u, 8 a
std::vector<ChatMessage> three_turns() {
    auto calling = ChatMessage::assistant_message("", {call("c1", "weather", R"({"city":"Kyiv"})"), call("c2", "time")});
    calling.provider_data = core::ProviderData{"Gemini", json::array({{{"thoughtSignature", "sig"}}})};
    return {ChatMessage::user_message("a1"),
            ChatMessage::assistant_message("r1"),
            ChatMessage::user_message("b1"),
            std::move(calling),
            ChatMessage::tool_message("c1", "weather", {{"t", 3}}),
            ChatMessage::tool_message("c2", "time", "noon"),
            ChatMessage::assistant_message("r2"),
            ChatMessage::user_message("c1"),
            ChatMessage::assistant_message("r3")};
}

// A config whose input budget is exactly `budget` with FixedEstimator.
core::ContextConfig budget_config(std::size_t budget) {
    return {.max_context_tokens = budget + 100,
            .reserved_output_tokens = 100,
            .safety_margin_percent = 0,
            .estimator = std::make_shared<FixedEstimator>()};
}

core::Result<core::ContextSelection> select(std::size_t budget, std::span<const ChatMessage> history,
                                            std::string_view system = "S") {
    return core::ContextManager(budget_config(budget)).select({.system_instruction = system, .history = history});
}

void test_selection_prefers_recent_whole_turns() {
    const auto history = three_turns();
    // fixed 10; turn C = 200, turn B = 500, turn A = 200.
    const std::pair<std::size_t, std::size_t> cases[] = {
        {210, 7}, {709, 7}, {710, 2}, {909, 2}, {910, 0}, {100000, 0}};
    for (const auto& [budget, first] : cases) {
        const auto selection = select(budget, history);
        check(selection.has_value(), "fits with budget " + std::to_string(budget));
        check(selection->first_message == first,
              "budget " + std::to_string(budget) + " -> first " + std::to_string(selection->first_message));
        check(selection->message_count == history.size() - first, "message_count");
        check(selection->input_budget == budget, "input_budget reported");
        check(selection->estimated_input_tokens == 10 + 100 * (history.size() - first), "estimate reported");
        check(history[first].role == Role::user, "selection starts at a user prompt");
    }
}

void test_never_splits_turns_or_tool_groups() {
    const auto history = three_turns();
    // Every budget between whole-turn boundaries selects a boundary; a tool
    // group is either sent completely (with its call) or not at all.
    for (std::size_t budget = 210; budget <= 1000; budget += 7) {
        const auto selection = select(budget, history);
        check(selection.has_value(), "selection");
        const auto first = selection->first_message;
        check(first == 0 || first == 2 || first == 7, "cut only at turn boundaries");
        check(first > 5 || first <= 3, "never starts inside the tool group");
    }
}

void test_overflow() {
    const auto history = three_turns();
    const auto overflow = select(209, history, "S");
    check(!overflow && overflow.error().code == ErrorCode::context_overflow, "newest turn too large -> context_overflow");
    check(!overflow.error().retryable, "overflow not retryable");
    check(overflow.error().message.find("210") != std::string::npos &&
              overflow.error().message.find("209") != std::string::npos,
          "message reports estimate and budget: " + overflow.error().message);
    check(overflow.error().message.find("c1") == std::string::npos, "message contains no content");

    // A huge system instruction alone overflows, also with an empty history.
    const std::vector<ChatMessage> empty;
    check(select(10, empty).has_value() && select(10, empty)->message_count == 0, "empty history fits");
    const auto none = select(9, empty);
    check(!none && none.error().code == ErrorCode::context_overflow, "system alone does not fit");
}

void test_turn_boundary_at_history_start() {
    // A restored conversation may start with an assistant greeting.
    const std::vector<ChatMessage> history{ChatMessage::assistant_message("hello"),
                                           ChatMessage::user_message("q"),
                                           ChatMessage::assistant_message("a")};
    check(select(310, history)->first_message == 0, "the start of the history is a boundary");
    check(select(309, history)->first_message == 1, "otherwise the newest turn");
}

void test_malformed_history_rejected() {
    const auto expect_invalid = [](std::vector<ChatMessage> history, const std::string& what) {
        const auto result = select(100000, history);
        check(!result && result.error().code == ErrorCode::invalid_argument, what);
        check(!core::validate_history(history), what + " (validate_history)");
    };
    expect_invalid({ChatMessage::user_message("q"), ChatMessage::tool_message("x", "t", 1)}, "orphan tool result");
    expect_invalid({ChatMessage::user_message("q"), ChatMessage::assistant_message("", {call("c1", "t")})},
                   "unanswered tool call");
    expect_invalid({ChatMessage::user_message("q"), ChatMessage::assistant_message("", {call("c1", "t")}),
                    ChatMessage::tool_message("other", "t", 1)},
                   "mismatched tool result id");
    expect_invalid({ChatMessage::system_message("S"), ChatMessage::user_message("q")}, "system message in history");
    check(core::validate_history(three_turns()).has_value(), "well-formed history accepted");
}

void test_history_not_mutated() {
    const auto history = three_turns();
    const auto before = history.size();
    const auto* data = history.data();
    for (std::size_t budget : {210u, 710u, 5000u})
        (void)select(budget, history);
    check(history.size() == before && history.data() == data, "history untouched");
    check(history[3].tool_calls.size() == 2 && history[3].tool_calls[0].raw_arguments == R"({"city":"Kyiv"})",
          "tool calls untouched");
}

void test_budget_math() {
    const core::ContextManager manager({.max_context_tokens = 1000, .reserved_output_tokens = 100,
                                        .safety_margin_percent = 0});
    check(*manager.input_budget({}).value() == 900, "window - reserve");
    // A larger GenerationSettings::max_tokens raises the reserve.
    core::ContextInput input{.generation = core::GenerationSettings{.max_tokens = 500, .temperature = {}}};
    check(*manager.input_budget(input).value() == 500, "max_tokens raises the reserve");
    input.generation->max_tokens = 50;
    check(*manager.input_budget(input).value() == 900, "a smaller max_tokens keeps the configured reserve");
    input.generation->max_tokens = 1000;
    const auto overflow = manager.input_budget(input);
    check(!overflow && overflow.error().code == ErrorCode::context_overflow, "reserve leaves no room -> overflow");

    // The safety margin is rounded up.
    const core::ContextManager margin({.max_context_tokens = 1001, .reserved_output_tokens = 0,
                                       .safety_margin_percent = 10});
    check(*margin.input_budget({}).value() == 900, "1001 - ceil(100.1) = 900");

    // The model's window is used only when the configuration has none.
    const core::ContextManager fallback({.reserved_output_tokens = 100, .safety_margin_percent = 0});
    check(!fallback.input_budget({}).value(), "no window -> no limit");
    check(*fallback.input_budget({.model_context_window = 300}).value() == 200, "model window used");
    check(*manager.input_budget({.model_context_window = 300}).value() == 900, "configured window wins");
}

void test_config_validation() {
    check(core::validate_context_config({}).has_value(), "defaults valid");
    check(!core::validate_context_config({.safety_margin_percent = 91}), "margin above 90 rejected");
    check(!core::validate_context_config({.max_context_tokens = 0}), "zero window rejected");
    check(!core::validate_context_config({.max_context_tokens = 1000, .reserved_output_tokens = 900}),
          "reserve filling the usable window rejected");
    const auto bad = core::ContextManager({.max_context_tokens = 0}).select({});
    check(!bad && bad.error().code == ErrorCode::invalid_argument, "select reports an invalid config");
}

void test_no_limit_selects_everything() {
    const auto history = three_turns();
    const core::ContextManager manager({.estimator = std::make_shared<FixedEstimator>()});
    const auto selection = manager.select({.system_instruction = "S", .history = history});
    check(selection && selection->first_message == 0 && !selection->input_budget, "whole history without a window");
    check(selection->estimated_input_tokens == 910, "estimate still reported");
}

void test_builder() {
    const auto history = three_turns();
    const std::vector<core::ToolDefinition> tools{{"weather", "Weather", {{"type", "object"}}}};
    const core::ContextBuilder builder(budget_config(715));
    const auto built = builder.build({.model = "m",
                                      .system_instruction = "Be brief.",
                                      .history = history,
                                      .tools = tools,
                                      .generation = core::GenerationSettings{.max_tokens = 64, .temperature = 0.5},
                                      .api_key = "sk-test"});
    check(built.has_value(), "built");
    const auto& request = built->request;
    check(request.model == "m" && request.system_instruction == "Be brief." && request.api_key == "sk-test",
          "model, system instruction, key");
    check(request.tools.data() == tools.data() && request.tools.size() == 1, "tools passed through");
    check(request.generation && request.generation->max_tokens == 64 && request.generation->temperature == 0.5,
          "generation passed through");
    // 10 + 5 (tool) + 500 + 200 = 715: turns B and C.
    check(built->selection.first_message == 2 && request.messages.size() == 7, "window of turns B and C");
    check(request.messages.data() == history.data() + 2, "messages are a view, not a copy");
    const auto& calling = request.messages[1];
    check(calling.tool_calls[0].id == "c1" && calling.tool_calls[0].raw_arguments == R"({"city":"Kyiv"})",
          "tool call id and raw arguments kept");
    check(calling.provider_data && calling.provider_data->data[0]["thoughtSignature"] == "sig",
          "ProviderData (Gemini signatures) kept");

    const auto overflow = core::ContextBuilder(budget_config(714))
                              .build({.system_instruction = "Be brief.", .history = history, .tools = tools});
    check(overflow.has_value() && overflow->selection.first_message == 7, "smaller budget -> newest turn only");
}

void test_heuristic_estimator() {
    const core::HeuristicTokenEstimator estimator;
    check(estimator.estimate_system("") == 0, "empty system instruction is free");
    check(estimator.tokens_for_bytes(0) == 0 && estimator.tokens_for_bytes(1) == 1 &&
              estimator.tokens_for_bytes(3) == 1 && estimator.tokens_for_bytes(4) == 2,
          "bytes / 3, rounded up");
    check(estimator.estimate_message(ChatMessage::user_message(std::string(300, 'x'))) == 100 + 8,
          "text bytes plus message overhead");

    // Tool results and arguments count their JSON size; provider data adds more.
    const auto small = estimator.estimate_message(ChatMessage::tool_message("c", "t", {{"v", 1}}));
    const auto large = estimator.estimate_message(ChatMessage::tool_message("c", "t", {{"v", std::string(3000, 'y')}}));
    check(large >= small + 1000, "tool result size counted");
    auto with_data = ChatMessage::assistant_message("hi");
    const auto plain = estimator.estimate_message(with_data);
    with_data.provider_data = core::ProviderData{"Gemini", json::array({{{"text", std::string(300, 'z')}}})};
    check(estimator.estimate_message(with_data) >= plain + 100, "provider data counted");
    const std::vector<core::ToolDefinition> tools{{"a", std::string(90, 'd'), {{"type", "object"}}}};
    check(estimator.estimate_tools(tools) >= 16 + 30, "tool definitions counted");

    // Conservative for English: more tokens than a typical ~4 bytes/token tokenizer.
    const std::string english =
        "The quick brown fox jumps over the lazy dog while the context manager counts tokens. ";
    std::string text;
    for (int i = 0; i < 100; ++i)
        text += english;
    check(estimator.estimate_message(ChatMessage::user_message(text)) > text.size() / 4,
          "over-counts English relative to 4 bytes/token");

    const core::HeuristicTokenEstimator custom({.bytes_per_token = 0});
    check(custom.tokens_for_bytes(5) == 5, "bytes_per_token below 1 treated as 1");
}

void test_json_size() {
    const json samples[] = {json(nullptr), json(true), json(false), json(0), json(-42), json(1234567890123ULL),
                            json("text"), json::array(), json::object(),
                            json{{"a", 1}, {"bb", json::array({1, 2, json{{"c", nullptr}}})}, {"d", "x"}}};
    for (const auto& sample : samples)
        check(core::approximate_json_size(sample) == sample.dump().size(),
              "approximate_json_size matches dump() for " + sample.dump());
    check(core::approximate_json_size(json(0.5)) >= json(0.5).dump().size(), "float size is an upper bound");

    // Deep nesting does not exhaust the stack.
    json deep = json::array();
    for (int i = 0; i < 100000; ++i)
        deep = json::array({std::move(deep)});
    check(core::approximate_json_size(deep) == 2 * 100001, "deeply nested value measured iteratively");
}

void test_custom_estimator_is_used() {
    struct Counting final : core::ITokenEstimator {
        mutable std::size_t calls = 0;
        std::size_t estimate_system(std::string_view) const noexcept override { return 0; }
        std::size_t estimate_message(const ChatMessage&) const noexcept override { ++calls; return 1; }
        std::size_t estimate_tools(std::span<const core::ToolDefinition>) const noexcept override { return 0; }
    };
    auto estimator = std::make_shared<Counting>();
    const auto history = three_turns();
    const core::ContextManager manager({.max_context_tokens = 1000, .reserved_output_tokens = 1,
                                        .safety_margin_percent = 0, .estimator = estimator});
    check(&manager.estimator() == estimator.get(), "custom estimator installed");
    check(manager.select({.history = history}).has_value() && estimator->calls == history.size(),
          "each message estimated once");
    check(dynamic_cast<const core::HeuristicTokenEstimator*>(&core::ContextManager().estimator()) != nullptr,
          "heuristic by default");
}

} // namespace

int main() {
    try {
        test_selection_prefers_recent_whole_turns();
        test_never_splits_turns_or_tool_groups();
        test_overflow();
        test_turn_boundary_at_history_start();
        test_malformed_history_rejected();
        test_history_not_mutated();
        test_budget_math();
        test_config_validation();
        test_no_limit_selects_everything();
        test_builder();
        test_heuristic_estimator();
        test_json_size();
        test_custom_estimator_is_used();
        std::cout << "All context manager tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "context manager test failed: " << error.what() << '\n';
        return 1;
    }
}
