// Stage 6: ModelRouter (selection), fallback rules and RoutedChatModel.

#include "arn/core/agent/agent_session.hpp"
#include "arn/core/routing/model_router.hpp"
#include "arn/core/tool/tool_registry.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace {

using nlohmann::json;
using namespace std::chrono_literals;
namespace core = arn::core;
using core::ChatMessage;
using core::ErrorCode;
using core::LocationFilter;
using core::ModelLocation;
using core::ModelRef;
using core::Role;

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

core::Error error_with(ErrorCode code, std::optional<int> status = std::nullopt) {
    auto error = core::make_error(code, std::string(core::to_string(code)) + " happened");
    error.http_status = status;
    return error;
}

// A scripted model endpoint: each call runs the next step (the last repeats).
class Scripted final : public core::IChatModel {
public:
    using Step = std::function<core::Result<core::ChatResponse>(const core::ChatRequest&, const core::StreamCallbacks&,
                                                                std::stop_token)>;
    std::vector<Step> steps;
    std::mutex mutex;
    int calls{0};
    std::vector<std::string> models;
    std::vector<std::string> keys;
    const ChatMessage* messages{nullptr};

    core::Result<core::ChatResponse> chat(const core::ChatRequest& request, const core::StreamCallbacks& callbacks,
                                          std::stop_token stop) override {
        Step step;
        {
            std::lock_guard lock(mutex);
            models.emplace_back(request.model);
            keys.emplace_back(request.api_key);
            messages = request.messages.data();
            step = steps.empty() ? Step{} : steps[std::min<std::size_t>(calls, steps.size() - 1)];
            ++calls;
        }
        if (!step)
            return answer("ok")(request, callbacks, stop);
        return step(request, callbacks, stop);
    }

    static Step answer(std::string text) {
        return [text](const core::ChatRequest&, const core::StreamCallbacks& callbacks, std::stop_token)
                   -> core::Result<core::ChatResponse> {
            if (callbacks.on_text)
                callbacks.on_text(text);
            auto message = ChatMessage::assistant_message(text);
            message.provider_data = core::ProviderData{"Gemini", json::array({{{"thoughtSignature", "sig"}}})};
            return core::ChatResponse{.message = std::move(message),
                                      .usage = {.input_tokens = 11, .output_tokens = 3, .total_tokens = 14},
                                      .finish_reason = core::FinishReason::length};
        };
    }
    static Step failure(ErrorCode code, std::optional<int> status = std::nullopt) {
        return [=](const core::ChatRequest&, const core::StreamCallbacks&, std::stop_token)
                   -> core::Result<core::ChatResponse> { return core::fail(error_with(code, status)); };
    }
    static Step stream_then_fail(ErrorCode code) {
        return [=](const core::ChatRequest&, const core::StreamCallbacks& callbacks, std::stop_token)
                   -> core::Result<core::ChatResponse> {
            if (callbacks.on_text)
                callbacks.on_text("partial ");
            return core::fail(error_with(code));
        };
    }
};

