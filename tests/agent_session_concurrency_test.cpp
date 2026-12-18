// Concurrency regression tests for AgentSession (ARN Core 2.0 Stage 0).
//
// Verified issues covered:
//  * prompt() held the session mutex for the whole network turn, so every
//    getter/setter (and callbacks that called them) blocked until it finished;
//  * tools() and provider() read shared state without the lock.
// Behavior that must be preserved:
//  * cancel_active_request() reaches the provider during a turn;
//  * set_provider() waits until an in-flight turn no longer uses the old provider;
//  * settings changed during a turn apply to the next turn.

#include "arn/core/agent/agent_session.hpp"
#include "arn/core/tool/tool_registry.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
namespace core = arn::core;

// Fails fast: a blocked std::async future would hang in its destructor during
// stack unwinding, so a failed check must not throw.
void check(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "agent session concurrency test failed: " << message << std::endl;
        std::quick_exit(1);
    }
}

template <class T>
bool ready_within(std::future<T>& future, std::chrono::milliseconds limit) {
    return future.wait_for(limit) == std::future_status::ready;
}

// A provider whose start_turn blocks until released or cancelled.
class BlockingProvider final : public core::IModelProvider {
public:
    core::ProviderType type() const noexcept override { return core::ProviderType::custom; }
    std::string_view name() const noexcept override { return "Blocking"; }
    std::string preferred_model(const std::vector<std::string>&) const override { return "m"; }
    core::ApiResult list_models(const std::string&, const std::atomic_bool*) override {
        return {true, "ok", {"m"}};
    }
    core::ModelTurn start_turn(const std::string&, const std::string& model,
                               const std::string& system_instruction, const std::string&,
                               const core::ToolRegistry&, const core::StreamCallbacks& callbacks,
                               const std::atomic_bool*) override {
        std::unique_lock lock(mutex_);
        last_model = model;
        last_system = system_instruction;
        ++turns;
        in_turn = true;
        entered_.notify_all();
        cv_.wait(lock, [&] { return released_ || cancelled_; });
        in_turn = false;
        if (cancelled_)
            return {.ok = false, .error_message = "cancelled", .cancelled = true};
        lock.unlock();
        if (callbacks.on_text)
            callbacks.on_text("done");
        return {.ok = true, .text = "done"};
    }
    core::ModelTurn continue_turn(const std::string&, const std::string&, const std::string&,
                                  const std::vector<core::ToolResponse>&, const core::ToolRegistry&,
                                  const core::StreamCallbacks&, const std::atomic_bool*) override {
        return {.ok = true, .text = "done"};
    }
    void trim_history(std::size_t) override {}
    void cancel_active_request() override {
        std::lock_guard lock(mutex_);
        cancelled_ = true;
        ++cancel_calls;
        cv_.notify_all();
    }
    void reset_session() override {}
    std::size_t session_entries() const noexcept override { return 0; }

    void wait_until_in_turn() {
        std::unique_lock lock(mutex_);
        check(entered_.wait_for(lock, 5s, [&] { return in_turn; }), "provider: turn never started");
    }
    void release() {
        std::lock_guard lock(mutex_);
        released_ = true;
        cv_.notify_all();
    }
    void reset_flags() {
        std::lock_guard lock(mutex_);
        released_ = cancelled_ = false;
    }

    std::string last_model;
    std::string last_system;
    int turns{0};
    bool in_turn{false};
    std::atomic<int> cancel_calls{0};

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable entered_;
    bool released_{false};
    bool cancelled_{false};
};

void test_settings_do_not_wait_for_a_turn() {
    BlockingProvider provider;
    core::AgentSession session({.system_instruction = "old"});
    session.set_provider(&provider, "key");
    session.select_model("m");

    auto running = std::async(std::launch::async, [&] { return session.prompt("hi"); });
    provider.wait_until_in_turn();

    auto settings = std::async(std::launch::async, [&] {
        (void)session.active_model();
        (void)session.available_models();
        (void)session.preferred_model();
        (void)session.active_provider();
        (void)session.provider();
        (void)session.tools();
        session.select_model("next-model");
        session.set_system_instruction("new");
        session.set_tools(std::make_shared<core::ToolRegistry>());
        session.set_confirmation_handler([](const core::ConfirmationRequest&) { return true; });
        return session.active_model();
    });
    const bool responsive = ready_within(settings, 2000ms);
    provider.release();
    check(responsive, "settings getters/setters blocked while a prompt was in flight");
    check(settings.get() == "next-model", "setter result visible immediately");
    check(running.get().ok, "in-flight prompt completed");
    check(provider.last_model == "m" && provider.last_system == "old",
          "in-flight turn kept the settings it started with");

    provider.reset_flags();
    auto next = std::async(std::launch::async, [&] { return session.prompt("again"); });
    provider.wait_until_in_turn();
    provider.release();
    check(next.get().ok, "next prompt completed");
    check(provider.last_model == "next-model" && provider.last_system == "new",
          "changed settings apply to the next turn");
}

