#include "provider_utils.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <set>
#include <utility>

namespace arn::core::detail {

std::string error_message(const nlohmann::json& body) {
    if (const auto error = body.find("error"); error != body.end()) {
        if (error->is_string())
            return error->get<std::string>();
        if (error->is_object())
            return error->value("message", error->dump());
    }
    return body.value("message", "Unknown API error");
}

ApiResult parse_error(int status, const std::string& provider, const std::string& response_body) {
    try {
        return {false, provider + " returned HTTP " + std::to_string(status) + ": " +
                           error_message(nlohmann::json::parse(response_body))};
    } catch (const std::exception&) {
        return {false, provider + " returned HTTP " + std::to_string(status)};
    }
}

std::string redact_secret(std::string text, std::string_view secret) {
    if (secret.empty())
        return text;
    constexpr std::string_view marker = "[redacted]";
    for (std::size_t pos = 0; (pos = text.find(secret, pos)) != std::string::npos;) {
        text.replace(pos, secret.size(), marker);
        pos += marker.size();
    }
    return text;
}

namespace {

// Cuts `text` to at most `limit` bytes without splitting a UTF-8 sequence.
std::string bounded(std::string text, std::size_t limit) {
    if (text.size() <= limit)
        return text;
    std::size_t cut = limit;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80)
        --cut;
    text.resize(cut);
    text += "...";
    return text;
}

} // namespace

Error provider_failure(ErrorCode code, std::string message, std::string_view provider,
                       std::string_view secret) {
    // Redact first, so truncation can never leave part of a key behind.
    auto error = make_error(code, bounded(redact_secret(std::move(message), secret),
                                          max_error_detail_bytes));
    error.provider = std::string(provider);
    return error;
}

Error http_failure(int status, std::string_view body, std::string_view provider,
                   std::string_view secret, std::optional<std::chrono::milliseconds> retry_after) {
    const auto classified = classify_http_status(status, body);
    auto error = provider_failure(
        classified.code, parse_error(status, std::string(provider), std::string(body)).message,
        provider, secret);
    error.http_status = status;
    error.retryable = classified.retryable;
    error.retry_after = retry_after;
    return error;
}

Error canceled_error(std::string_view provider) {
    auto error = make_error(ErrorCode::canceled, "Request cancelled.");
    error.provider = std::string(provider);
    return error;
}

ModelTurn turn_failure(Error error) {
    ModelTurn turn;
    turn.ok = false;
    turn.error_message = error.message;
    turn.cancelled = error.code == ErrorCode::canceled;
    turn.error = std::move(error);
    return turn;
}

ApiResult api_failure(Error error) {
    ApiResult result;
    result.ok = false;
    result.message = error.message;
    result.cancelled = error.code == ErrorCode::canceled;
    result.error = std::move(error);
    return result;
}

void trim_history(nlohmann::json& history, std::size_t keep_from) {
    while (history.size() > max_history_entries) {
        history.erase(history.begin() + static_cast<nlohmann::json::difference_type>(keep_from));
    }
}

namespace {

std::string_view role_of(const nlohmann::json& entry) {
    if (!entry.is_object())
        return {};
    const auto role = entry.find("role");
    return role != entry.end() && role->is_string()
        ? std::string_view(role->get_ref<const std::string&>())
        : std::string_view{};
}

std::size_t count_parts(const nlohmann::json& entry, const char* key) {
    if (!entry.is_object())
        return 0;
    const auto parts = entry.find("parts");
    if (parts == entry.end() || !parts->is_array())
        return 0;
    std::size_t count = 0;
    for (const auto& part : *parts)
        count += part.is_object() && part.contains(key) ? 1 : 0;
    return count;
}

std::vector<HistoryUnit> openai_units(const nlohmann::json& messages, std::size_t from) {
    std::vector<HistoryUnit> units;
    for (std::size_t i = from; i < messages.size();) {
        const auto role = role_of(messages[i]);
        const nlohmann::json* calls = nullptr;
        if (role == "assistant") {
            const auto it = messages[i].find("tool_calls");
            if (it != messages[i].end() && it->is_array() && !it->empty())
                calls = &*it;
        }
        if (calls) {
            std::multiset<std::string> pending;
            for (const auto& call : *calls)
                pending.insert(call.is_object() && call.contains("id") && call["id"].is_string()
                                   ? call["id"].get<std::string>()
                                   : std::string{});
            std::size_t end = i + 1;
            bool matched = true;
            for (; end < messages.size() && role_of(messages[end]) == "tool"; ++end) {
                const auto& message = messages[end];
                const auto id = message.contains("tool_call_id") && message["tool_call_id"].is_string()
                    ? message["tool_call_id"].get<std::string>()
                    : std::string{};
                const auto found = pending.find(id);
                if (found == pending.end())
                    matched = false;
                else
                    pending.erase(found);
            }
            units.push_back({i, end, false, matched && pending.empty()});
            i = end;
        } else {
            // A tool result here has no preceding tool call: it is an orphan.
            units.push_back({i, i + 1, role == "user", role != "tool"});
            ++i;
        }
    }
    return units;
}

std::vector<HistoryUnit> gemini_units(const nlohmann::json& contents, std::size_t from) {
    std::vector<HistoryUnit> units;
    for (std::size_t i = from; i < contents.size();) {
        const auto calls = count_parts(contents[i], "functionCall");
        const auto responses_here = count_parts(contents[i], "functionResponse");
        if (calls > 0 && role_of(contents[i]) == "model") {
            std::size_t end = i + 1;
            std::size_t responses = 0;
            for (; end < contents.size() && role_of(contents[end]) == "user" &&
                   count_parts(contents[end], "functionResponse") > 0;
                 ++end)
                responses += count_parts(contents[end], "functionResponse");
            units.push_back({i, end, false, responses == calls});
            i = end;
        } else {
            const bool user = role_of(contents[i]) == "user";
            // A function response without a preceding function call is an orphan.
            units.push_back({i, i + 1, user && responses_here == 0, responses_here == 0});
            ++i;
        }
    }
    return units;
}

} // namespace

