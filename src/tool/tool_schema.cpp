#include "arn/core/tool/tool_schema.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace arn::core {

namespace {

using nlohmann::json;

constexpr int max_depth = 64;
constexpr std::size_t max_path_bytes = 200;

// ---- Keyword classification -------------------------------------------------------

// Keywords this validator enforces.
constexpr std::array<std::string_view, 17> validation_keywords = {
    "type",    "properties", "required",         "additionalProperties", "items",     "enum",
    "const",   "minimum",    "maximum",          "exclusiveMinimum",     "exclusiveMaximum",
    "minLength", "maxLength", "minItems",        "maxItems",             "nullable",
    "propertyOrdering", // Gemini: order hint only, validated for form
};

// Keywords that never affect validity (JSON Schema annotations). `format` is
// an annotation by default in JSON Schema 2019-09 and later; it is not checked.
constexpr std::array<std::string_view, 13> annotation_keywords = {
    "title",   "description", "default",   "examples",   "$comment", "$schema",          "$id",
    "deprecated", "readOnly", "writeOnly", "format",     "$defs",    "definitions",
};

bool listed(std::span<const std::string_view> list, std::string_view key) {
    return std::ranges::find(list, key) != list.end();
}

bool is_annotation(std::string_view key) {
    return listed(annotation_keywords, key) || key.starts_with("x-") ||
           key == "contentEncoding" || key == "contentMediaType";
}

// ---- Paths ---------------------------------------------------------------------------

// A name for a path, bounded and without control characters (names in
// arguments come from the model).
std::string member(std::string_view name) {
    std::string out;
    for (const char c : name.substr(0, 40)) {
        const auto u = static_cast<unsigned char>(c);
        out += (u >= 0x20 && u != 0x7f && c != '"') ? c : '?';
    }
    return name.size() > 40 ? out + "..." : out;
}

// A location as a chain of stack frames; turned into text only for an error,
// so validation of valid input allocates no path strings.
struct Path {
    const Path* parent{nullptr};
    std::string_view segment; // root name, or member/keyword name
    std::optional<std::size_t> item;

    [[nodiscard]] Path member_of(std::string_view name) const { return Path{this, name, std::nullopt}; }
    [[nodiscard]] Path item_of(std::size_t i) const { return Path{this, {}, i}; }

