/**
 * @file conversation_store.hpp
 * @brief Saving and loading conversations (IConversationStore, JsonFileConversationStore).
 *
 * A Conversation holds exactly what is needed to continue a chat later: the
 * system instruction, the messages (roles, text, tool calls with their IDs,
 * names, parsed and raw arguments, tool results, and ProviderData such as
 * Gemini's raw parts with thought signatures) and some metadata.
 *
 * It never contains credentials: API keys, authorization headers and other
 * transient network data are not part of Conversation, so no store can write
 * them. Do not put secrets into ConversationMetadata::custom either.
 *
 * File format (version 1, UTF-8 JSON, one file per conversation):
 * @code{.json}
 * {
 *   "format": "arn.conversation",
 *   "version": 1,
 *   "id": "support-42",
 *   "system_instruction": "You are concise.",
 *   "metadata": {"title": "...", "model": "...", "created_at": "2026-11-15T10:00:00Z",
 *                "updated_at": "2026-11-15T10:05:00Z", "custom": {}},
 *   "messages": [
 *     {"role": "user", "text": "Weather in Kyiv?"},
 *     {"role": "assistant", "text": "", "tool_calls": [{"id": "c1", "name": "weather",
 *       "arguments": {"city": "Kyiv"}, "raw_arguments": "{\"city\":\"Kyiv\"}"}],
 *      "provider_data": {"provider": "Gemini", "data": [ ... ]}},
 *     {"role": "tool", "tool_call_id": "c1", "tool_name": "weather", "result": {"temp": 3}},
 *     {"role": "assistant", "text": "3 °C."}
 *   ]
 * }
 * @endcode
 * See docs/persistence.md for every field.
 */

#pragma once

#include "arn/core/error.hpp"
#include "arn/core/model/chat_model.hpp"

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace arn::core {

/// Value of the "format" field of a stored conversation.
inline constexpr std::string_view conversation_format = "arn.conversation";
/// Format version written by this build; files with a higher version are rejected.
inline constexpr int conversation_format_version = 1;
/// Longest conversation ID.
inline constexpr std::size_t max_conversation_id_length = 128;

/// Descriptive data stored with a conversation. Never put secrets here.
struct ConversationMetadata {
    std::string title;
    /// Model the conversation was held with (informational).
    std::string model;
    /// ISO-8601 UTC times ("2026-11-15T10:00:00Z"). JsonFileConversationStore
    /// writes `updated_at` on every save and `created_at` when it is empty.
    std::string created_at;
    std::string updated_at;
    /// Application-defined JSON object (null or an object).
    nlohmann::json custom = nlohmann::json::object();
};

/// A stored conversation.
struct Conversation {
    /// Identifier: 1–128 characters from [A-Za-z0-9_-], not a reserved
    /// Windows device name (CON, NUL, COM1, ...). See validate_conversation_id().
    std::string id;
    std::string system_instruction;
    /// Oldest first, without system messages; must pass validate_history().
    std::vector<ChatMessage> messages;
    ConversationMetadata metadata;
};

/// ErrorCode::invalid_argument when `id` is not a safe conversation ID. Safe
/// IDs can be used as file names on every platform and cannot name another
/// directory ("..", "/", "\\", drive letters and dots are not allowed).
[[nodiscard]] Result<void> validate_conversation_id(std::string_view id);

/// The version-1 JSON document for `conversation` (no validation).
[[nodiscard]] nlohmann::json conversation_to_json(const Conversation& conversation);

/**
 * @brief Reads a stored document.
 * @return ErrorCode::invalid_data when the document is not an
 *         "arn.conversation", has an unsupported version, a wrong field type,
 *         an unsafe ID, or a malformed history (validate_history()).
 */
[[nodiscard]] Result<Conversation> conversation_from_json(const nlohmann::json& document);

/**
 * @brief Storage for conversations.
 *
 * Errors: ErrorCode::invalid_argument (unsafe ID, malformed conversation),
 * ErrorCode::not_found, ErrorCode::io_error, ErrorCode::invalid_data
 * (corrupted, too large or unsupported stored data).
 */
class IConversationStore {
public:
    virtual ~IConversationStore() = default;

    /// Creates or replaces the conversation with `conversation.id`.
    [[nodiscard]] virtual Result<void> save(const Conversation& conversation) = 0;
    [[nodiscard]] virtual Result<Conversation> load(std::string_view id) = 0;
    /// IDs of the stored conversations, sorted.
    [[nodiscard]] virtual Result<std::vector<std::string>> list() = 0;
    [[nodiscard]] virtual Result<void> remove(std::string_view id) = 0;
};

/**
 * @brief Stores each conversation as `<directory>/<id>.json`.
 *
 * - Writes are atomic: the document goes to a temporary file in the same
 *   directory, is flushed to disk, and then renamed over the old file, so a
 *   reader (or a crash) sees either the old or the new conversation, never a
 *   partial file. Concurrent saves of one ID: the last rename wins.
 * - The directory is created on the first save.
 * - Files larger than Options::max_file_bytes are rejected on load.
 * - Thread-safe: the store keeps no mutable state.
 */
class JsonFileConversationStore final : public IConversationStore {
public:
    struct Options {
        /// Largest file accepted by load() (and produced by save()).
        std::size_t max_file_bytes{64 * 1024 * 1024};
    };

    explicit JsonFileConversationStore(std::filesystem::path directory);
    JsonFileConversationStore(std::filesystem::path directory, Options options);

    [[nodiscard]] Result<void> save(const Conversation& conversation) override;
    [[nodiscard]] Result<Conversation> load(std::string_view id) override;
    [[nodiscard]] Result<std::vector<std::string>> list() override;
    [[nodiscard]] Result<void> remove(std::string_view id) override;

    [[nodiscard]] const std::filesystem::path& directory() const noexcept { return directory_; }
    /// The file used for `id` (the ID is not validated here).
    [[nodiscard]] std::filesystem::path path_for(std::string_view id) const;

private:
    std::filesystem::path directory_;
    Options options_;
};

} // namespace arn::core