// Same unit rules for the provider-neutral history (Stage 3). Shared by
// history trimming and by ContextManager's context selection (Stage 4).
std::vector<HistoryUnit> message_units(std::span<const ChatMessage> messages, std::size_t from) {
    std::vector<HistoryUnit> units;
    units.reserve(messages.size() > from ? messages.size() - from : 0);
    // Call ids not yet answered by a result (a multiset: ids may repeat or be
    // empty). Linear search is fine: a message requests only a few tools.
    std::vector<std::string_view> pending;
    for (std::size_t i = from; i < messages.size();) {
        const auto& message = messages[i];
        if (message.role == Role::assistant && !message.tool_calls.empty()) {
            pending.clear();
            for (const auto& call : message.tool_calls)
                pending.push_back(call.id);
            std::size_t end = i + 1;
            bool matched = true;
            for (; end < messages.size() && messages[end].role == Role::tool; ++end) {
                const auto found = std::ranges::find(pending, std::string_view(messages[end].tool_call_id));
                if (found == pending.end()) {
                    matched = false;
                } else {
                    *found = pending.back();
                    pending.pop_back();
                }
            }
            units.push_back({i, end, false, matched && pending.empty()});
            i = end;
        } else {
            // A tool result here has no preceding tool call: it is an orphan.
            units.push_back({i, i + 1, message.role == Role::user, message.role != Role::tool});
            ++i;
        }
    }
    return units;
}

namespace {

// An empty container of the same kind (a JSON array for JSON histories).
nlohmann::json empty_like(const nlohmann::json&) { return nlohmann::json::array(); }
std::vector<ChatMessage> empty_like(const std::vector<ChatMessage>&) { return {}; }

template <class History>
void erase_range(History& history, std::size_t first, std::size_t last) {
    using Diff = typename History::difference_type;
    if (first < last)
        history.erase(history.begin() + static_cast<Diff>(first),
                      history.begin() + static_cast<Diff>(last));
}

// The Stage 0 trimming algorithm, shared by JSON (OpenAI, Gemini wire format)
// and provider-neutral histories.
template <class History, class Build>
std::size_t trim_units(History& history, std::size_t pinned, std::size_t max_entries, Build build) {
    const std::size_t original = history.size();
    auto units = build(history, pinned);

    // 1. Drop incomplete tool-call units and orphan tool results anywhere.
    if (std::ranges::any_of(units, [](const HistoryUnit& unit) { return !unit.complete; })) {
        History kept = empty_like(history);
        for (std::size_t i = 0; i < pinned; ++i)
            kept.push_back(std::move(history[i]));
        for (const auto& unit : units) {
            if (!unit.complete)
                continue;
            for (std::size_t i = unit.begin; i < unit.end; ++i)
                kept.push_back(std::move(history[i]));
        }
        history = std::move(kept);
        units = build(history, pinned);
    }

    // 2. Enforce the entry limit at unit boundaries.
    const std::size_t limit = std::max(max_entries, pinned);
    const std::size_t size = history.size();
    if (size <= limit)
        return original - history.size();

    // Remove the fewest whole oldest turns that make the rest fit.
    for (const auto& unit : units) {
        if (unit.prompt && pinned + (size - unit.begin) <= limit) {
            erase_range(history, pinned, unit.begin);
            return original - history.size();
        }
    }

    // Even the newest turn is too large: keep its prompt plus the newest
    // complete units that fit, or drop the turn if not even one unit fits.
    const auto last_prompt = std::find_if(units.rbegin(), units.rend(),
                                          [](const HistoryUnit& unit) { return unit.prompt; });
    if (last_prompt != units.rend()) {
        const auto prompt_index =
            static_cast<std::size_t>(std::distance(units.begin(), last_prompt.base()) - 1);
        const auto& prompt = units[prompt_index];
        const std::size_t prompt_size = prompt.end - prompt.begin;
        for (std::size_t q = prompt_index + 1; q < units.size(); ++q) {
            if (pinned + prompt_size + (size - units[q].begin) <= limit) {
                erase_range(history, prompt.end, units[q].begin);
                erase_range(history, pinned, prompt.begin);
                return original - history.size();
            }
        }
    }
    erase_range(history, pinned, history.size());
    return original - history.size();
}

} // namespace

