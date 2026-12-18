// Optional integration check against a real local inference server.
//
// Built only with -DARN_CORE_BUILD_INTEGRATION_TESTS=ON and skipped (exit 77)
// unless these environment variables are set:
//   ARN_LOCAL_ENDPOINT  e.g. http://127.0.0.1:11434 (Ollama) or http://127.0.0.1:8080 (llama-server)
//   ARN_LOCAL_MODEL     e.g. qwen2.5:3b (Ollama) or the llama-server model alias
//   ARN_LOCAL_PRESET    optional: "ollama" (default) or "llama.cpp"
//   ARN_LOCAL_API_KEY   optional: only if the server was started with a key
// The server must already be running; this program never starts one.

#include "arn/core/agent/agent_session.hpp"
#include "arn/core/provider/local_provider.hpp"
#include "arn/core/tool/tool_registry.hpp"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>

namespace {

std::string env(const char* name) {
    const char* value = std::getenv(name);
    return value ? value : "";
}

} // namespace

int main() {
    namespace core = arn::core;
    const auto endpoint = env("ARN_LOCAL_ENDPOINT");
    const auto model = env("ARN_LOCAL_MODEL");
    if (endpoint.empty() || model.empty()) {
        std::cout << "SKIPPED: set ARN_LOCAL_ENDPOINT and ARN_LOCAL_MODEL to run against a local server.\n";
        return 77;
    }
    const bool llama = env("ARN_LOCAL_PRESET") == "llama.cpp";
    const auto key = env("ARN_LOCAL_API_KEY");

    int failures = 0;
    for (const bool stream : {true, false}) {
        auto config = llama ? core::llama_cpp_config(endpoint) : core::ollama_config(endpoint);
        config.stream = stream;
        auto provider = std::make_shared<core::LocalInferenceProvider>(config, model);
        std::string error;
        if (!provider->set_generation_settings({.max_tokens = 32, .temperature = 0.0}, &error)) {
            std::cerr << "invalid settings: " << error << '\n';
            return 1;
        }
        core::AgentSession session;
        session.set_tools(std::make_shared<core::ToolRegistry>());
        const auto listed = session.configure_provider(provider, key);
        std::cout << (stream ? "[stream] " : "[no-stream] ") << "list_models: "
                  << (listed.ok ? "ok, " + std::to_string(listed.models.size()) + " model(s)" : listed.message)
                  << '\n';
        if (!listed.ok) {
            ++failures;
            continue;
        }
        session.select_model(model);
        std::string streamed;
        const auto start = std::chrono::steady_clock::now();
        const auto result = session.prompt("Reply with exactly one word: ready",
                                           [&](std::string_view delta) { streamed += delta; });
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        std::cout << (stream ? "[stream] " : "[no-stream] ") << (result.ok ? "answer: " : "error: ")
                  << result.message << " (" << ms << " ms)\n";
        if (!result.ok || result.message.empty() || streamed != result.message)
            ++failures;
    }
    std::cout << (failures == 0 ? "Local inference integration passed.\n" : "Local inference integration FAILED.\n");
    return failures == 0 ? 0 : 1;
}
