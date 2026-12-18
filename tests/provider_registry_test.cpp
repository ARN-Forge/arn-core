// Stage 6: ProviderRegistry and ModelInfo.

#include "arn/core/provider/chat_model_provider.hpp"
#include "arn/core/routing/provider_registry.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <vector>

namespace {

using nlohmann::json;
namespace core = arn::core;
using core::ChatMessage;
using core::ErrorCode;
using core::ModelInfo;
using core::ModelLocation;

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

// A third-party model: implements only IChatModel (no provider base class).
class CustomModel final : public core::IChatModel {
public:
    core::Result<core::ChatResponse> chat(const core::ChatRequest& request, const core::StreamCallbacks& callbacks,
                                          std::stop_token) override {
        std::lock_guard lock(mutex);
        seen_model = std::string(request.model);
        seen_key = std::string(request.api_key);
        seen_messages = request.messages.data();
        if (echo_key_in_error)
            return core::fail(ErrorCode::provider_error, "upstream rejected key " + seen_key + " (sloppy third party)");
        if (callbacks.on_text)
            callbacks.on_text("custom");
        return core::ChatResponse{.message = ChatMessage::assistant_message("custom")};
    }
    std::mutex mutex;
    std::string seen_model;
    std::string seen_key;
    const ChatMessage* seen_messages{nullptr};
    bool echo_key_in_error{false};
};

// A built-in style provider that can list models.
class ListingModel final : public core::ChatModelProvider {
public:
    std::vector<std::string> ids{"small", "large"};
    bool fail_listing{false};
    std::string seen_key;
    std::function<void()> on_capabilities; // provider code calling back into the registry