void test_callbacks_can_read_settings() {
    // Previously a stream callback calling a getter deadlocked on the session mutex.
    BlockingProvider provider;
    core::AgentSession session;
    session.set_provider(&provider, "key");
    session.select_model("m");
    std::string seen;
    auto running = std::async(std::launch::async, [&] {
        return session.prompt("hi", core::StreamCallbacks{
                                        .on_text = [&](std::string_view) { seen = session.active_model(); }});
    });
    provider.wait_until_in_turn();
    provider.release();
    check(ready_within(running, 2000ms), "callback reading a getter deadlocked the prompt");
    check(running.get().ok && seen == "m", "callback read the active model");
}

void test_cancel_reaches_provider_during_turn() {
    BlockingProvider provider;
    core::AgentSession session;
    session.set_provider(&provider, "key");
    session.select_model("m");
    auto running = std::async(std::launch::async, [&] { return session.prompt("hi"); });
    provider.wait_until_in_turn();
    auto cancel = std::async(std::launch::async, [&] { session.cancel_active_request(); });
    check(ready_within(cancel, 2000ms), "cancel_active_request blocked");
    check(ready_within(running, 2000ms), "cancelled prompt did not return");
    const auto result = running.get();
    check(!result.ok && result.cancelled, "prompt reports cancellation");
    check(provider.cancel_calls.load() >= 1, "provider received the cancellation");
}

void test_provider_swap_waits_for_turn() {
    BlockingProvider first;
    BlockingProvider second;
    core::AgentSession session;
    session.set_provider(&first, "key");
    session.select_model("m");
    auto running = std::async(std::launch::async, [&] { return session.prompt("hi"); });
    first.wait_until_in_turn();

    auto swap = std::async(std::launch::async, [&] { session.set_provider(&second, "key2"); });
    check(!ready_within(swap, 300ms), "set_provider must not return while the old provider is in use");
    auto entries = std::async(std::launch::async, [&] { return session.session_entries(); });
    check(!ready_within(entries, 100ms), "session_entries waits for the in-flight turn");
    first.release();
    check(ready_within(swap, 2000ms), "set_provider completed after the turn");
    check(ready_within(entries, 2000ms), "session_entries completed after the turn");
    check(running.get().ok, "turn on the old provider completed");
    check(session.provider() == &second, "new provider installed");
}

// Hammers the session from several threads; mainly useful under ThreadSanitizer.
class FastProvider final : public core::IModelProvider {
public:
    core::ProviderType type() const noexcept override { return core::ProviderType::custom; }
    std::string_view name() const noexcept override { return "Fast"; }
    std::string preferred_model(const std::vector<std::string>&) const override { return "m"; }
    core::ApiResult list_models(const std::string&, const std::atomic_bool*) override {
        return {true, "ok", {"m"}};
    }
    core::ModelTurn start_turn(const std::string&, const std::string&, const std::string&,
                               const std::string&, const core::ToolRegistry&,
                               const core::StreamCallbacks&, const std::atomic_bool*) override {
        ++entries_;
        return {.ok = true, .text = "ok"};
    }
    core::ModelTurn continue_turn(const std::string&, const std::string&, const std::string&,
                                  const std::vector<core::ToolResponse>&, const core::ToolRegistry&,
                                  const core::StreamCallbacks&, const std::atomic_bool*) override {
        return {.ok = true, .text = "ok"};
    }
    void trim_history(std::size_t) override {}
    void cancel_active_request() override {}
    void reset_session() override { entries_ = 0; }
    std::size_t session_entries() const noexcept override { return entries_; }

private:
    std::size_t entries_{0}; // deliberately unsynchronized: AgentSession must serialize access
};

void test_concurrent_stress() {
    auto provider = std::make_shared<FastProvider>();
    core::AgentSession session;
    check(session.configure_provider(provider, "key").ok, "stress: configure");
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            int i = 0;
            while (!stop.load()) {
                session.select_model("m");
                session.set_tools(std::make_shared<core::ToolRegistry>());
                (void)session.active_model();
                (void)session.tools();
                (void)session.session_entries();
                (void)session.model_capabilities();
                if (t == 0 && ++i % 50 == 0)
                    session.reset_session();
                session.cancel_active_request();
            }
        });
    }
    auto prompts = std::async(std::launch::async, [&] {
        int ok = 0;
        for (int i = 0; i < 500; ++i)
            ok += session.prompt("x").ok ? 1 : 0;
        return ok;
    });
    const bool finished = ready_within(prompts, 30000ms);
    stop = true;
    for (auto& thread : threads)
        thread.join();
    check(finished, "stress: prompts did not finish (deadlock?)");
    check(prompts.get() == 500, "stress: every prompt succeeded");
}

} // namespace

int main() {
    try {
        test_settings_do_not_wait_for_a_turn();
        test_callbacks_can_read_settings();
        test_cancel_reaches_provider_during_turn();
        test_provider_swap_waits_for_turn();
        test_concurrent_stress();
        std::cout << "All AgentSession concurrency tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "agent session concurrency test failed: " << error.what() << std::endl;
        std::quick_exit(1);
    }
}
