#include "arn/core/persistence/conversation_store.hpp"

#include "arn/core/context/context_manager.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <format>
#include <random>
#include <system_error>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace arn::core {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

// ---- IDs ---------------------------------------------------------------------

bool reserved_device_name(std::string_view id) {
    std::string upper(id);
    std::ranges::transform(upper, upper.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    static constexpr std::array<std::string_view, 4> names = {"CON", "PRN", "AUX", "NUL"};
    if (std::ranges::find(names, upper) != names.end())
        return true;
    return upper.size() == 4 && (upper.starts_with("COM") || upper.starts_with("LPT")) &&
           upper[3] >= '0' && upper[3] <= '9';
}

// ---- Serialization -----------------------------------------------------------

std::string_view role_name(Role role) {
    switch (role) {
    case Role::system: return "system";
    case Role::user: return "user";
    case Role::assistant: return "assistant";
    case Role::tool: return "tool";
    }
    return "user";
}

json message_to_json(const ChatMessage& message) {
    json out = json::object();
    out["role"] = role_name(message.role);
    if (message.role != Role::tool || !message.text.empty())
        out["text"] = message.text;
    if (!message.tool_calls.empty()) {
        json calls = json::array();
        for (const auto& call : message.tool_calls) {
            json entry = {{"id", call.id}, {"name", call.name}, {"arguments", call.arguments}};
            if (!call.raw_arguments.empty())
                entry["raw_arguments"] = call.raw_arguments;
            if (!call.argument_error.empty())
                entry["argument_error"] = call.argument_error;
            calls.push_back(std::move(entry));
        }
        out["tool_calls"] = std::move(calls);
    }
    if (message.role == Role::tool || !message.tool_call_id.empty() || !message.tool_name.empty() ||
        !message.tool_result.is_null()) {
        out["tool_call_id"] = message.tool_call_id;
        out["tool_name"] = message.tool_name;
        out["result"] = message.tool_result;
    }
    if (message.provider_data)
        out["provider_data"] = {{"provider", message.provider_data->provider},
                                {"data", message.provider_data->data}};
    return out;
}

Error bad_data(std::string message) {
    return make_error(ErrorCode::invalid_data, std::move(message));
}

// Reads an optional string member; a present member of another type is an error.
Result<void> read_string(const json& object, const char* key, std::string& target, const std::string& where,
                         bool required = false) {
    const auto it = object.find(key);
    if (it == object.end()) {
        if (required)
            return fail(bad_data(where + "." + key + " is missing."));
        return {};
    }
    if (!it->is_string())
        return fail(bad_data(where + "." + key + " must be a string."));
    target = it->get<std::string>();
    return {};
}

Result<ChatMessage> message_from_json(const json& value, const std::string& where) {
    if (!value.is_object())
        return fail(bad_data(where + " must be an object."));
    ChatMessage message;
    std::string role;
    if (auto r = read_string(value, "role", role, where, true); !r)
        return fail(std::move(r.error()));
    if (role == "user")
        message.role = Role::user;
    else if (role == "assistant")
        message.role = Role::assistant;
    else if (role == "tool")
        message.role = Role::tool;
    else if (role == "system")
        message.role = Role::system; // rejected later by validate_history()
    else
        return fail(bad_data(where + ".role is not a known role."));

    if (auto r = read_string(value, "text", message.text, where); !r)
        return fail(std::move(r.error()));

    if (const auto calls = value.find("tool_calls"); calls != value.end()) {
        if (!calls->is_array())
            return fail(bad_data(where + ".tool_calls must be an array."));
        for (std::size_t i = 0; i < calls->size(); ++i) {
            const auto& entry = (*calls)[i];
            const std::string call_where = where + ".tool_calls[" + std::to_string(i) + "]";
            if (!entry.is_object())
                return fail(bad_data(call_where + " must be an object."));
            ToolCall call;
            if (auto r = read_string(entry, "id", call.id, call_where); !r)
                return fail(std::move(r.error()));
            if (auto r = read_string(entry, "name", call.name, call_where, true); !r)
                return fail(std::move(r.error()));
            if (auto r = read_string(entry, "raw_arguments", call.raw_arguments, call_where); !r)
                return fail(std::move(r.error()));
            if (auto r = read_string(entry, "argument_error", call.argument_error, call_where); !r)
                return fail(std::move(r.error()));
            if (const auto arguments = entry.find("arguments"); arguments != entry.end())
                call.arguments = *arguments;
            message.tool_calls.push_back(std::move(call));
        }
    }

    if (auto r = read_string(value, "tool_call_id", message.tool_call_id, where); !r)
        return fail(std::move(r.error()));
    if (auto r = read_string(value, "tool_name", message.tool_name, where); !r)
        return fail(std::move(r.error()));
    if (const auto result = value.find("result"); result != value.end())
        message.tool_result = *result;

    if (const auto data = value.find("provider_data"); data != value.end()) {
        if (!data->is_object())
            return fail(bad_data(where + ".provider_data must be an object."));
        ProviderData provider_data;
        if (auto r = read_string(*data, "provider", provider_data.provider, where + ".provider_data", true); !r)
            return fail(std::move(r.error()));
        if (const auto payload = data->find("data"); payload != data->end())
            provider_data.data = *payload;
        message.provider_data = std::move(provider_data);
    }
    return message;
}

std::string utc_now() {
    return std::format("{:%FT%TZ}", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
}

std::string error_text(int error) {
    return std::error_code(error, std::generic_category()).message();
}

Error io_failure(std::string what, const std::error_code& code) {
    return make_error(ErrorCode::io_error, std::move(what) + ": " + code.message() + ".");
}

// ---- Files -------------------------------------------------------------------

std::string random_suffix() {
    thread_local std::mt19937_64 engine{std::random_device{}() ^
                                        static_cast<std::uint64_t>(
                                            std::chrono::steady_clock::now().time_since_epoch().count())};
    return std::format("{:016x}", engine());
}

#ifdef _WIN32

std::error_code last_error() {
    return {static_cast<int>(::GetLastError()), std::system_category()};
}

// Opened with every share mode so a concurrent save can still rename over it.
Result<std::string> read_file(const fs::path& path, std::size_t max_bytes, std::string_view id) {
    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD error = ::GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            return fail(ErrorCode::not_found, "No stored conversation with ID '" + std::string(id) + "'.");
        return fail(io_failure("Cannot open conversation '" + std::string(id) + "'",
                               {static_cast<int>(error), std::system_category()}));
    }
    struct Closer {
        HANDLE handle;
        ~Closer() { ::CloseHandle(handle); }
    } closer{file};
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(file, &size))
        return fail(io_failure("Cannot read conversation '" + std::string(id) + "'", last_error()));
    if (size.QuadPart < 0 || static_cast<std::uint64_t>(size.QuadPart) > max_bytes)
        return fail(bad_data("Stored conversation '" + std::string(id) + "' is larger than the " +
                             std::to_string(max_bytes) + "-byte limit."));
    std::string data(static_cast<std::size_t>(size.QuadPart), '\0');
    std::size_t done = 0;
    while (done < data.size()) {
        DWORD read = 0;
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(data.size() - done, 1u << 20));
        if (!::ReadFile(file, data.data() + done, chunk, &read, nullptr))
            return fail(io_failure("Cannot read conversation '" + std::string(id) + "'", last_error()));
        if (read == 0)
            break; // truncated concurrently
        done += read;
    }
    data.resize(done);
    return data;
}