    [[nodiscard]] std::string text() const {
        std::vector<const Path*> chain;
        for (const Path* p = this; p; p = p->parent)
            chain.push_back(p);
        std::string out;
        for (auto it = chain.rbegin(); it != chain.rend() && out.size() <= max_path_bytes; ++it) {
            const Path& p = **it;
            if (!p.parent)
                out += p.segment;
            else if (p.item)
                out += "[" + std::to_string(*p.item) + "]";
            else
                out += "." + member(p.segment);
        }
        return out;
    }
};

// ---- Schema structure (fail-closed) ---------------------------------------------------

std::unexpected<Error> schema_error(const Path& path, std::string what) {
    return fail(ErrorCode::invalid_argument, "Tool schema " + path.text() + ": " + std::move(what));
}

constexpr std::array<std::string_view, 7> type_names = {"object", "array",   "string", "number",
                                                       "integer", "boolean", "null"};

bool known_type(const json& name) {
    return name.is_string() && listed(type_names, name.get_ref<const std::string&>());
}

bool non_negative_integer(const json& value) {
    return value.is_number_unsigned() || (value.is_number_integer() && value.get<std::int64_t>() >= 0);
}

// Checks the keywords of one schema node (not its subschemas).
Result<void> check_node(const json& schema, const Path& path) {
    for (auto it = schema.begin(); it != schema.end(); ++it) {
        const std::string& key = it.key();
        const json& value = it.value();
        if (is_annotation(key))
            continue;
        if (!listed(validation_keywords, key))
            return schema_error(path, "unsupported keyword '" + member(key) +
                                          "' (it would not be enforced; see tool_schema.hpp)");
        if (key == "type") {
            const bool ok = value.is_string() ? known_type(value)
                          : value.is_array()  ? !value.empty() && std::ranges::all_of(value, known_type)
                                              : false;
            if (!ok)
                return schema_error(path, "'type' must be a type name or a non-empty array of type names");
        } else if (key == "properties") {
            if (!value.is_object())
                return schema_error(path, "'properties' must be an object");
        } else if (key == "required" || key == "propertyOrdering") {
            if (!value.is_array() || !std::ranges::all_of(value, [](const json& v) { return v.is_string(); }))
                return schema_error(path, "'" + key + "' must be an array of strings");
        } else if (key == "additionalProperties") {
            if (!value.is_boolean() && !value.is_object())
                return schema_error(path, "'additionalProperties' must be a boolean or a schema");
        } else if (key == "items") {
            if (value.is_array())
                return schema_error(path, "unsupported keyword form 'items' as an array (tuple validation)");
            if (!value.is_boolean() && !value.is_object())
                return schema_error(path, "'items' must be a schema");
        } else if (key == "enum") {
            if (!value.is_array())
                return schema_error(path, "'enum' must be an array");
        } else if (key == "nullable") {
            if (!value.is_boolean())
                return schema_error(path, "'nullable' must be a boolean");
        } else if (key == "minimum" || key == "maximum" || key == "exclusiveMinimum" || key == "exclusiveMaximum") {
            if (!value.is_number())
                return schema_error(path, "'" + key + "' must be a number");
        } else if (key == "minLength" || key == "maxLength" || key == "minItems" || key == "maxItems") {
            if (!non_negative_integer(value))
                return schema_error(path, "'" + key + "' must be a non-negative integer");
        }
        // const: any value.
    }
    return {};
}

Result<void> check_schema(const json& schema, const Path& path, int depth) {
    if (schema.is_boolean())
        return {};
    if (!schema.is_object())
        return schema_error(path, "a schema must be an object or a boolean");
    if (depth > max_depth)
        return schema_error(path, "nesting deeper than 64 levels is not supported");
    if (auto checked = check_node(schema, path); !checked)
        return checked;
    if (const auto properties = schema.find("properties"); properties != schema.end()) {
        const Path properties_path = path.member_of("properties");
        for (auto it = properties->begin(); it != properties->end(); ++it) {
            if (auto checked = check_schema(it.value(), properties_path.member_of(it.key()), depth + 1); !checked)
                return checked;
        }
    }
    for (const std::string_view key : {std::string_view("items"), std::string_view("additionalProperties")}) {
        if (const auto sub = schema.find(key); sub != schema.end() && sub->is_object()) {
            if (auto checked = check_schema(*sub, path.member_of(key), depth + 1); !checked)
                return checked;
        }
    }
    return {};
}

// ---- Arguments --------------------------------------------------------------------------

bool is_type(const json& value, std::string_view type) {
    if (type == "object") return value.is_object();
    if (type == "array") return value.is_array();
    if (type == "string") return value.is_string();
    if (type == "boolean") return value.is_boolean();
    if (type == "null") return value.is_null();
    if (type == "number") return value.is_number();
    if (type == "integer") {
        if (value.is_number_integer())
            return true;
        if (!value.is_number_float())
            return false;
        const double number = value.get<double>();
        return std::isfinite(number) && std::trunc(number) == number;
    }
    return false;
}

std::size_t code_points(const std::string& text) {
    std::size_t count = 0;
    for (const unsigned char c : text)
        count += (c & 0xC0) != 0x80 ? 1 : 0;
    return count;
}

std::unexpected<Error> violation(const Path& path, std::string what) {
    return fail(ErrorCode::invalid_tool_arguments, path.text() + ": " + std::move(what));
}

std::string expected_types(const json& type) {
    if (type.is_string())
        return type.get<std::string>();
    std::string out;
    for (const auto& name : type) {
        if (!name.is_string())
            continue;
        if (!out.empty())
            out += " or ";
        out += name.get<std::string>();
    }
    return out;
}

std::optional<double> number_keyword(const json& schema, const char* key) {
    const auto it = schema.find(key);
    if (it == schema.end() || !it->is_number())
        return std::nullopt;
    return it->get<double>();
}

std::optional<std::uint64_t> count_keyword(const json& schema, const char* key) {
    const auto it = schema.find(key);
    if (it == schema.end() || !non_negative_integer(*it))
        return std::nullopt;
    return it->get<std::uint64_t>();
}

// Validates `value`. Every schema node it visits is checked first (fail-closed),
// so an unsupported keyword is reported even if the registry check was skipped.
Result<void> validate(const json& schema, const json& value, const Path& path, const Path& schema_path, int depth) {
    if (schema.is_boolean()) {
        if (!schema.get<bool>())
            return violation(path, "no value is allowed here");
        return {};
    }
    if (!schema.is_object())
        return schema_error(schema_path, "a schema must be an object or a boolean");
    if (depth > max_depth)
        return schema_error(schema_path, "nesting deeper than 64 levels is not supported");
    if (auto checked = check_node(schema, schema_path); !checked)
        return checked;

    if (value.is_null()) {
        if (const auto nullable = schema.find("nullable");
            nullable != schema.end() && nullable->is_boolean() && nullable->get<bool>())
            return {};
    }

    if (const auto type = schema.find("type"); type != schema.end()) {
        bool matched = false;
        if (type->is_string()) {
            matched = is_type(value, type->get_ref<const std::string&>());
        } else {
            for (const auto& name : *type)
                matched |= is_type(value, name.get_ref<const std::string&>());
        }
        if (!matched)
            return violation(path, "expected " + expected_types(*type) + ", got " + value.type_name());
    }

    if (const auto values = schema.find("enum"); values != schema.end()) {
        bool found = false;
        for (const auto& allowed : *values)
            found |= allowed == value;
        if (!found)
            return violation(path, "value is not one of the allowed values");
    }
    if (const auto constant = schema.find("const"); constant != schema.end() && *constant != value)
        return violation(path, "value is not the required constant");

    if (value.is_number()) {
        const double number = value.get<double>();
        if (const auto bound = number_keyword(schema, "minimum"); bound && number < *bound)
            return violation(path, "must be >= " + json(*bound).dump());
        if (const auto bound = number_keyword(schema, "maximum"); bound && number > *bound)
            return violation(path, "must be <= " + json(*bound).dump());
        if (const auto bound = number_keyword(schema, "exclusiveMinimum"); bound && number <= *bound)
            return violation(path, "must be > " + json(*bound).dump());
        if (const auto bound = number_keyword(schema, "exclusiveMaximum"); bound && number >= *bound)
            return violation(path, "must be < " + json(*bound).dump());
    }

    if (value.is_string()) {
        const auto length = code_points(value.get_ref<const std::string&>());
        if (const auto bound = count_keyword(schema, "minLength"); bound && length < *bound)
            return violation(path, "must have at least " + std::to_string(*bound) + " characters");
        if (const auto bound = count_keyword(schema, "maxLength"); bound && length > *bound)
            return violation(path, "must have at most " + std::to_string(*bound) + " characters");
    }

    if (value.is_array()) {
        if (const auto bound = count_keyword(schema, "minItems"); bound && value.size() < *bound)
            return violation(path, "must have at least " + std::to_string(*bound) + " items");
        if (const auto bound = count_keyword(schema, "maxItems"); bound && value.size() > *bound)
            return violation(path, "must have at most " + std::to_string(*bound) + " items");
        if (const auto items = schema.find("items"); items != schema.end()) {
            const Path items_path = schema_path.member_of("items");
            for (std::size_t i = 0; i < value.size(); ++i) {
                if (auto checked = validate(*items, value[i], path.item_of(i), items_path, depth + 1); !checked)
                    return checked;
            }
        }
    }

    if (value.is_object()) {
        const auto properties = schema.find("properties");
        const bool has_properties = properties != schema.end();
        if (const auto required = schema.find("required"); required != schema.end()) {
            for (const auto& name : *required) {
                const auto& key = name.get_ref<const std::string&>();
                if (!value.contains(key))
                    return violation(path.member_of(key), "required argument is missing");
            }
        }
        const auto additional = schema.find("additionalProperties");
        const Path properties_path = schema_path.member_of("properties");
        const Path additional_path = schema_path.member_of("additionalProperties");
        for (auto it = value.begin(); it != value.end(); ++it) {
            const Path argument = path.member_of(it.key());
            if (has_properties) {
                if (const auto property = properties->find(it.key()); property != properties->end()) {
                    if (auto checked = validate(*property, it.value(), argument, properties_path.member_of(it.key()),
                                                depth + 1);
                        !checked)
                        return checked;
                    continue;
                }
            }
            if (additional == schema.end())
                continue;
            if (auto checked = validate(*additional, it.value(), argument, additional_path, depth + 1); !checked) {
                if (checked.error().code == ErrorCode::invalid_tool_arguments && additional->is_boolean())
                    return violation(argument, "unexpected argument");
                return checked;
            }
        }
    }
    return {};
}

bool accepts_everything(const json& schema) {
    return schema.is_null() || (schema.is_object() && schema.empty());
}

} // namespace

Result<void> validate_tool_schema(const json& schema) {
    if (accepts_everything(schema))
        return {};
    try {
        return check_schema(schema, Path{nullptr, "schema", std::nullopt}, 0);
    } catch (const std::exception&) {
        return fail(ErrorCode::internal, "Tool schema could not be checked.");
    }
}

Result<void> validate_tool_arguments(const json& schema, const json& arguments) {
    if (accepts_everything(schema))
        return {};
    try {
        return validate(schema, arguments, Path{nullptr, "arguments", std::nullopt},
                        Path{nullptr, "schema", std::nullopt}, 0);
    } catch (const std::exception&) {
        // Only allocation can fail here; do not let it take the session down.
        return fail(ErrorCode::internal, "Tool arguments could not be validated.");
    }
}

} // namespace arn::core
