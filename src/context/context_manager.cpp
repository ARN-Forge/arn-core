#include "arn/core/context/context_manager.hpp"

#include "providers/provider_utils.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace arn::core {

namespace {

constexpr unsigned max_safety_margin_percent = 90;

const std::shared_ptr<const ITokenEstimator>& default_estimator() {
    static const std::shared_ptr<const ITokenEstimator> shared = std::make_shared<const HeuristicTokenEstimator>();
    return shared;
}

// window minus the safety margin (rounded up), without overflow.
std::size_t usable_tokens(std::size_t window, unsigned margin_percent) {
    const std::size_t margin = (window / 100) * margin_percent + ((window % 100) * margin_percent + 99) / 100;
    return margin >= window ? 0 : window - margin;
}

std::string at(std::size_t index) {
    return "history[" + std::to_string(index) + "]";
}

// validate_history() that also returns the units for reuse.
Result<std::vector<detail::HistoryUnit>> checked_units(std::span<const ChatMessage> history) {
    for (std::size_t i = 0; i < history.size(); ++i) {
        if (history[i].role == Role::system)
            return fail(ErrorCode::invalid_argument,
                        at(i) + " is a system message; pass the system instruction separately.");
    }
    auto units = detail::message_units(history, 0);
    for (const auto& unit : units) {
        if (unit.complete)
            continue;
        if (history[unit.begin].role == Role::tool)
            return fail(ErrorCode::invalid_argument,
                        at(unit.begin) + " is a tool result without a matching tool call.");
        return fail(ErrorCode::invalid_argument,
                    "The tool calls at " + at(unit.begin) +
                        " are not answered exactly by the tool results that follow them.");
    }
    return units;
}

} // namespace

Result<void> validate_context_config(const ContextConfig& config) {
    if (config.safety_margin_percent > max_safety_margin_percent)
        return fail(ErrorCode::invalid_argument, "safety_margin_percent must be between 0 and 90.");
    if (config.max_context_tokens) {
        if (*config.max_context_tokens == 0)
            return fail(ErrorCode::invalid_argument, "max_context_tokens must be greater than 0.");
        if (config.reserved_output_tokens >=
            usable_tokens(*config.max_context_tokens, config.safety_margin_percent))
            return fail(ErrorCode::invalid_argument,
                        "reserved_output_tokens (" + std::to_string(config.reserved_output_tokens) +
                            ") leaves no room for input in a window of " +
                            std::to_string(*config.max_context_tokens) + " tokens with a " +
                            std::to_string(config.safety_margin_percent) + "% safety margin.");
    }
    return {};
}

Result<void> validate_history(std::span<const ChatMessage> history) {
    auto units = checked_units(history);
    if (!units)
        return fail(std::move(units.error()));
    return {};
}

ContextManager::ContextManager(ContextConfig config)
    : config_(std::move(config)),
      estimator_(config_.estimator ? config_.estimator : default_estimator()) {}

Result<std::optional<std::size_t>> ContextManager::input_budget(const ContextInput& input) const {
    if (auto valid = validate_context_config(config_); !valid)
        return fail(std::move(valid.error()));
    const auto window = config_.max_context_tokens ? config_.max_context_tokens : input.model_context_window;
    if (!window)
        return std::optional<std::size_t>{};

    std::size_t reserve = config_.reserved_output_tokens;
    if (input.generation && input.generation->max_tokens && *input.generation->max_tokens > 0)
        reserve = std::max(reserve, static_cast<std::size_t>(*input.generation->max_tokens));
    const std::size_t usable = usable_tokens(*window, config_.safety_margin_percent);
    if (reserve >= usable)
        return fail(ErrorCode::context_overflow,
                    "The output reserve of " + std::to_string(reserve) +
                        " tokens leaves no room for input in a context window of " + std::to_string(*window) +
                        " tokens (" + std::to_string(config_.safety_margin_percent) + "% safety margin).");
    return std::optional<std::size_t>{usable - reserve};
}

Result<ContextSelection> ContextManager::select(const ContextInput& input) const {
    auto budget = input_budget(input);
    if (!budget)
        return fail(std::move(budget.error()));
    auto units = checked_units(input.history);
    if (!units)
        return fail(std::move(units.error()));

    const auto& history = input.history;
    const ITokenEstimator& estimate = *estimator_;
    const std::size_t fixed = estimate.estimate_system(input.system_instruction) + estimate.estimate_tools(input.tools);

    if (!*budget) {
        std::size_t total = fixed;
        for (const auto& message : history)
            total += estimate.estimate_message(message);
        return ContextSelection{.first_message = 0,
                                .message_count = history.size(),
                                .estimated_input_tokens = total,
                                .input_budget = std::nullopt};
    }

    // Walk whole units from the newest; a turn boundary (a prompt, or the start
    // of the history) is a valid first message. Keep the oldest boundary that
    // still fits; totals only grow, so stop at the first one that does not.
    const std::size_t limit = **budget;
    std::size_t total = fixed;
    std::optional<std::size_t> newest_turn_total;
    std::optional<ContextSelection> best;
    if (history.empty() && fixed <= limit)
        best = ContextSelection{.estimated_input_tokens = fixed};
    for (auto unit = units->rbegin(); unit != units->rend(); ++unit) {
        for (std::size_t i = unit->begin; i < unit->end; ++i)
            total += estimate.estimate_message(history[i]);
        if (!unit->prompt && unit->begin != 0)
            continue;
        if (!newest_turn_total)
            newest_turn_total = total;
        if (total > limit)
            break;
        best = ContextSelection{.first_message = unit->begin,
                                .message_count = history.size() - unit->begin,
                                .estimated_input_tokens = total};
    }
    if (!best) {
        const std::size_t needed = newest_turn_total.value_or(fixed);
        return fail(ErrorCode::context_overflow,
                    "The request does not fit the context window: the system instruction, tools and the "
                    "newest turn need about " +
                        std::to_string(needed) + " tokens (estimate), the input budget is " +
                        std::to_string(limit) + " tokens.");
    }
    best->input_budget = limit;
    return *best;
}

ContextBuilder::ContextBuilder(ContextConfig config) : manager_(std::move(config)) {}

ContextBuilder::ContextBuilder(ContextManager manager) : manager_(std::move(manager)) {}

Result<BuiltRequest> ContextBuilder::build(const ContextInput& input) const {
    auto selection = manager_.select(input);
    if (!selection)
        return fail(std::move(selection.error()));
    return BuiltRequest{
        .request = ChatRequest{.model = input.model,
                               .messages = input.history.subspan(selection->first_message),
                               .tools = input.tools,
                               .generation = input.generation,
                               .api_key = input.api_key,
                               .system_instruction = input.system_instruction},
        .selection = *selection,
    };
}

} // namespace arn::core