Result<void> flush_to_disk(std::FILE* file) {
    if (::_commit(::_fileno(file)) != 0)
        return fail(make_error(ErrorCode::io_error, "Cannot flush the conversation file: " + error_text(errno) + "."));
    return {};
}

std::FILE* open_exclusive(const fs::path& path) {
    std::FILE* file = nullptr;
    if (::_wfopen_s(&file, path.c_str(), L"wbx") != 0)
        return nullptr;
    return file;
}

// Antivirus scanners and indexers can hold a just-written file for a moment.
std::error_code replace_file(const fs::path& from, const fs::path& to) {
    std::error_code code;
    for (int attempt = 0; attempt < 10; ++attempt) {
        fs::rename(from, to, code);
        if (!code)
            return code;
        std::this_thread::sleep_for(std::chrono::milliseconds(10 * (attempt + 1)));
    }
    return code;
}

void sync_directory(const fs::path&) {} // NTFS metadata is journaled; MoveFileEx is durable enough

#else

Result<std::string> read_file(const fs::path& path, std::size_t max_bytes, std::string_view id) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        const int error = errno;
        if (error == ENOENT || error == ENOTDIR)
            return fail(ErrorCode::not_found, "No stored conversation with ID '" + std::string(id) + "'.");
        return fail(io_failure("Cannot open conversation '" + std::string(id) + "'",
                               {error, std::generic_category()}));
    }
    struct Closer {
        int fd;
        ~Closer() { ::close(fd); }
    } closer{fd};
    struct stat info {};
    if (::fstat(fd, &info) != 0)
        return fail(io_failure("Cannot read conversation '" + std::string(id) + "'", {errno, std::generic_category()}));
    if (!S_ISREG(info.st_mode))
        return fail(bad_data("Stored conversation '" + std::string(id) + "' is not a regular file."));
    if (info.st_size < 0 || static_cast<std::uint64_t>(info.st_size) > max_bytes)
        return fail(bad_data("Stored conversation '" + std::string(id) + "' is larger than the " +
                             std::to_string(max_bytes) + "-byte limit."));
    std::string data(static_cast<std::size_t>(info.st_size), '\0');
    std::size_t done = 0;
    while (done < data.size()) {
        const auto read = ::read(fd, data.data() + done, data.size() - done);
        if (read < 0) {
            if (errno == EINTR)
                continue;
            return fail(io_failure("Cannot read conversation '" + std::string(id) + "'",
                                   {errno, std::generic_category()}));
        }
        if (read == 0)
            break;
        done += static_cast<std::size_t>(read);
    }
    data.resize(done);
    return data;
}