std::size_t trim_openai_history(nlohmann::json& messages, std::size_t max_entries) {
    if (!messages.is_array())
        return 0;
    const std::size_t pinned = !messages.empty() && role_of(messages[0]) == "system" ? 1 : 0;
    return trim_units(messages, pinned, max_entries, openai_units);
}

std::size_t trim_gemini_history(nlohmann::json& contents, std::size_t max_entries) {
    if (!contents.is_array())
        return 0;
    return trim_units(contents, 0, max_entries, gemini_units);
}

std::size_t trim_messages(std::vector<ChatMessage>& messages, std::size_t max_entries) {
    const std::size_t pinned = !messages.empty() && messages.front().role == Role::system ? 1 : 0;
    return trim_units(messages, pinned, max_entries, message_units);
}

std::string lower_ascii(std::string value) {
    std::ranges::transform(value, value.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string https_unavailable_error(std::string_view endpoint) {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    (void)endpoint;
    return {};
#else
    const auto start = endpoint.find_first_not_of(" \t\r\n");
    if (start == std::string_view::npos ||
        lower_ascii(std::string(endpoint.substr(start, 8))) != "https://")
        return {};
    return "HTTPS endpoint configured, but this ARN Core build has no TLS support "
           "(built with ARN_CORE_WITH_TLS=OFF). Use an http:// endpoint such as a local "
           "Ollama or llama.cpp server, or rebuild with ARN_CORE_WITH_TLS=ON.";
#endif
}

std::string dump_with_history(nlohmann::json payload, const std::string& key,
                              nlohmann::json& history) {
    payload[key] = std::move(history);
    struct Restore {
        nlohmann::json& slot;
        nlohmann::json& history;
        ~Restore() { history = std::move(slot); }
    } restore{payload[key], history};
    return payload.dump();
}

ToolArguments parse_tool_arguments(std::string_view raw) {
    if (raw.find_first_not_of(" \t\r\n") == std::string_view::npos)
        return {};
    nlohmann::json parsed;
    try {
        parsed = nlohmann::json::parse(raw);
    } catch (const nlohmann::json::parse_error& error) {
        // what() is "[json.exception.parse_error.N] parse error at line L, column C: ...";
        // keep the location detail so the model can correct its output.
        std::string detail = error.what();
        if (const auto bracket = detail.find("] "); bracket != std::string::npos)
            detail.erase(0, bracket + 2);
        return {nlohmann::json::object(), "arguments are not valid JSON (" + detail + ")"};
    }
    if (!parsed.is_object())
        return {nlohmann::json::object(),
                std::string("arguments must be a JSON object, got ") + parsed.type_name()};
    return {std::move(parsed), {}};
}

ToolArguments gemini_tool_arguments(const nlohmann::json& function_call) {
    if (!function_call.is_object())
        return {nlohmann::json::object(), "function call is not a JSON object"};
    const auto args = function_call.find("args");
    if (args == function_call.end() || args->is_null())
        return {};
    if (!args->is_object())
        return {nlohmann::json::object(),
                std::string("arguments must be a JSON object, got ") + args->type_name()};
    return {*args, {}};
}

namespace {

// Gemini function declarations accept only a subset of OpenAPI Schema. In
// particular, the v1beta function-declaration endpoint rejects the standard
// JSON Schema `additionalProperties` keyword even though OpenAI-compatible
// providers accept and use it. Remove that keyword only from schema nodes in
// the Gemini wire representation; the ToolRegistry's canonical schema remains
// unchanged for validation and for OpenRouter/DeepSeek serialization.
nlohmann::json gemini_function_schema(const nlohmann::json& schema) {
    if (!schema.is_object())
        return schema;

    nlohmann::json result = schema;
    result.erase("additionalProperties");

    for (const auto key : {"properties", "$defs", "defs", "definitions"}) {
        const auto it = result.find(key);
        if (it == result.end() || !it->is_object())
            continue;
        for (auto& [_, child] : it->items())
            child = gemini_function_schema(child);
    }

    for (const auto key : {"items", "not"}) {
        const auto it = result.find(key);
        if (it != result.end() && it->is_object())
            *it = gemini_function_schema(*it);
    }

    for (const auto key : {"prefixItems", "anyOf", "oneOf", "allOf"}) {
        const auto it = result.find(key);
        if (it == result.end() || !it->is_array())
            continue;
        for (auto& child : *it)
            child = gemini_function_schema(child);
    }

    return result;
}

} // namespace

nlohmann::json tool_definitions_json(std::span<const ToolDefinition> tools) {
    nlohmann::json array = nlohmann::json::array();
    for (const auto& definition : tools)
        array.push_back({{"name", definition.name},
                         {"description", definition.description},
                         {"parameters", definition.parameter_schema}});
    return array;
}

nlohmann::json serialize_gemini_tools(std::span<const ToolDefinition> tools) {
    if (tools.empty())
        return nlohmann::json::array();

    auto declarations = tool_definitions_json(tools);
    for (auto& declaration : declarations) {
        const auto parameters = declaration.find("parameters");
        if (parameters != declaration.end())
            *parameters = gemini_function_schema(*parameters);
    }
    return nlohmann::json::array({{{"functionDeclarations", std::move(declarations)}}});
}

nlohmann::json serialize_gemini_tools(const ToolRegistry& tools) {
    return serialize_gemini_tools(tools.definitions());
}

nlohmann::json build_gemini_payload(const std::string& system_instruction,
                                    const nlohmann::json& contents,
                                    const ToolRegistry& tools,
                                    const GenerationSettings& generation) {
    return build_gemini_payload(system_instruction, nlohmann::json(contents), tools.definitions(), generation);
}

nlohmann::json build_gemini_payload(const std::string& system_instruction,
                                    nlohmann::json contents,
                                    std::span<const ToolDefinition> tools,
                                    const GenerationSettings& generation) {
    nlohmann::json payload = nlohmann::json::object();
    payload["contents"] = std::move(contents);
    if (!system_instruction.empty()) {
        payload["systemInstruction"] = {{"parts", {{{"text", system_instruction}}}}};
    }
    if (!tools.empty()) {
        payload["tools"] = serialize_gemini_tools(tools);
    }
    if (generation.max_tokens || generation.temperature) {
        nlohmann::json config = nlohmann::json::object();
        if (generation.max_tokens)
            config["maxOutputTokens"] = *generation.max_tokens;
        if (generation.temperature)
            config["temperature"] = *generation.temperature;
        payload["generationConfig"] = std::move(config);
    }
    return payload;
}

namespace {

// OpenAI-style sampling fields; unset fields are omitted.
void add_openai_generation(nlohmann::json& payload, const GenerationSettings& generation) {
    if (generation.max_tokens)
        payload["max_tokens"] = *generation.max_tokens;
    if (generation.temperature)
        payload["temperature"] = *generation.temperature;
}

// A non-negative integer field, or nullopt (never an invented value).
std::optional<std::uint64_t> token_count(const nlohmann::json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_integer())
        return std::nullopt;
    const auto value = it->get<std::int64_t>();
    if (value < 0)
        return std::nullopt;
    return static_cast<std::uint64_t>(value);
}

} // namespace

// ---- Response metadata (Stage 3) ----------------------------------------------------

FinishReason openai_finish_reason(std::string_view reason) {
    if (reason == "stop")
        return FinishReason::stop;
    if (reason == "length")
        return FinishReason::length;
    if (reason == "tool_calls" || reason == "function_call")
        return FinishReason::tool_calls;
    if (reason == "content_filter")
        return FinishReason::content_filter;
    return FinishReason::other;
}

FinishReason gemini_finish_reason(std::string_view reason) {
    if (reason == "STOP")
        return FinishReason::stop;
    if (reason == "MAX_TOKENS")
        return FinishReason::length;
    if (reason == "SAFETY" || reason == "RECITATION" || reason == "BLOCKLIST" ||
        reason == "PROHIBITED_CONTENT" || reason == "SPII")
        return FinishReason::content_filter;
    if (reason == "FINISH_REASON_UNSPECIFIED")
        return FinishReason::unknown;
    return FinishReason::other;
}

void read_openai_meta(const nlohmann::json& packet, ResponseMeta& meta) {
    if (!packet.is_object())
        return;
    if (const auto usage = packet.find("usage"); usage != packet.end() && usage->is_object()) {
        if (auto value = token_count(*usage, "prompt_tokens"))
            meta.usage.input_tokens = value;
        if (auto value = token_count(*usage, "completion_tokens"))
            meta.usage.output_tokens = value;
        if (auto value = token_count(*usage, "total_tokens"))
            meta.usage.total_tokens = value;
    }
    const auto choices = packet.find("choices");
    if (choices == packet.end() || !choices->is_array() || choices->empty() || !choices->front().is_object())
        return;
    const auto reason = choices->front().find("finish_reason");
    if (reason != choices->front().end() && reason->is_string())
        meta.finish_reason = openai_finish_reason(reason->get_ref<const std::string&>());
}

void read_gemini_meta(const nlohmann::json& packet, ResponseMeta& meta) {
    if (!packet.is_object())
        return;
    if (const auto usage = packet.find("usageMetadata"); usage != packet.end() && usage->is_object()) {
        if (auto value = token_count(*usage, "promptTokenCount"))
            meta.usage.input_tokens = value;
        if (auto value = token_count(*usage, "candidatesTokenCount"))
            meta.usage.output_tokens = value;
        if (auto value = token_count(*usage, "totalTokenCount"))
            meta.usage.total_tokens = value;
    }
    const auto candidates = packet.find("candidates");
    if (candidates == packet.end() || !candidates->is_array() || candidates->empty() ||
        !candidates->front().is_object())
        return;
    const auto reason = candidates->front().find("finishReason");
    if (reason != candidates->front().end() && reason->is_string())
        meta.finish_reason = gemini_finish_reason(reason->get_ref<const std::string&>());
}

// ---- Provider-neutral messages to wire formats (Stage 3) ----------------------------

nlohmann::json openai_messages(std::span<const ChatMessage> messages, bool system_role_supported) {
    return openai_messages({}, messages, system_role_supported);
}

nlohmann::json openai_messages(std::string_view system_instruction, std::span<const ChatMessage> messages,
                               bool system_role_supported) {
    nlohmann::json out = nlohmann::json::array();
    std::string merged_system; // models without a system role get it in the first user message
    if (!system_instruction.empty()) {
        if (system_role_supported)
            out.push_back({{"role", "system"}, {"content", system_instruction}});
        else
            merged_system = system_instruction;
    }
    for (const auto& message : messages) {
        switch (message.role) {
        case Role::system:
            if (message.text.empty())
                break;
            if (system_role_supported) {
                out.push_back({{"role", "system"}, {"content", message.text}});
            } else {
                if (!merged_system.empty())
                    merged_system += "\n\n";
                merged_system += message.text;
            }
            break;
        case Role::user: {
            nlohmann::json entry = nlohmann::json::object();
            entry["role"] = "user";
            if (merged_system.empty()) {
                entry["content"] = message.text;
            } else {
                entry["content"] = merged_system + "\n\n" + message.text;
                merged_system.clear();
            }
            out.push_back(std::move(entry));
            break;
        }
        case Role::assistant: {
            nlohmann::json entry = nlohmann::json::object();
            entry["role"] = "assistant";
            entry["content"] = message.text.empty() ? nlohmann::json(nullptr) : nlohmann::json(message.text);
            if (!message.tool_calls.empty()) {
                nlohmann::json calls = nlohmann::json::array();
                for (const auto& call : message.tool_calls) {
                    // The raw text is replayed so the model sees exactly what it sent,
                    // including malformed arguments.
                    std::string arguments = !call.raw_arguments.empty() ? call.raw_arguments
                        : call.arguments.is_null()                       ? std::string("{}")
                                                                         : call.arguments.dump();
                    calls.push_back({{"id", call.id},
                                     {"type", "function"},
                                     {"function", {{"name", call.name}, {"arguments", std::move(arguments)}}}});
                }
                entry["tool_calls"] = std::move(calls);
            }
            out.push_back(std::move(entry));
            break;
        }
        case Role::tool:
            out.push_back({{"role", "tool"},
                           {"tool_call_id", message.tool_call_id},
                           {"content", message.tool_result.is_string()
                                           ? message.tool_result.get<std::string>()
                                           : message.tool_result.dump()}});
            break;
        }
    }
    return out;
}

std::vector<ToolCall> tool_calls_from_openai(const nlohmann::json& calls) {
    std::vector<ToolCall> tool_calls;
    for (const auto& call : calls) {
        if (!call.is_object())
            continue;
        std::string call_id = call.value("id", "");
        std::string call_name;
        if (call.contains("function") && call["function"].is_object())
            call_name = call["function"].value("name", "");
        if (call_name.empty())
            continue;
        std::string args_str;
        if (call.contains("function") && call["function"].is_object() &&
            call["function"].contains("arguments")) {
            if (call["function"]["arguments"].is_string())
                args_str = call["function"]["arguments"].get<std::string>();
            else if (!call["function"]["arguments"].is_null())
                args_str = call["function"]["arguments"].dump();
        }
        // Malformed arguments are reported, never replaced by {}; the raw text
        // is kept so the model can see what it sent.
        auto parsed_arguments = parse_tool_arguments(args_str);
        tool_calls.push_back(ToolCall{.id = std::move(call_id),
                                      .name = std::move(call_name),
                                      .arguments = std::move(parsed_arguments.value),
                                      .argument_error = std::move(parsed_arguments.error),
                                      .raw_arguments = std::move(args_str)});
    }
    return tool_calls;
}

nlohmann::json gemini_contents(std::span<const ChatMessage> messages, std::string& system_instruction) {
    nlohmann::json contents = nlohmann::json::array();
    for (std::size_t i = 0; i < messages.size(); ++i) {
        const auto& message = messages[i];
        switch (message.role) {
        case Role::system:
            if (message.text.empty())
                break;
            if (!system_instruction.empty())
                system_instruction += "\n\n";
            system_instruction += message.text;
            break;
        case Role::user:
            contents.push_back({{"role", "user"}, {"parts", {{{"text", message.text}}}}});
            break;
        case Role::assistant: {
            nlohmann::json content = nlohmann::json::object();
            content["role"] = "model";
            // Gemini's own parts are replayed unchanged (they may carry signatures).
            if (message.provider_data && message.provider_data->provider == "Gemini" &&
                message.provider_data->data.is_array()) {
                content["parts"] = message.provider_data->data;
            } else {
                nlohmann::json parts = nlohmann::json::array();
                if (!message.text.empty())
                    parts.push_back({{"text", message.text}});
                for (const auto& call : message.tool_calls) {
                    nlohmann::json function_call = {
                        {"name", call.name},
                        {"args", call.arguments.is_object() ? call.arguments : nlohmann::json::object()}};
                    if (!call.id.empty())
                        function_call["id"] = call.id;
                    parts.push_back({{"functionCall", std::move(function_call)}});
                }
                if (parts.empty())
                    parts.push_back({{"text", ""}});
                content["parts"] = std::move(parts);
            }
            contents.push_back(std::move(content));
            break;
        }
        case Role::tool: {
            // Consecutive tool results become one user turn, as Gemini expects.
            nlohmann::json parts = nlohmann::json::array();
            for (; i < messages.size() && messages[i].role == Role::tool; ++i)
                parts.push_back({{"functionResponse", {{"name", messages[i].tool_name},
                                                       {"id", messages[i].tool_call_id},
                                                       {"response", messages[i].tool_result}}}});
            --i;
            contents.push_back({{"role", "user"}, {"parts", std::move(parts)}});
            break;
        }
        }
    }
    return contents;
}

void parse_gemini_stream_chunk(std::string_view event,
                               std::string& text_accumulator,
                               nlohmann::json& model_response_parts,
                               nlohmann::json& function_calls,
                               const TextStreamCallback& on_text,
                               ResponseMeta* meta) {
    try {
        const auto parsed = nlohmann::json::parse(event);
        const auto packets = parsed.is_array() ? parsed : nlohmann::json::array({parsed});
        for (const auto& packet : packets) {
            if (meta)
                read_gemini_meta(packet, *meta);
            const auto candidates_it = packet.find("candidates");
            if (candidates_it == packet.end() || !candidates_it->is_array() || candidates_it->empty())
                continue;
            const auto& first_candidate = (*candidates_it)[0];
            const auto content_it = first_candidate.find("content");
            if (content_it == first_candidate.end() || !content_it->is_object())
                continue;
            const auto parts_it = content_it->find("parts");
            if (parts_it == content_it->end() || !parts_it->is_array())
                continue;
            for (const auto& part : *parts_it) {
                model_response_parts.push_back(part);
                if (part.contains("text")) {
                    const auto chunk = part.at("text").get<std::string>();
                    text_accumulator += chunk;
                    if (on_text)
                        on_text(chunk);
                }
                if (part.contains("functionCall"))
                    function_calls.push_back(part.at("functionCall"));
            }
        }
    } catch (const std::exception&) {
        // Ignore malformed transient SSE data
    }
}

namespace {

// OpenAI-style function tools: [{"type":"function","function":{name,description,parameters}}].
nlohmann::json openai_tools_json(std::span<const ToolDefinition> tools) {
    auto result = nlohmann::json::array();
    for (auto& definition : tool_definitions_json(tools))
        result.push_back({{"type", "function"}, {"function", std::move(definition)}});
    return result;
}

} // namespace

nlohmann::json serialize_deepseek_tools(const ToolRegistry& tools) {
    return openai_tools_json(tools.definitions());
}

nlohmann::json build_deepseek_payload(const std::string& model,
                                      const nlohmann::json& messages,
                                      const ToolRegistry& tools,
                                      const GenerationSettings& generation) {
    return build_deepseek_payload(model, nlohmann::json(messages), tools.definitions(), generation);
}

nlohmann::json build_deepseek_payload(const std::string& model,
                                      nlohmann::json messages,
                                      std::span<const ToolDefinition> tools,
                                      const GenerationSettings& generation) {
    nlohmann::json payload = nlohmann::json::object();
    payload["model"] = model;
    payload["messages"] = std::move(messages);
    payload["stream"] = true;
    add_openai_generation(payload, generation);
    if (!tools.empty()) {
        payload["tools"] = openai_tools_json(tools);
        payload["tool_choice"] = "auto";
    }
    return payload;
}

namespace {

void accumulate_tool_call_delta(nlohmann::json& tool_calls, const nlohmann::json& change, std::size_t default_index) {
    if (!change.is_object())
        return;

    std::size_t index = default_index;
    if (change.contains("index") && change["index"].is_number()) {
        const auto raw_index = change["index"].get<std::int64_t>();
        if (raw_index >= 0) {
            index = static_cast<std::size_t>(raw_index);
        }
    }

    while (tool_calls.size() <= index) {
        tool_calls.push_back(nlohmann::json{
            {"id", ""},
            {"type", "function"},
            {"function", {{"name", ""}, {"arguments", ""}}}
        });
    }

    auto& call = tool_calls.at(index);
    if (!call.is_object()) {
        call = nlohmann::json{
            {"id", ""},
            {"type", "function"},
            {"function", {{"name", ""}, {"arguments", ""}}}
        };
    }
    if (!call.contains("function") || !call["function"].is_object()) {
        call["function"] = nlohmann::json{{"name", ""}, {"arguments", ""}};
    }
    if (!call["function"].contains("name") || !call["function"]["name"].is_string()) {
        call["function"]["name"] = "";
    }
    if (!call["function"].contains("arguments") || !call["function"]["arguments"].is_string()) {
        call["function"]["arguments"] = "";
    }
    if (!call.contains("id") || !call["id"].is_string()) {
        call["id"] = "";
    }
    if (!call.contains("type") || !call["type"].is_string()) {
        call["type"] = "function";
    }

    if (change.contains("id") && change["id"].is_string()) {
        const auto& id_chunk = change["id"].get_ref<const std::string&>();
        if (!id_chunk.empty()) {
            std::string current_id = call["id"].get<std::string>();
            current_id += id_chunk;
            call["id"] = std::move(current_id);
        }
    }

    if (change.contains("type") && change["type"].is_string()) {
        const auto& type_chunk = change["type"].get_ref<const std::string&>();
        if (!type_chunk.empty()) {
            call["type"] = type_chunk;
        }
    }

    if (change.contains("function") && change["function"].is_object()) {
        const auto& function = change["function"];
        if (function.contains("name") && function["name"].is_string()) {
            const auto& name_chunk = function["name"].get_ref<const std::string&>();
            if (!name_chunk.empty()) {
                std::string current_name = call["function"]["name"].get<std::string>();
                current_name += name_chunk;
                call["function"]["name"] = std::move(current_name);
            }
        }

        if (function.contains("arguments")) {
            if (function["arguments"].is_string()) {
                const auto& args_chunk = function["arguments"].get_ref<const std::string&>();
                if (!args_chunk.empty()) {
                    std::string current_args = call["function"]["arguments"].get<std::string>();
                    current_args += args_chunk;
                    call["function"]["arguments"] = std::move(current_args);
                }
            } else if (!function["arguments"].is_null()) {
                std::string current_args = call["function"]["arguments"].get<std::string>();
                if (current_args.empty()) {
                    call["function"]["arguments"] = function["arguments"].dump();
                }
            }
        }
    }
}

} // namespace

void parse_deepseek_stream_chunk(std::string_view event,
                                 std::string& text_accumulator,
                                 nlohmann::json& tool_calls,
                                 const TextStreamCallback& on_text,
                                 ResponseMeta* meta) {
    if (event == "[DONE]")
        return;
    try {
        const auto parsed = nlohmann::json::parse(event);
        const auto packets = parsed.is_array() ? parsed : nlohmann::json::array({parsed});
        for (const auto& packet : packets) {
            if (meta)
                read_openai_meta(packet, *meta);
            const auto choices_it = packet.find("choices");
            if (choices_it == packet.end() || !choices_it->is_array() || choices_it->empty())
                continue;
            const auto delta_it = (*choices_it)[0].find("delta");
            if (delta_it == (*choices_it)[0].end() || !delta_it->is_object())
                continue;
            const auto& delta = *delta_it;
            if (delta.contains("content") && !delta.at("content").is_null()) {
                const auto chunk = delta.at("content").get<std::string>();
                text_accumulator += chunk;
                if (on_text)
                    on_text(chunk);
            }
            std::size_t change_idx = 0;
            for (const auto& change : delta.value("tool_calls", nlohmann::json::array())) {
                accumulate_tool_call_delta(tool_calls, change, change_idx++);
            }
        }
    } catch (const std::exception&) {
        // Ignore malformed transient SSE data
    }
}

std::string join_api_path(std::string_view prefix, std::string_view path) {
    if (prefix.empty()) return std::string(path);
    if (path.empty()) return std::string(prefix);
    if (prefix.ends_with('/') && path.starts_with('/')) {
        return std::string(prefix.substr(0, prefix.size() - 1)) + std::string(path);
    }
    if (!prefix.ends_with('/') && !path.starts_with('/')) {
        return std::string(prefix) + "/" + std::string(path);
    }
    return std::string(prefix) + std::string(path);
}

std::vector<OpenRouterModelEntry> parse_openrouter_model_catalog(std::string_view body) {
    const auto document = nlohmann::json::parse(body);
    std::vector<OpenRouterModelEntry> entries;
    const nlohmann::json* items = nullptr;
    if (document.is_object()) {
        const auto data_it = document.find("data");
        if (data_it != document.end() && data_it->is_array()) {
            items = &(*data_it);
        } else {
            const auto models_it = document.find("models");
            if (models_it != document.end() && models_it->is_array()) {
                items = &(*models_it);
            }
        }
    } else if (document.is_array()) {
        items = &document;
    }
    if (!items)
        return entries;

    for (const auto& item : *items) {
        if (!item.is_object())
            continue;
        std::string id;
        if (item.contains("id") && item["id"].is_string()) {
            id = item["id"].get<std::string>();
        } else if (item.contains("name") && item["name"].is_string()) {
            id = item["name"].get<std::string>();
        }
        if (id.empty())
            continue;

        if (item.contains("architecture") && item["architecture"].is_object()) {
            const auto& arch = item["architecture"];
            if (arch.contains("modality") && arch["modality"].is_string()) {
                const auto modality = arch["modality"].get<std::string>();
                if (modality.find("embeddings") != std::string::npos ||
                    modality.find("image->image") != std::string::npos) {
                    continue;
                }
            }
        }

        ModelCapabilities caps;
        if (item.contains("supported_parameters") && item["supported_parameters"].is_array()) {
            const auto& params = item["supported_parameters"];
            if (!params.empty()) {
                bool has_tools = false;
                for (const auto& p : params) {
                    if (p.is_string() && p.get<std::string>() == "tools") {
                        has_tools = true;
                        break;
                    }
                }
                caps.supports_tools = has_tools;
            }
        }
        // Context window: top-level `context_length`, else top_provider's.
        const auto read_context = [](const nlohmann::json& object) -> std::optional<std::size_t> {
            const auto it = object.find("context_length");
            if (it != object.end() && it->is_number_unsigned() && it->get<std::uint64_t>() > 0)
                return static_cast<std::size_t>(it->get<std::uint64_t>());
            return std::nullopt;
        };
        caps.context_window = read_context(item);
        if (!caps.context_window) {
            const auto top = item.find("top_provider");
            if (top != item.end() && top->is_object())
                caps.context_window = read_context(*top);
        }

        std::string name = item.value("name", id);
        std::string desc = item.value("description", "");

        entries.push_back(OpenRouterModelEntry{
            .id = std::move(id),
            .name = std::move(name),
            .description = std::move(desc),
            .capabilities = caps
        });
    }

    std::ranges::sort(entries, [](const auto& a, const auto& b) { return a.id < b.id; });
    return entries;
}

nlohmann::json serialize_openrouter_tools(const ToolRegistry& tools) {
    return openai_tools_json(tools.definitions());
}

nlohmann::json build_openrouter_payload(const std::string& model,
                                        const nlohmann::json& messages,
                                        const ToolRegistry& tools,
                                        bool supports_tools,
                                        const GenerationSettings& generation,
                                        bool stream) {
    return build_openrouter_payload(model, nlohmann::json(messages), tools.definitions(),
                                    supports_tools, generation, stream);
}

nlohmann::json build_openrouter_payload(const std::string& model,
                                        nlohmann::json messages,
                                        std::span<const ToolDefinition> tools,
                                        bool supports_tools,
                                        const GenerationSettings& generation,
                                        bool stream) {
    nlohmann::json payload = nlohmann::json::object();
    payload["model"] = model;
    payload["messages"] = std::move(messages);
    payload["stream"] = stream;
    add_openai_generation(payload, generation);
    if (supports_tools && !tools.empty()) {
        payload["tools"] = openai_tools_json(tools);
        payload["tool_choice"] = "auto";
    }
    return payload;
}

void parse_openrouter_stream_chunk(std::string_view event,
                                   std::string& text_accumulator,
                                   nlohmann::json& tool_calls,
                                   const TextStreamCallback& on_text,
                                   std::string* stream_error,
                                   ResponseMeta* meta) {
    if (event == "[DONE]") return;
    // Callback exceptions are not JSON parse errors and must not be swallowed.
    const auto parsed = nlohmann::json::parse(event, nullptr, false);
    if (parsed.is_discarded()) return;
    const auto packets = parsed.is_array() ? parsed : nlohmann::json::array({parsed});
    for (const auto& packet : packets) {
        if (!packet.is_object()) continue;
        if (meta)
            read_openai_meta(packet, *meta);
        if (packet.contains("error") && !packet["error"].is_null()) {
            if (stream_error && stream_error->empty()) {
                const auto& error = packet["error"];
                if (error.is_string()) *stream_error = error.get<std::string>();
                else if (error.is_object() && error.contains("message") && error["message"].is_string())
                    *stream_error = error["message"].get<std::string>();
                else *stream_error = "Upstream reported an error.";
            }
            continue;
        }
        const auto choices_it = packet.find("choices");
        if (choices_it == packet.end() || !choices_it->is_array() || choices_it->empty()) continue;
        // ARN requests one completion; do not merge alternative choices together.
        const auto& choice = choices_it->front();
        if (!choice.is_object()) continue;
        const auto delta_it = choice.find("delta");
        const auto message_it = choice.find("message");
        const bool snapshot = message_it != choice.end() && message_it->is_object();
        const nlohmann::json* delta = snapshot ? &*message_it :
            (delta_it != choice.end() && delta_it->is_object() ? &*delta_it : nullptr);
        std::string chunk;
        const auto append_content = [&](const nlohmann::json& content) {
            if (content.is_string()) chunk += content.get_ref<const std::string&>();
            else if (content.is_array()) {
                for (const auto& part : content) {
                    if (!part.is_object()) continue;
                    const auto type = part.find("type");
                    const auto value = part.find("text");
                    if (type != part.end() && type->is_string() && *type == "text" &&
                        value != part.end() && value->is_string()) chunk += value->get_ref<const std::string&>();
                }
            }
        };
        if (delta && delta->contains("content")) append_content((*delta)["content"]);
        else if (choice.contains("text")) append_content(choice["text"]);
        if (snapshot && chunk.starts_with(text_accumulator)) chunk.erase(0, text_accumulator.size());
        if (!chunk.empty()) {
            text_accumulator += chunk;
            if (on_text) on_text(chunk);
        }
        if (delta && delta->contains("tool_calls") && (*delta)["tool_calls"].is_array()) {
            std::size_t index = 0;
            for (const auto& change : (*delta)["tool_calls"]) {
                if (snapshot) {
                    // A complete message replaces its calls, rather than concatenating their IDs twice.
                    if (index == 0) tool_calls = nlohmann::json::array();
                }
                accumulate_tool_call_delta(tool_calls, change, index++);
            }
        }
    }
}

} // namespace arn::core::detail