    core::ProviderType type() const noexcept override { return core::ProviderType::custom; }
    std::string_view name() const noexcept override { return "Listing"; }
    std::string preferred_model(const std::vector<std::string>&) const override { return "small"; }
    core::ApiResult list_models(const std::string& key, const std::atomic_bool* cancel) override {
        seen_key = key;
        if (cancel && cancel->load())
            return {false, "Request cancelled.", {}, true};
        if (fail_listing) {
            core::ApiResult result{false, "denied"};
            result.error = core::make_error(ErrorCode::authentication, "Listing rejected the key.");
            return result;
        }
        return {true, "", ids};
    }
    core::ModelCapabilities model_capabilities(std::string_view model) const override {
        if (on_capabilities)
            on_capabilities();
        core::ModelCapabilities caps;
        if (model == "large")
            caps.context_window = 128000; // only "large" has catalog data
        return caps;
    }
    void cancel_active_request() override {}

protected:
    core::Result<core::ChatResponse> complete(const core::ChatRequest&, const core::GenerationSettings&,
                                              const core::StreamCallbacks&, const std::atomic_bool*) override {
        return core::ChatResponse{.message = ChatMessage::assistant_message("listed")};
    }
};

void test_registration_and_lookup() {
    core::ProviderRegistry registry;
    check(registry.empty(), "empty");
    auto custom = std::make_shared<CustomModel>();
    check(registry.add({.id = "local-1", .model = custom, .display_name = "Local box",
                        .location = ModelLocation::local,
                        .models = {{.id = "tiny", .context_window = 4096, .supports_tools = false},
                                   {.id = "cloudy", .location = ModelLocation::cloud}}})
              .has_value(),
          "add");
    check(registry.add({.id = "remote_2", .model = std::make_shared<CustomModel>(), .location = ModelLocation::cloud,
                        .api_key = "sk-SECRET-REMOTE"})
              .has_value(),
          "second provider, no declared models");

    // Validation.
    const auto duplicate = registry.add({.id = "local-1", .model = custom});
    check(!duplicate && duplicate.error().code == ErrorCode::invalid_argument, "duplicate ID rejected");
    for (const char* bad : {"", "has space", "slash/no", "ünicode", "a:b"})
        check(!registry.add({.id = bad, .model = custom}), std::string("invalid ID rejected: ") + bad);
    check(!registry.add({.id = std::string(65, 'a'), .model = custom}), "too long ID");
    check(!registry.add({.id = "null", .model = nullptr}), "null model rejected");
    check(!registry.add({.id = "dup-models", .model = custom, .models = {{.id = "x"}, {.id = "x"}}}), "repeated model");
    check(!registry.add({.id = "empty-model", .model = custom, .models = {{.id = ""}}}), "empty model ID");
    check(registry.size() == 2, "failed registrations change nothing");

    // Lookup.
    check(registry.find("local-1") == custom && registry.find("missing") == nullptr, "find");
    const auto providers = registry.providers();
    check(providers.size() == 2 && providers[0].id == "local-1" && providers[1].id == "remote_2", "registration order");
    check(providers[0].display_name == "Local box" && providers[0].model_count == 2 && !providers[0].has_credentials &&
              providers[1].has_credentials,
          "provider info");
    check(!registry.provider("missing"), "unknown provider info");

    // Model metadata: registry fills provider_id and default location; unknowns stay unset.
    const auto models = registry.models("local-1");
    check(models && models->size() == 2, "models");
    const auto& tiny = (*models)[0];
    check(tiny.provider_id == "local-1" && tiny.location == ModelLocation::local && tiny.context_window == 4096u &&
              tiny.supports_tools == false && !tiny.supports_streaming && !tiny.resources,
          "declared metadata kept, nothing invented");
    check((*models)[1].location == ModelLocation::cloud, "a model's own location wins");
    const auto unknown = registry.models("missing");
    check(!unknown && unknown.error().code == ErrorCode::not_found, "models of unknown provider");
    check(registry.find_model("local-1", "tiny") && !registry.find_model("local-1", "nope") &&
              !registry.find_model("missing", "tiny"),
          "find_model");
    check(registry.all_models().size() == 2, "all_models");

    // Credentials are never part of the public metadata.
    for (const auto& info : registry.all_models())
        check(info.metadata.dump().find("SECRET") == std::string::npos, "no key in model metadata");

    check(registry.set_models("remote_2", {{.id = "big", .context_window = 1000000}}).has_value(), "set_models");
    check(registry.find_model("remote_2", "big")->location == ModelLocation::cloud, "set_models normalizes");
    check(!registry.set_models("missing", {}), "set_models unknown provider");

    check(registry.remove("remote_2").has_value() && registry.size() == 1, "remove");
    const auto removed = registry.remove("remote_2");
    check(!removed && removed.error().code == ErrorCode::not_found, "remove unknown");
}

void test_chat_uses_the_providers_key() {
    core::ProviderRegistry registry;
    auto a = std::make_shared<CustomModel>();
    auto b = std::make_shared<CustomModel>();
    check(registry.add({.id = "a", .model = a, .api_key = "key-A"}).has_value(), "add a");
    check(registry.add({.id = "b", .model = b}).has_value(), "add b (no key)");
    const std::vector<ChatMessage> conversation{ChatMessage::user_message("hi")};
    std::string streamed;
    const auto answer = registry.chat("a", {.model = "m1", .messages = conversation, .api_key = "caller-key"},
                                      {.on_text = [&](std::string_view d) { streamed += d; }});
    check(answer && answer->message.text == "custom" && streamed == "custom", "chat through the registry");
    check(a->seen_key == "key-A" && a->seen_model == "m1", "registered key used, caller key replaced");
    check(a->seen_messages == conversation.data(), "history passed as a view, not copied");
    (void)registry.chat("b", {.model = "m", .messages = conversation, .api_key = "key-A"});
    check(b->seen_key.empty(), "a key never reaches another provider");
    // A third-party model that puts the key into its error: the registry removes it.
    a->echo_key_in_error = true;
    const auto leaked = registry.chat("a", {.model = "m1", .messages = conversation});
    check(!leaked && leaked.error().message.find("key-A") == std::string::npos &&
              leaked.error().message.find("[redacted]") != std::string::npos,
          "registry redacts its key from provider errors");
    a->echo_key_in_error = false;
    const auto missing = registry.chat("zzz", {.model = "m", .messages = conversation});
    check(!missing && missing.error().code == ErrorCode::not_found, "unknown provider");
}

void test_refresh_models() {
    core::ProviderRegistry registry;
    auto listing = std::make_shared<ListingModel>();
    check(registry.add({.id = "lister", .model = listing, .location = ModelLocation::cloud, .api_key = "key-L",
                        .models = {{.id = "small", .display_name = "Small one", .supports_tools = true}}})
              .has_value(),
          "add");
    const auto count = registry.refresh_models("lister");
    check(count && *count == 2 && listing->seen_key == "key-L", "refresh lists with the registered key");
    const auto small = registry.find_model("lister", "small");
    const auto large = registry.find_model("lister", "large");
    check(small && small->display_name == "Small one" && small->supports_tools == true, "earlier metadata kept");
    check(large && large->context_window == 128000u && !large->supports_tools && !large->supports_streaming &&
              large->location == ModelLocation::cloud,
          "only reported facts stored");

    listing->fail_listing = true;
    const auto failed = registry.refresh_models("lister");
    check(!failed && failed.error().code == ErrorCode::authentication, "provider error passed through");
    check(registry.models("lister")->size() == 2, "failed refresh keeps the models");

    std::stop_source stop;
    stop.request_stop();
    listing->fail_listing = false;
    const auto canceled = registry.refresh_models("lister", stop.get_token());
    check(!canceled && canceled.error().code == ErrorCode::canceled, "cancellation stays canceled");

    check(registry.add({.id = "custom", .model = std::make_shared<CustomModel>()}).has_value(), "add custom");
    const auto unsupported = registry.refresh_models("custom");
    check(!unsupported && unsupported.error().code == ErrorCode::invalid_configuration,
          "custom IChatModel without listing: declare models instead");

    // Provider code runs without the registry lock: calling back into the
    // registry from model_capabilities() must not deadlock.
    int callbacks = 0;
    listing->on_capabilities = [&] {
        ++callbacks;
        (void)registry.providers();
        (void)registry.find_model("lister", "small");
    };
    const auto reentrant = registry.refresh_models("lister");
    check(reentrant && *reentrant == 2 && callbacks == 2, "re-entrant provider code does not deadlock");
    listing->on_capabilities = nullptr;
}

void test_independent_registries() {
    core::ProviderRegistry first, second;
    auto model = std::make_shared<CustomModel>();
    check(first.add({.id = "p", .model = model, .models = {{.id = "m"}}}).has_value(), "first");
    check(second.add({.id = "p", .model = model}).has_value(), "same ID in another registry");
    check(first.all_models().size() == 1 && second.all_models().empty(), "registries are independent");
    check(first.remove("p").has_value() && second.find("p") == model, "removal is local");
}

} // namespace

int main() {
    try {
        test_registration_and_lookup();
        test_chat_uses_the_providers_key();
        test_refresh_models();
        test_independent_registries();
        std::cout << "All provider registry tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "provider registry test failed: " << error.what() << '\n';
        return 1;
    }
}