Result<void> flush_to_disk(std::FILE* file) {
    if (::fsync(::fileno(file)) != 0)
        return fail(make_error(ErrorCode::io_error, "Cannot flush the conversation file: " + error_text(errno) + "."));
    return {};
}

std::FILE* open_exclusive(const fs::path& path) {
    return std::fopen(path.c_str(), "wbx");
}

std::error_code replace_file(const fs::path& from, const fs::path& to) {
    std::error_code code;
    fs::rename(from, to, code);
    return code;
}

// Makes the rename itself durable.
void sync_directory(const fs::path& directory) {
    const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        (void)::fsync(fd);
        ::close(fd);
    }
}

#endif

// Writes `data` to `target` atomically: temporary file, flush, rename.
Result<void> write_atomically(const fs::path& target, std::string_view data, std::string_view id) {
    const fs::path temporary =
        target.parent_path() / ("." + target.filename().string() + ".tmp-" + random_suffix());
    std::FILE* file = open_exclusive(temporary);
    if (!file)
        return fail(make_error(ErrorCode::io_error, "Cannot create a temporary file for conversation '" +
                                                        std::string(id) + "': " + error_text(errno) + "."));
    const auto discard = [&] {
        std::error_code ignored;
        fs::remove(temporary, ignored);
    };
    const bool written = data.empty() || std::fwrite(data.data(), 1, data.size(), file) == data.size();
    const int write_errno = errno;
    if (!written || std::fflush(file) != 0) {
        const int error = written ? errno : write_errno;
        std::fclose(file);
        discard();
        return fail(make_error(ErrorCode::io_error,
                               "Cannot write conversation '" + std::string(id) + "': " + error_text(error) + "."));
    }
    if (auto flushed = flush_to_disk(file); !flushed) {
        std::fclose(file);
        discard();
        return flushed;
    }
    if (std::fclose(file) != 0) {
        const int error = errno;
        discard();
        return fail(make_error(ErrorCode::io_error,
                               "Cannot write conversation '" + std::string(id) + "': " + error_text(error) + "."));
    }
    if (const auto code = replace_file(temporary, target)) {
        discard();
        return fail(io_failure("Cannot replace conversation '" + std::string(id) + "'", code));
    }
    sync_directory(target.parent_path());
    return {};
}

} // namespace