struct World {
    std::shared_ptr<core::ProviderRegistry> registry = std::make_shared<core::ProviderRegistry>();
    std::shared_ptr<Scripted> local = std::make_shared<Scripted>();
    std::shared_ptr<Scripted> cloud_a = std::make_shared<Scripted>();
    std::shared_ptr<Scripted> cloud_b = std::make_shared<Scripted>();
    World() {
        check(registry->add({.id = "ollama", .model = local, .location = ModelLocation::local,
                             .models = {{.id = "qwen2.5:7b", .context_window = 32768, .supports_tools = true,
                                         .capabilities = {"code"},
                                         .resources = core::ModelResourceRequirements{.weights_bytes = 4'700'000'000}},
                                        {.id = "tiny:1b", .context_window = 2048, .supports_tools = false}}})
                  .has_value(),
              "add ollama");
        check(registry->add({.id = "alpha", .model = cloud_a, .location = ModelLocation::cloud, .api_key = "key-alpha",
                             .models = {{.id = "alpha-large", .context_window = 200000, .supports_tools = true,
                                         .capabilities = {"code", "vision"}},
                                        {.id = "shared-model"}}})
                  .has_value(),
              "add alpha");
        check(registry->add({.id = "beta", .model = cloud_b, .location = ModelLocation::cloud, .api_key = "key-beta",
                             .models = {{.id = "beta-chat", .supports_tools = true}, {.id = "shared-model"}}})
                  .has_value(),
              "add beta");
        check(registry->add({.id = "mystery", .model = std::make_shared<Scripted>(),
                             .models = {{.id = "unknown-place"}}})
                  .has_value(),
              "add a provider of unknown location");
    }
};

std::vector<std::string> labels(const core::RoutePlan& plan) {
    std::vector<std::string> out;
    for (const auto& candidate : plan.candidates)
        out.push_back(candidate.model.provider_id + "/" + candidate.model.id);
    return out;
}

// ---- Selection -------------------------------------------------------------------------

void test_selection() {
    World w;
    const core::ModelRouter router(w.registry);
    using List = std::vector<std::string>;

    // Explicit ID, with and without provider prefix; ambiguous IDs follow provider order.
    check(labels(*router.plan({}, {.model = "alpha-large"})) == List{"alpha/alpha-large"}, "explicit model ID");
    check(labels(*router.plan({}, {.model = "beta/shared-model"})) == List{"beta/shared-model"}, "provider/model");
    check(labels(*router.plan({}, {.model = "shared-model"})) == List{"alpha/shared-model"}, "first by registration");
    check(labels(*router.plan({.preferred_providers = {"beta"}}, {.model = "shared-model"})) ==
              List{"beta/shared-model"},
          "first by provider priority");
    check(labels(*router.plan({}, {.model = "ollama/qwen2.5:7b"})) == List{"ollama/qwen2.5:7b"},
          "colons in model IDs are fine");
    check(labels(*router.plan({}, {.model = "beta/undeclared-model"})) == List{"beta/undeclared-model"},
          "explicit undeclared model of a known provider (custom endpoints)");

    // Policy: preferred, then fallbacks in order; no automatic candidates.
    core::RoutingPolicy policy{.preferred_model = ModelRef{"ollama", "qwen2.5:7b"},
                               .fallback_models = {{"beta", "beta-chat"}, {"alpha", "alpha-large"}}};
    check(labels(*router.plan(policy)) == List{"ollama/qwen2.5:7b", "beta/beta-chat", "alpha/alpha-large"},
          "preferred then fallbacks");
    // An explicit request model comes first.
    check(labels(*router.plan(policy, {.model = "alpha/shared-model"})).front() == "alpha/shared-model",
          "request model first");

    // Automatic candidates: everything, ordered by provider priority.
    const core::RoutingPolicy automatic{.preferred_providers = {"beta"}, .allow_automatic_candidates = true};
    const auto all = labels(*router.plan(automatic));
    check(all.size() == 7 && all[0] == "beta/beta-chat" && all[1] == "beta/shared-model" && all[2] == "ollama/qwen2.5:7b",
          "automatic candidates by provider priority");
    check(labels(*router.plan({})).size() == 7, "no model named: policy-based selection over all models");

    // Location filters: unknown location never passes a filter.
    const auto local = labels(*router.plan({.location = LocationFilter::local_only, .allow_automatic_candidates = true}));
    check(local == List{"ollama/qwen2.5:7b", "ollama/tiny:1b"}, "local only");
    const auto cloud = router.plan({.location = LocationFilter::cloud_only, .allow_automatic_candidates = true});
    check(labels(*cloud).size() == 4 &&
              std::ranges::any_of(cloud->rejected, [](const auto& r) { return r.reason == "location unknown (cloud only)"; }),
          "cloud only; unknown location rejected with a reason");

    // Capabilities: known mismatch excluded, unknown allowed unless required to be known.
    const auto tools = labels(*router.plan({.required_tools = true, .allow_automatic_candidates = true}));
    check(std::ranges::find(tools, "ollama/tiny:1b") == tools.end() &&
              std::ranges::find(tools, "alpha/shared-model") != tools.end(),
          "tools: known false excluded, unknown kept");
    const auto implied = labels(*router.plan({.allow_automatic_candidates = true}, {.has_tools = true}));
    check(std::ranges::find(implied, "ollama/tiny:1b") == implied.end(), "a request with tools implies the requirement");
    const auto strict = labels(*router.plan({.required_tools = true, .require_known_capabilities = true,
                                             .allow_automatic_candidates = true}));
    check(strict == List{"ollama/qwen2.5:7b", "alpha/alpha-large", "beta/beta-chat"}, "require known capabilities");
    const auto vision = labels(*router.plan({.required_capabilities = {"vision"}, .allow_automatic_candidates = true}));
    check(std::ranges::find(vision, "alpha/alpha-large") != vision.end() &&
              std::ranges::find(vision, "ollama/qwen2.5:7b") == vision.end() &&
              std::ranges::find(vision, "ollama/tiny:1b") != vision.end(),
          "capability tags: a model listing other tags lacks the tag; a model listing none is unknown");
    check(labels(*router.plan({.required_capabilities = {"vision"}, .require_known_capabilities = true,
                               .allow_automatic_candidates = true})) == List{"alpha/alpha-large"},
          "capability tags, known only");

    // Context window.
    const auto wide = labels(*router.plan({.min_context_window = 100000, .allow_automatic_candidates = true}));
    check(std::ranges::find(wide, "ollama/qwen2.5:7b") == wide.end() &&
              std::ranges::find(wide, "alpha/alpha-large") != wide.end() &&
              std::ranges::find(wide, "beta/beta-chat") != wide.end(),
          "context window: known too small excluded, unknown kept");

    // Resources: a local model that cannot fit is skipped; unknown stays.
    core::SystemResources small_device{.os = "linux", .total_memory_bytes = 4'000'000'000,
                                       .available_memory_bytes = 3'000'000'000};
    const auto fit = router.plan({.location = LocationFilter::local_only, .allow_automatic_candidates = true,
                                  .resources = small_device});
    check(labels(*fit) == List{"ollama/tiny:1b"} && fit->rejected.front().reason.starts_with("insufficient resources"),
          "insufficient local model skipped");

    // Nothing eligible: model_unavailable listing the reasons.
    const auto none = router.plan({.preferred_model = ModelRef{"ollama", "tiny:1b"}, .required_tools = true});
    check(!none && none.error().code == ErrorCode::model_unavailable &&
              none.error().message.find("ollama/tiny:1b (does not support tool calling)") != std::string::npos,
          "no eligible model: " + (none ? std::string() : none.error().message));
    const auto missing = router.plan({.preferred_model = ModelRef{"nowhere", "x"}});
    check(!missing && missing.error().message.find("not registered") != std::string::npos, "unknown provider");
    check(!router.plan({.max_attempts = 0}), "invalid policy");
}

void test_fallback_rules() {
    for (const auto code : {ErrorCode::network, ErrorCode::timeout, ErrorCode::rate_limited, ErrorCode::provider_error,
                            ErrorCode::quota_exceeded, ErrorCode::model_unavailable})
        check(core::fallback_allowed(error_with(code)), std::string("fallback on ") + std::string(core::to_string(code)));
    check(core::fallback_allowed(error_with(ErrorCode::invalid_request, 404)), "fallback on 404 (model not there)");
    for (const auto code : {ErrorCode::canceled, ErrorCode::invalid_request, ErrorCode::invalid_argument,
                            ErrorCode::authentication, ErrorCode::permission_denied, ErrorCode::invalid_configuration,
                            ErrorCode::invalid_tool_arguments, ErrorCode::tool_execution, ErrorCode::invalid_response,
                            ErrorCode::resource_exhausted, ErrorCode::internal, ErrorCode::context_overflow})
        check(!core::fallback_allowed(error_with(code, 400)), std::string("no fallback on ") +
                                                                  std::string(core::to_string(code)));
    check(core::fallback_allowed(error_with(ErrorCode::context_overflow), true), "context_overflow when allowed");
}

// ---- RoutedChatModel ---------------------------------------------------------------------

core::RoutingPolicy two_step() {
    return {.preferred_model = ModelRef{"alpha", "alpha-large"}, .fallback_models = {{"beta", "beta-chat"}}};
}

void test_routed_success_preserves_everything() {
    World w;
    core::RoutedChatModel router(w.registry, two_step());
    const std::vector<ChatMessage> conversation{ChatMessage::user_message("hi")};
    std::string streamed;
    const auto answer = router.chat({.model = "auto", .messages = conversation, .api_key = "caller-key"},
                                    {.on_text = [&](std::string_view d) { streamed += d; }});
    check(answer.has_value(), "routed answer");
    check(answer->message.text == "ok" && streamed == "ok", "streaming preserved");
    check(answer->usage.total_tokens == 14u && answer->finish_reason == core::FinishReason::length, "usage and finish reason");
    check(answer->message.provider_data && answer->message.provider_data->data[0]["thoughtSignature"] == "sig",
          "ProviderData preserved");
    check(w.cloud_a->models == std::vector<std::string>{"alpha-large"} && w.cloud_a->keys.front() == "key-alpha",
          "model ID and the provider's own key; caller key not forwarded");
    check(w.cloud_a->messages == conversation.data(), "history not copied");
    const auto route = router.last_route();
    check(route && route->provider_id == "alpha" && route->model_id == "alpha-large" && route->attempts == 1, "route");
}

void test_routed_fallback() {
    World w;
    w.cloud_a->steps = {Scripted::failure(ErrorCode::rate_limited)};
    core::RoutedChatModel router(w.registry, two_step());
    const std::vector<ChatMessage> conversation{ChatMessage::user_message("hi")};
    std::vector<std::string> progress;
    const auto answer = router.chat({.model = "auto", .messages = conversation},
                                    {.on_progress = [&](std::string_view p) { progress.emplace_back(p); }});
    check(answer && w.cloud_a->calls == 1 && w.cloud_b->calls == 1, "fell back once");
    check(w.cloud_b->keys.front() == "key-beta", "fallback uses the fallback provider's key");
    check(progress.size() == 1 && progress[0].find("alpha/alpha-large") != std::string::npos &&
              progress[0].find("rate_limited") != std::string::npos &&
              progress[0].find("beta/beta-chat") != std::string::npos,
          "the switch is reported");
    check(router.last_route()->provider_id == "beta" && router.last_route()->attempts == 2, "route after fallback");

    // Both fail: last error, own code, earlier attempts named.
    World both;
    both.cloud_a->steps = {Scripted::failure(ErrorCode::network)};
    both.cloud_b->steps = {Scripted::failure(ErrorCode::provider_error)};
    core::RoutedChatModel failing(both.registry, two_step());
    const auto failed = failing.chat({.model = "auto", .messages = conversation});
    check(!failed && failed.error().code == ErrorCode::provider_error &&
              failed.error().message.find("beta/beta-chat") != std::string::npos &&
              failed.error().message.find("earlier attempts: alpha/alpha-large: network") != std::string::npos,
          "final error keeps its code and the history of attempts: " + (failed ? "" : failed.error().message));

    // max_attempts.
    World limited;
    limited.cloud_a->steps = {Scripted::failure(ErrorCode::network)};
    auto policy = two_step();
    policy.max_attempts = 1;
    core::RoutedChatModel single(limited.registry, policy);
    check(!single.chat({.model = "auto", .messages = conversation}) && limited.cloud_b->calls == 0, "max_attempts = 1");
}

void test_no_fallback_cases() {
    const std::vector<ChatMessage> conversation{ChatMessage::user_message("hi")};
    struct Case {
        Scripted::Step first;
        ErrorCode code;
        const char* what;
    };
    const Case cases[] = {
        {Scripted::failure(ErrorCode::canceled), ErrorCode::canceled, "cancellation"},
        {Scripted::failure(ErrorCode::invalid_request, 400), ErrorCode::invalid_request, "invalid request"},
        {Scripted::failure(ErrorCode::authentication, 401), ErrorCode::authentication, "authentication"},
        {Scripted::failure(ErrorCode::permission_denied), ErrorCode::permission_denied, "permission"},
        {Scripted::stream_then_fail(ErrorCode::network), ErrorCode::network, "after partial streaming"},
    };
    for (const auto& c : cases) {
        World w;
        w.cloud_a->steps = {c.first};
        core::RoutedChatModel router(w.registry, two_step());
        std::string streamed;
        const auto result = router.chat({.model = "auto", .messages = conversation},
                                        {.on_text = [&](std::string_view d) { streamed += d; }});
        check(!result && result.error().code == c.code, std::string("code kept: ") + c.what);
        check(w.cloud_b->calls == 0, std::string("no fallback: ") + c.what);
    }
    // 404 (model not available there) does fall back.
    World w;
    w.cloud_a->steps = {Scripted::failure(ErrorCode::invalid_request, 404)};
    core::RoutedChatModel router(w.registry, two_step());
    check(router.chat({.model = "auto", .messages = conversation}).has_value() && w.cloud_b->calls == 1, "404 falls back");
}

void test_cancellation() {
    World w;
    std::promise<void> entered;
    w.cloud_a->steps = {[&](const core::ChatRequest&, const core::StreamCallbacks&, std::stop_token stop)
                            -> core::Result<core::ChatResponse> {
        entered.set_value();
        for (int i = 0; i < 5000 && !stop.stop_requested(); ++i)
            std::this_thread::sleep_for(1ms);
        return core::fail(stop.stop_requested() ? error_with(ErrorCode::canceled) : error_with(ErrorCode::network));
    }};
    core::RoutedChatModel router(w.registry, two_step());
    const std::vector<ChatMessage> conversation{ChatMessage::user_message("hi")};
    std::stop_source stop;
    auto running = std::async(std::launch::async, [&] {
        return router.chat({.model = "auto", .messages = conversation}, {}, stop.get_token());
    });
    entered.get_future().wait();
    stop.request_stop();
    check(running.wait_for(5s) == std::future_status::ready, "stop reaches the active provider");
    const auto result = running.get();
    check(!result && result.error().code == ErrorCode::canceled && w.cloud_b->calls == 0,
          "cancellation is never followed by a fallback");

    // cancel_active_request() works the same way.
    World again;
    std::promise<void> started;
    again.cloud_a->steps = {[&](const core::ChatRequest&, const core::StreamCallbacks&, std::stop_token token)
                                -> core::Result<core::ChatResponse> {
        started.set_value();
        for (int i = 0; i < 5000 && !token.stop_requested(); ++i)
            std::this_thread::sleep_for(1ms);
        return core::fail(error_with(token.stop_requested() ? ErrorCode::canceled : ErrorCode::network));
    }};
    core::RoutedChatModel second(again.registry, two_step());
    auto call = std::async(std::launch::async, [&] { return second.chat({.model = "auto", .messages = conversation}); });
    started.get_future().wait();
    second.cancel_active_request();
    const auto canceled = call.get();
    check(!canceled && canceled.error().code == ErrorCode::canceled && again.cloud_b->calls == 0, "cancel_active_request");
}

// ---- Streaming and fallback (final verification) ------------------------------

// Streams `chunks`, then fails with `code` (or succeeds when code is unset).
Scripted::Step chunks_then(std::vector<std::string> chunks, std::optional<ErrorCode> code) {
    return [=](const core::ChatRequest&, const core::StreamCallbacks& callbacks, std::stop_token)
               -> core::Result<core::ChatResponse> {
        std::string text;
        for (const auto& chunk : chunks) {
            text += chunk;
            if (callbacks.on_text)
                callbacks.on_text(chunk);
        }
        if (code)
            return core::fail(error_with(*code));
        return core::ChatResponse{.message = ChatMessage::assistant_message(text),
                                  .usage = {.total_tokens = 5},
                                  .finish_reason = core::FinishReason::stop};
    };
}

struct Observed {
    std::string text;
    std::vector<std::string> chunks;
    std::vector<std::string> switches; // progress lines announcing a fallback
    core::StreamCallbacks callbacks() {
        return {.on_text = [this](std::string_view d) {
                    text += d;
                    chunks.emplace_back(d);
                },
                .on_progress = [this](std::string_view p) {
                    if (p.find("falling back") != std::string_view::npos)
                        switches.emplace_back(p);
                }};
    }
};

void test_streaming_fallback_scenarios() {
    const std::vector<ChatMessage> conversation{ChatMessage::user_message("hi")};

    // A: error before the first chunk -> fallback as the policy allows.
    {
        World w;
        w.cloud_a->steps = {chunks_then({}, ErrorCode::rate_limited)};
        core::RoutedChatModel router(w.registry, two_step());
        Observed seen;
        const auto answer = router.chat({.model = "auto", .messages = conversation}, seen.callbacks());
        check(answer && w.cloud_b->calls == 1, "A: fallback before any chunk");
        check(seen.text == "ok" && seen.chunks == std::vector<std::string>{"ok"}, "A: only the second model's text");
        check(seen.switches.size() == 1, "A: exactly one switch reported");
    }
    // A': an empty chunk delivers nothing, so fallback is still allowed.
    {
        World w;
        w.cloud_a->steps = {chunks_then({""}, ErrorCode::network)};
        core::RoutedChatModel router(w.registry, two_step());
        Observed seen;
        const auto answer = router.chat({.model = "auto", .messages = conversation}, seen.callbacks());
        check(answer && w.cloud_b->calls == 1 && seen.text == "ok", "A': empty chunk does not block fallback");
    }
    // A'': chunks the application never received (no on_text) do not block fallback.
    {
        World w;
        w.cloud_a->steps = {chunks_then({"invisible"}, ErrorCode::network)};
        core::RoutedChatModel router(w.registry, two_step());
        const auto answer = router.chat({.model = "auto", .messages = conversation});
        check(answer && answer->message.text == "ok" && w.cloud_b->calls == 1, "A'': nothing delivered, fallback ok");
    }

    // B: one chunk delivered, then an error that would allow fallback -> no fallback.
    {
        World w;
        w.cloud_a->steps = {chunks_then({"Hel"}, ErrorCode::network)};
        core::RoutedChatModel router(w.registry, two_step());
        Observed seen;
        const auto result = router.chat({.model = "auto", .messages = conversation}, seen.callbacks());
        check(!result && result.error().code == ErrorCode::network, "B: the error reaches the application");
        check(result.error().message.find("alpha/alpha-large") != std::string::npos &&
                  result.error().message.find("no fallback: part of the answer was already streamed") !=
                      std::string::npos,
              "B: the message says why there was no fallback");
        check(w.cloud_b->calls == 0 && seen.text == "Hel" && seen.chunks.size() == 1, "B: no second model, no repeat");
        check(seen.switches.empty(), "B: no switch reported");
        check(router.last_route()->model_id == "alpha-large" && router.last_route()->attempts == 1, "B: route");
    }
    // B': several chunks, then an error: each chunk delivered exactly once, no mixing.
    {
        World w;
        w.cloud_a->steps = {chunks_then({"one ", "two ", "three"}, ErrorCode::provider_error)};
        core::RoutedChatModel router(w.registry, two_step());
        Observed seen;
        const auto result = router.chat({.model = "auto", .messages = conversation}, seen.callbacks());
        check(!result && result.error().code == ErrorCode::provider_error && w.cloud_b->calls == 0,
              "B': no fallback after several chunks");
        check(seen.chunks == std::vector<std::string>{"one ", "two ", "three"}, "B': chunks in order, once");
    }
    // B'': the application's callback throws on the first chunk: the chunk was
    // handed over, so there is no fallback; the exception reaches the caller.
    {
        World w;
        w.cloud_a->steps = {chunks_then({"x"}, std::nullopt)};
        core::RoutedChatModel router(w.registry, two_step());
        bool threw = false;
        try {
            (void)router.chat({.model = "auto", .messages = conversation},
                              {.on_text = [](std::string_view) { throw std::runtime_error("display failed"); }});
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check(threw && w.cloud_b->calls == 0, "B'': a failing callback is not followed by a fallback");
    }

    // C: several chunks, then the user cancels -> canceled, no fallback.
    {
        World w;
        std::promise<void> streamed;
        w.cloud_a->steps = {[&](const core::ChatRequest&, const core::StreamCallbacks& callbacks, std::stop_token stop)
                                -> core::Result<core::ChatResponse> {
            for (const char* chunk : {"a", "b", "c"})
                callbacks.on_text(chunk);
            streamed.set_value();
            for (int i = 0; i < 5000 && !stop.stop_requested(); ++i)
                std::this_thread::sleep_for(1ms);
            return core::fail(error_with(stop.stop_requested() ? ErrorCode::canceled : ErrorCode::network));
        }};
        core::RoutedChatModel router(w.registry, two_step());
        Observed seen;
        std::stop_source stop;
        auto running = std::async(std::launch::async, [&] {
            return router.chat({.model = "auto", .messages = conversation}, seen.callbacks(), stop.get_token());
        });
        streamed.get_future().wait();
        stop.request_stop();
        check(running.wait_for(5s) == std::future_status::ready, "C: stop reaches the streaming model");
        const auto result = running.get();
        check(!result && result.error().code == ErrorCode::canceled, "C: canceled");
        check(w.cloud_b->calls == 0 && seen.text == "abc" && seen.switches.empty(), "C: no fallback, no repeat");
    }
    // C': a model that reports its interrupted stream as a network error after
    // the stop: the result is still `canceled`, and there is no fallback.
    {
        World w;
        std::promise<void> streamed;
        w.cloud_a->steps = {[&](const core::ChatRequest&, const core::StreamCallbacks&, std::stop_token stop)
                                -> core::Result<core::ChatResponse> {
            streamed.set_value();
            for (int i = 0; i < 5000 && !stop.stop_requested(); ++i)
                std::this_thread::sleep_for(1ms);
            return core::fail(error_with(ErrorCode::network)); // mislabeled interruption
        }};
        core::RoutedChatModel router(w.registry, two_step());
        std::stop_source stop;
        auto running = std::async(std::launch::async, [&] {
            return router.chat({.model = "auto", .messages = conversation}, {}, stop.get_token());
        });
        streamed.get_future().wait();
        stop.request_stop();
        const auto result = running.get();
        check(!result && result.error().code == ErrorCode::canceled && w.cloud_b->calls == 0,
              "C': cancellation is never turned into a provider error or a fallback");
    }

    // D: success -> the second model is never called.
    {
        World w;
        w.cloud_a->steps = {chunks_then({"fine ", "answer"}, std::nullopt)};
        core::RoutedChatModel router(w.registry, two_step());
        Observed seen;
        const auto answer = router.chat({.model = "auto", .messages = conversation}, seen.callbacks());
        check(answer && answer->message.text == "fine answer" && answer->usage.total_tokens == 5u &&
                  answer->finish_reason == core::FinishReason::stop,
              "D: answer, usage and finish reason");
        check(w.cloud_b->calls == 0 && seen.switches.empty() && seen.text == "fine answer", "D: no second model");
    }
}

// Tools are executed by AgentSession only after a successful response, so a
// fallback on the follow-up request never repeats them.
class CountingTool final : public core::ITool {
public:
    const core::ToolDefinition& definition() const noexcept override {
        static const core::ToolDefinition definition{"lookup", "Looks up", {{"type", "object"}},
                                                     core::ToolPermissions(core::ToolPermission::read)};
        return definition;
    }
    core::ToolResult execute(const json&, const core::ToolContext&) override {
        ++calls;
        return core::ToolResult::success({{"found", true}});
    }
    std::atomic<int> calls{0};
};

void test_session_integration() {
    World w;
    // alpha: first request asks for the tool; its follow-up request fails (rate
    // limited), so beta answers the follow-up.
    w.cloud_a->steps = {[](const core::ChatRequest&, const core::StreamCallbacks&, std::stop_token)
                            -> core::Result<core::ChatResponse> {
                            return core::ChatResponse{.message = ChatMessage::assistant_message(
                                                          "", {core::ToolCall{.id = "t1", .name = "lookup",
                                                                              .arguments = json::object(),
                                                                              .argument_error = {}, .raw_arguments = {}}})};
                        },
                        Scripted::failure(ErrorCode::rate_limited)};
    auto router = std::make_shared<core::RoutedChatModel>(w.registry, two_step());
    auto tools = std::make_shared<core::ToolRegistry>();
    auto tool = std::make_shared<CountingTool>();
    check(tools->register_tool(tool), "register tool");
    core::AgentSession session({.system_instruction = "S", .tool_policy = core::ToolPolicy{}});
    session.set_tools(tools);
    const auto configured = session.configure_provider(router, "");
    check(configured.ok && session.active_model() == "auto", "router configured without a key; model 'auto'");
    std::vector<std::string> progress;
    const auto answer = session.send("look it up", {.on_progress = [&](std::string_view p) { progress.emplace_back(p); }});
    check(answer && *answer == "ok", "turn completes");
    check(tool->calls == 1, "tool executed exactly once despite the fallback");
    check(w.cloud_a->calls == 2 && w.cloud_b->calls == 1, "follow-up fell back to beta");
    const auto history = session.history();
    check(history.size() == 4 && history[2].role == Role::tool && history[3].text == "ok", "history consistent");
    check(std::ranges::any_of(progress, [](const std::string& p) { return p.find("falling back") != std::string::npos; }),
          "fallback visible to the application");

    // Model listing for UIs, without network.
    const auto listed = router->list_models("", nullptr);
    check(listed.ok && listed.models.front() == "auto" &&
              std::ranges::find(listed.models, "ollama/qwen2.5:7b") != listed.models.end(),
          "list_models from the registry");
    check(router->model_capabilities("ollama/qwen2.5:7b").context_window == 32768u, "capabilities of a routed model");
}

// E: the first model fails (no streaming) after it had already produced a tool
// call internally. That call never reaches AgentSession, so nothing runs for
// it; the fallback model's own tool call runs exactly once.
class NamedCountingTool final : public core::ITool {
public:
    explicit NamedCountingTool(std::string name)
        : definition_{std::move(name), "Counts", {{"type", "object"}}, core::ToolPermissions{}} {}
    const core::ToolDefinition& definition() const noexcept override { return definition_; }
    core::ToolResult execute(const json&, const core::ToolContext&) override {
        ++calls;
        return core::ToolResult::success({{"tool", definition_.name}});
    }
    std::atomic<int> calls{0};

private:
    core::ToolDefinition definition_;
};

void test_tool_calls_not_repeated_on_fallback() {
    World w;
    std::atomic<bool> alpha_had_tool_call{false};
    w.cloud_a->steps = {[&](const core::ChatRequest&, const core::StreamCallbacks&, std::stop_token)
                            -> core::Result<core::ChatResponse> {
                            // A partial answer with a tool call exists inside the model...
                            alpha_had_tool_call = true;
                            // ...but the request fails before it is returned.
                            return core::fail(error_with(ErrorCode::rate_limited));
                        },
                        Scripted::answer("done")};
    w.cloud_b->steps = {[](const core::ChatRequest&, const core::StreamCallbacks&, std::stop_token)
                            -> core::Result<core::ChatResponse> {
        return core::ChatResponse{.message = ChatMessage::assistant_message(
                                      "", {core::ToolCall{.id = "t-beta", .name = "lookup", .arguments = json::object(),
                                                          .argument_error = {}, .raw_arguments = {}}})};
    }};
    auto tools = std::make_shared<core::ToolRegistry>();
    auto lookup = std::make_shared<NamedCountingTool>("lookup");
    auto dangerous = std::make_shared<NamedCountingTool>("dangerous");
    check(tools->register_tool(lookup) && tools->register_tool(dangerous), "register tools");
    auto router = std::make_shared<core::RoutedChatModel>(w.registry, two_step());
    core::AgentSession session({.system_instruction = "S", .tool_policy = core::ToolPolicy{}});
    session.set_tools(tools);
    check(session.configure_provider(router, "").ok, "configure");
    std::vector<std::string> switches;
    const auto answer = session.send("go", {.on_progress = [&](std::string_view p) {
                                         if (p.find("falling back") != std::string_view::npos)
                                             switches.emplace_back(p);
                                     }});
    check(answer && *answer == "done", "E: turn completes");
    check(alpha_had_tool_call && dangerous->calls == 0, "E: the failed attempt's tool call never ran");
    check(lookup->calls == 1, "E: the fallback model's tool call ran exactly once");
    check(w.cloud_a->calls == 2 && w.cloud_b->calls == 1, "E: follow-up request went back to the first model");
    check(switches.size() == 1, "E: exactly one real switch reported");
    const auto history = session.history();
    check(history.size() == 4 && history[1].tool_calls.size() == 1 && history[1].tool_calls[0].id == "t-beta" &&
              history[2].tool_call_id == "t-beta" && history[3].text == "done",
          "E: history holds only the delivered answer");
}

} // namespace

int main() {
    try {
        test_selection();
        test_fallback_rules();
        test_routed_success_preserves_everything();
        test_routed_fallback();
        test_no_fallback_cases();
        test_cancellation();
        test_streaming_fallback_scenarios();
        test_session_integration();
        test_tool_calls_not_repeated_on_fallback();
        std::cout << "All model router tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "model router test failed: " << error.what() << '\n';
        return 1;
    }
}
