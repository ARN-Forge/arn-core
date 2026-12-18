/**
 * @file chat_model_provider.hpp
 * @brief Base class for providers that are stateless chat models.
 *
 * A provider implements one method, complete(): translate a provider-neutral
 * ChatRequest into its wire format, send it, and translate the answer back.
 * This base adds:
 * - IChatModel::chat() with std::stop_token cancellation;
 * - the older stateful IModelProvider API (start_turn, continue_turn,
 *   trim_history, reset_session, session_entries) as a compatibility adapter
 *   on top of complete(). That adapter is the only place a conversation is kept
 *   inside a provider, and only for code that still calls those methods.
 *   AgentSession keeps its own history and calls chat directly.
 */

#pragma once

#include "arn/core/model/chat_model.hpp"
#include "arn/core/provider/generation_settings.hpp"
#include "arn/core/provider/model_provider.hpp"

#include <atomic>
#include <stop_token>
#include <string>
#include <vector>

namespace arn::core {

class ChatModelProvider : public IModelProvider, public IChatModel {
public:
    ~ChatModelProvider() override;

    // ---- Stateless API -------------------------------------------------------

    /// IChatModel: one complete request, cancelled through `stop`.
    [[nodiscard]] Result<ChatResponse> chat(const ChatRequest& request,
                                            const StreamCallbacks& callbacks = {},
                                            std::stop_token stop = {}) override;

    /**
     * @brief The same call, cancelled through an atomic flag.
     *
     * For callers built on the older flag mechanism (AgentSession::prompt()).
     * Setting the flag ends the call at the next received chunk; call
     * cancel_active_request() as well to wake a request that is waiting for a
     * silent server.
     */
    [[nodiscard]] Result<ChatResponse> chat_with_cancel_flag(const ChatRequest& request,
                                                             const StreamCallbacks& callbacks,
                                                             const std::atomic_bool* cancel);

    /**
     * @brief Default sampling settings, used when a request leaves
     *        ChatRequest::generation unset (including the older API).
     * @return False (keeping the previous settings) when @p settings is invalid;
     *         @p error, if given, then receives the reason.
     */
    [[nodiscard]] bool set_generation_settings(const GenerationSettings& settings,
                                               std::string* error = nullptr);
    [[nodiscard]] const GenerationSettings& generation_settings() const noexcept { return generation_; }

    [[nodiscard]] ChatModelProvider* chat_model_provider() noexcept override { return this; }

    // ---- Older stateful API (compatibility adapter) ----------------------------
    // Prefer chat() with a conversation you own, or AgentSession. These keep a
    // conversation inside the provider object, as the older API did: a system
    // message is pinned first; on failure the user message stays in history.

    [[nodiscard]] ModelTurn
    start_turn(const std::string& api_key, const std::string& model,
               const std::string& system_instruction, const std::string& user_prompt,
               const ToolRegistry& tools,
               const StreamCallbacks& callbacks = {},
               const std::atomic_bool* cancel_requested = nullptr) override;

    [[nodiscard]] ModelTurn
    continue_turn(const std::string& api_key, const std::string& model,
                  const std::string& system_instruction,
                  const std::vector<ToolResponse>& tool_responses,
                  const ToolRegistry& tools,
                  const StreamCallbacks& callbacks = {},
                  const std::atomic_bool* cancel_requested = nullptr) override;

    void trim_history(std::size_t max_entries) override;
    void reset_session() override;
    [[nodiscard]] std::size_t session_entries() const noexcept override;

protected:
    explicit ChatModelProvider(GenerationSettings defaults = {});
    ChatModelProvider(ChatModelProvider&&) noexcept;
    ChatModelProvider& operator=(ChatModelProvider&&) noexcept;
    ChatModelProvider(const ChatModelProvider&) = delete;
    ChatModelProvider& operator=(const ChatModelProvider&) = delete;

    /**
     * @brief The provider-specific, stateless implementation.
     *
     * Called after the cancellation and API-key checks. Must not keep
     * `request` or any part of it. Must honor `cancel` (pass it to the HTTP
     * layer) and return every failure as a classified, credential-free Error.
     * `generation` is the request's settings, or the provider defaults.
     * A non-empty `request.system_instruction` must be sent before
     * `request.messages` (AgentSession passes its instruction only there).
     */
    [[nodiscard]] virtual Result<ChatResponse> complete(const ChatRequest& request,
                                                        const GenerationSettings& generation,
                                                        const StreamCallbacks& callbacks,
                                                        const std::atomic_bool* cancel) = 0;

private:
    [[nodiscard]] ModelTurn legacy_request(const std::string& api_key, const std::string& model,
                                           const ToolRegistry& tools, const StreamCallbacks& callbacks,
                                           const std::atomic_bool* cancel);

    GenerationSettings generation_;
    std::vector<ChatMessage> legacy_history_; // only for start_turn / continue_turn
};

} // namespace arn::core