Result<void> validate_conversation_id(std::string_view id) {
    if (id.empty() || id.size() > max_conversation_id_length)
        return fail(ErrorCode::invalid_argument, "A conversation ID must have 1 to 128 characters.");
    for (const char c : id) {
        const auto u = static_cast<unsigned char>(c);
        if (!(std::isalnum(u) && u < 0x80) && c != '_' && c != '-')
            return fail(ErrorCode::invalid_argument,
                        "A conversation ID may only contain letters A-Z and a-z, digits, '_' and '-'.");
    }
    if (reserved_device_name(id))
        return fail(ErrorCode::invalid_argument, "A conversation ID cannot be a reserved device name.");
    return {};
}

json conversation_to_json(const Conversation& conversation) {
    json messages = json::array();
    for (const auto& message : conversation.messages)
        messages.push_back(message_to_json(message));
    const auto& meta = conversation.metadata;
    json metadata = {{"title", meta.title},
                     {"model", meta.model},
                     {"created_at", meta.created_at},
                     {"updated_at", meta.updated_at},
                     {"custom", meta.custom.is_null() ? json::object() : meta.custom}};
    return {{"format", conversation_format},
            {"version", conversation_format_version},
            {"id", conversation.id},
            {"system_instruction", conversation.system_instruction},
            {"metadata", std::move(metadata)},
            {"messages", std::move(messages)}};
}

Result<Conversation> conversation_from_json(const json& document) {
    if (!document.is_object())
        return fail(bad_data("A stored conversation must be a JSON object."));
    const auto format = document.find("format");
    if (format == document.end() || !format->is_string() || format->get_ref<const std::string&>() != conversation_format)
        return fail(bad_data("Not an ARN conversation (\"format\" is not \"arn.conversation\")."));
    const auto version = document.find("version");
    if (version == document.end() || !version->is_number_integer())
        return fail(bad_data("The conversation has no valid \"version\"."));
    if (version->get<std::int64_t>() != conversation_format_version)
        return fail(bad_data("Unsupported conversation format version " + std::to_string(version->get<std::int64_t>()) +
                             "; this build reads version " + std::to_string(conversation_format_version) + "."));

    Conversation conversation;
    if (auto r = read_string(document, "id", conversation.id, "conversation", true); !r)
        return fail(std::move(r.error()));
    if (auto valid = validate_conversation_id(conversation.id); !valid)
        return fail(bad_data("The stored conversation ID is not valid: " + valid.error().message));
    if (auto r = read_string(document, "system_instruction", conversation.system_instruction, "conversation"); !r)
        return fail(std::move(r.error()));

    if (const auto meta = document.find("metadata"); meta != document.end()) {
        if (!meta->is_object())
            return fail(bad_data("conversation.metadata must be an object."));
        auto& target = conversation.metadata;
        for (const auto& [key, field] : {std::pair{"title", &target.title}, std::pair{"model", &target.model},
                                          std::pair{"created_at", &target.created_at},
                                          std::pair{"updated_at", &target.updated_at}}) {
            if (auto r = read_string(*meta, key, *field, "conversation.metadata"); !r)
                return fail(std::move(r.error()));
        }
        if (const auto custom = meta->find("custom"); custom != meta->end()) {
            if (!custom->is_object() && !custom->is_null())
                return fail(bad_data("conversation.metadata.custom must be an object."));
            target.custom = custom->is_null() ? json::object() : *custom;
        }
    }

    const auto messages = document.find("messages");
    if (messages == document.end() || !messages->is_array())
        return fail(bad_data("conversation.messages must be an array."));
    conversation.messages.reserve(messages->size());
    for (std::size_t i = 0; i < messages->size(); ++i) {
        auto message = message_from_json((*messages)[i], "messages[" + std::to_string(i) + "]");
        if (!message)
            return fail(std::move(message.error()));
        conversation.messages.push_back(std::move(*message));
    }
    if (auto valid = validate_history(conversation.messages); !valid)
        return fail(bad_data("The stored conversation is not well-formed: " + valid.error().message));
    return conversation;
}

JsonFileConversationStore::JsonFileConversationStore(fs::path directory)
    : JsonFileConversationStore(std::move(directory), Options{}) {}

