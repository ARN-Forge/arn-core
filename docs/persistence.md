# Conversation Persistence

Header: `arn/core/persistence/conversation_store.hpp`.

## 1. What is stored

```cpp
struct Conversation {
    std::string id;                      // [A-Za-z0-9_-], 1-128 chars, not CON/NUL/COM1/...
    std::string system_instruction;
    std::vector<ChatMessage> messages;   // oldest first, no system messages, well-formed
    ConversationMetadata metadata;       // title, model, created_at, updated_at, custom (JSON object)
};
```

Every message field is stored:

- role and text;
- tool calls: ID, name, parsed arguments, raw arguments and argument error;
- tool results: call ID, tool name and the JSON result;
- `ProviderData`, such as Gemini's raw parts including `thoughtSignature`.

A restored conversation therefore continues with the same provider exactly as if it had never been saved.

**Never stored:** API keys, authorization headers, HTTP credentials, endpoints, or any other transient network data. `Conversation` has no field for them, so no store can write them. `AgentSession::export_conversation()` copies only the system instruction, the history, and metadata (the model name). Do not put secrets into `ConversationMetadata::custom`.

## 2. The store interface

```cpp
class IConversationStore {
public:
    virtual Result<void> save(const Conversation&) = 0;          // create or replace
    virtual Result<Conversation> load(std::string_view id) = 0;
    virtual Result<std::vector<std::string>> list() = 0;           // sorted IDs
    virtual Result<void> remove(std::string_view id) = 0;
};
```

| Error | When |
|---|---|
| `invalid_argument` | Unsafe ID, malformed history (`validate_history()`), invalid UTF-8 text, `custom` not an object |
| `not_found` | `load()` / `remove()` of an ID that is not stored |
| `io_error` | The file system failed (permissions, disk full, ...); the message includes the OS reason |
| `invalid_data` | Corrupted file (not JSON, wrong field types, malformed history), wrong `format`, unsupported `version`, ID that does not match the file name, file larger than the limit |
| `resource_exhausted` | `save()` of a conversation larger than `max_file_bytes` |

Implement the interface for other backends, such as a database or encrypted storage. `conversation_to_json()` and `conversation_from_json()` give you the same format and validation.

## 3. JsonFileConversationStore

```cpp
arn::core::JsonFileConversationStore store("/var/lib/myapp/conversations");
// Options: {.max_file_bytes = 64 MiB} (default)
```

- **One file per conversation:** `<directory>/<id>.json`. The directory is created on the first save.
- **Safe IDs:** only `[A-Za-z0-9_-]`, 1–128 characters. Windows device names (`CON`, `PRN`, `AUX`, `NUL`, `COM0`–`COM9`, `LPT0`–`LPT9`) are rejected on every platform. Because `.`, `/`, `\` and `:` are not allowed, an ID cannot name a path outside the directory.
- **Atomic writes:**
  1. the document goes to `.<id>.json.tmp-<random>` in the same directory;
  2. the temporary file is flushed to disk (`fsync`, or `_commit` on Windows);
  3. it is renamed over the old file. On Linux the directory is also synced.

  Readers, and a crash at any point, see either the old or the new file, never a partial one. On failure, the temporary file is removed.
- **Concurrency:** the store keeps no mutable state, so it may be used from several threads. For concurrent saves of one ID, the last rename wins. On Windows, files are read with full sharing, so a save can replace a file that is being read; the rename is retried briefly when a scanner holds the file.
- **Loading:**
  - the file size is checked before reading (`max_file_bytes`);
  - the JSON is parsed without exceptions;
  - every field is type-checked;
  - the history is validated.

  Any failure is `invalid_data`, and nothing is partially returned.
- **`list()`** returns the IDs of `*.json` files whose names are valid IDs. Temporary and unrelated files are ignored.

## 4. File format (version 1)

```json
{
  "format": "arn.conversation",
  "version": 1,
  "id": "support-42",
  "system_instruction": "You are concise.",
  "metadata": {
    "title": "Weather",
    "model": "gemini-2.5-flash",
    "created_at": "2026-11-15T10:00:00Z",
    "updated_at": "2026-11-15T10:05:00Z",
    "custom": {}
  },
  "messages": [
    {"role": "user", "text": "Weather in Kyiv?"},
    {"role": "assistant", "text": "",
     "tool_calls": [{"id": "c1", "name": "weather", "arguments": {"city": "Kyiv"},
                     "raw_arguments": "{\"city\":\"Kyiv\"}"}],
     "provider_data": {"provider": "Gemini", "data": [{"functionCall": {"name": "weather", "args": {"city": "Kyiv"}},
                                                       "thoughtSignature": "..."}]}},
    {"role": "tool", "tool_call_id": "c1", "tool_name": "weather", "result": {"temp": 3}},
    {"role": "assistant", "text": "3 °C."}
  ]
}
```

| Field | Type | Notes |
|---|---|---|
| `format` | string | Always `"arn.conversation"` |
| `version` | integer | `1`. Any other value is rejected (`invalid_data`, "unsupported conversation format version N") |
| `id` | string | Must equal the file name's ID |
| `system_instruction` | string | Optional on load |
| `metadata.created_at` / `updated_at` | string | ISO-8601 UTC. The store writes `updated_at` on every save, and `created_at` when it is empty |
| `metadata.custom` | object | Application data |
| `messages[].role` | string | `user`, `assistant` or `tool` (`system` is rejected) |
| `messages[].text` | string | Omitted for tool results without text |
| `messages[].tool_calls[]` | object | `id`, `name` (required), `arguments` (any JSON), optional `raw_arguments` and `argument_error` |
| `messages[].tool_call_id`, `tool_name`, `result` | string, string, any JSON | Tool results |
| `messages[].provider_data` | object | `provider` (string), `data` (any JSON), replayed unchanged |

Unknown fields are ignored, so later minor additions stay readable by this version. Changes that older readers must not misinterpret will increase `version`.

## 5. With AgentSession

```cpp
arn::core::JsonFileConversationStore store(app_data_dir / "conversations");

// Save: the session copies its state under its lock; the disk write runs
// without any session lock held.
if (auto saved = session.save_conversation(store, "support-42"); !saved)
    log(saved.error().message);

// Restore: the file is read and validated without any session lock held, then
// the system instruction and history are replaced in one step.
if (auto restored = session.restore_conversation(store, "support-42"); !restored) {
    // not_found, invalid_data, io_error, invalid_argument: the session is unchanged
}
auto answer = session.send("And tomorrow?");   // continues the restored conversation
```

- **Restore is all or nothing:** the conversation is fully validated before anything changes. The replacement uses only non-throwing swaps, so a failed restore leaves the history, the system instruction and the metadata exactly as they were.
- **Restore executes nothing:** no tool runs and no request is sent. Unanswered tool calls cannot be restored at all, because they fail validation.
- **Metadata survives a round trip:** the title, `created_at` and custom data of an imported conversation are kept and written again by the next save. `metadata.model` is set to the active model.
- **Without a store:** `export_conversation(id)` and `import_conversation(conversation)` do the same in memory.
- **Locking:** these calls wait for an in-flight prompt, like `history()`. Do not call them from a callback of the same prompt.
- **Older stateful providers** keep their own history. With them, export and import return `invalid_configuration`.
- `system_instruction()` returns a reference. As with `set_system_instruction()`, do not read it concurrently with `import_conversation()` or `restore_conversation()`.

## 6. Not included (by design, Stage 4)

- SQLite or other database backends;
- conversation summarization;
- vector memory and retrieval;
- encryption at rest: implement `IConversationStore` if needed;
- file locking between processes: the last writer wins.