JsonFileConversationStore::JsonFileConversationStore(fs::path directory, Options options)
    : directory_(std::move(directory)), options_(options) {}

fs::path JsonFileConversationStore::path_for(std::string_view id) const {
    return directory_ / (std::string(id) + ".json");
}

Result<void> JsonFileConversationStore::save(const Conversation& conversation) {
    if (auto valid = validate_conversation_id(conversation.id); !valid)
        return valid;
    if (auto valid = validate_history(conversation.messages); !valid)
        return valid;
    if (!conversation.metadata.custom.is_object() && !conversation.metadata.custom.is_null())
        return fail(ErrorCode::invalid_argument, "ConversationMetadata::custom must be a JSON object.");

    json document = conversation_to_json(conversation);
    const std::string now = utc_now();
    auto& meta = document["metadata"];
    if (conversation.metadata.created_at.empty())
        meta["created_at"] = now;
    meta["updated_at"] = now;

    std::string data;
    try {
        data = document.dump(2);
    } catch (const json::exception&) {
        return fail(ErrorCode::invalid_argument,
                    "Conversation '" + conversation.id + "' contains text that is not valid UTF-8.");
    }
    data += '\n';
    if (data.size() > options_.max_file_bytes)
        return fail(ErrorCode::resource_exhausted, "Conversation '" + conversation.id + "' is larger than the " +
                                                       std::to_string(options_.max_file_bytes) + "-byte limit.");

    std::error_code code;
    fs::create_directories(directory_, code);
    if (code)
        return fail(io_failure("Cannot create the conversation directory", code));
    return write_atomically(path_for(conversation.id), data, conversation.id);
}

Result<Conversation> JsonFileConversationStore::load(std::string_view id) {
    if (auto valid = validate_conversation_id(id); !valid)
        return fail(std::move(valid.error()));
    auto data = read_file(path_for(id), options_.max_file_bytes, id);
    if (!data)
        return fail(std::move(data.error()));
    const json document = json::parse(*data, nullptr, /*allow_exceptions=*/false);
    if (document.is_discarded())
        return fail(bad_data("Stored conversation '" + std::string(id) + "' is not valid JSON (corrupted?)."));
    auto conversation = conversation_from_json(document);
    if (!conversation) {
        conversation.error().message = "Stored conversation '" + std::string(id) + "': " + conversation.error().message;
        return conversation;
    }
    if (conversation->id != id)
        return fail(bad_data("Stored conversation '" + std::string(id) + "' holds the conversation '" +
                             conversation->id + "'."));
    return conversation;
}

Result<std::vector<std::string>> JsonFileConversationStore::list() {
    std::vector<std::string> ids;
    std::error_code code;
    fs::directory_iterator it(directory_, code);
    if (code) {
        if (code == std::errc::no_such_file_or_directory)
            return ids;
        return fail(io_failure("Cannot list the conversation directory", code));
    }
    for (const fs::directory_iterator end; it != end; it.increment(code)) {
        if (code)
            return fail(io_failure("Cannot list the conversation directory", code));
        const auto& path = it->path();
        if (path.extension() != ".json")
            continue;
        std::string stem;
        try {
            const auto utf8 = path.stem().u8string();
            stem.assign(utf8.begin(), utf8.end());
        } catch (...) {
            continue; // a name that cannot be converted is not one of ours
        }
        if (!validate_conversation_id(stem))
            continue; // temporary files and unrelated files
        std::error_code type_code;
        if (!it->is_regular_file(type_code) || type_code)
            continue;
        ids.push_back(stem);
    }
    if (code)
        return fail(io_failure("Cannot list the conversation directory", code));
    std::ranges::sort(ids);
    return ids;
}

Result<void> JsonFileConversationStore::remove(std::string_view id) {
    if (auto valid = validate_conversation_id(id); !valid)
        return valid;
    std::error_code code;
    const bool removed = fs::remove(path_for(id), code);
    if (code)
        return fail(io_failure("Cannot delete conversation '" + std::string(id) + "'", code));
    if (!removed)
        return fail(ErrorCode::not_found, "No stored conversation with ID '" + std::string(id) + "'.");
    return {};
}

} // namespace arn::core
