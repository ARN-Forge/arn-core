/**
 * @file tool_schema.hpp
 * @brief Validation of tool parameter schemas and of model-supplied arguments.
 *
 * ARN Core implements a deliberately small subset of JSON Schema, enough for
 * the parameter schemas used in function calling. It fails closed: a schema
 * that uses a constraint this validator cannot enforce is rejected (the tool is
 * not registered, and is never executed), instead of being half-checked.
 *
 * Enforced keywords:
 *
 * | Keyword | Meaning |
 * |---|---|
 * | `type` | "object", "array", "string", "number", "integer", "boolean", "null", or a non-empty array of them. "integer" accepts numbers with an integral value (3.0). |
 * | `properties` | Schemas of named object members (applied when the member is present) |
 * | `required` | Member names that must be present |
 * | `additionalProperties` | `false` rejects members not in `properties`; a schema validates them |
 * | `items` | One schema for every array element (the array/tuple form is not supported) |
 * | `enum`, `const` | Allowed values (compared as JSON) |
 * | `minimum`, `maximum`, `exclusiveMinimum`, `exclusiveMaximum` | Numeric bounds (numbers) |
 * | `minLength`, `maxLength` | String length in Unicode code points |
 * | `minItems`, `maxItems` | Array length |
 * | `nullable` | OpenAPI/Gemini: `true` also accepts null |
 * | `propertyOrdering` | Gemini ordering hint (form checked, no effect) |
 *
 * Boolean schemas are supported (`true` accepts everything, `false` nothing).
 *
 * Ignored annotations (never affect validity): `title`, `description`,
 * `default`, `examples`, `$comment`, `$schema`, `$id`, `deprecated`,
 * `readOnly`, `writeOnly`, `format`, `contentEncoding`, `contentMediaType`,
 * `$defs`/`definitions`, and any `x-*` extension. `format` is an annotation in
 * JSON Schema 2019-09 and later: "format": "email" is NOT checked.
 *
 * Rejected: every other keyword, including `pattern`, `patternProperties`,
 * `anyOf`, `oneOf`, `allOf`, `not`, `$ref`, `if`/`then`/`else`,
 * `dependentRequired`, `dependentSchemas`, `propertyNames`, `minProperties`,
 * `maxProperties`, `multipleOf`, `uniqueItems`, `contains`, `prefixItems`,
 * `unevaluatedProperties`, and unknown or misspelled keywords. Malformed
 * values (`"type": "date"`, a non-array `required`, a negative `minLength`)
 * and nesting deeper than 64 levels are rejected too. Enforce such rules inside
 * the tool and describe them to the model in `description`.
 *
 * A null or empty schema accepts every argument object.
 */

#pragma once

#include "arn/core/error.hpp"

#include <nlohmann/json.hpp>

namespace arn::core {

/**
 * @brief Checks that `schema` only uses what validate_tool_arguments() enforces.
 * @return ErrorCode::invalid_argument naming the first problem and its location,
 *         for example "Tool schema schema.properties.city: unsupported keyword
 *         'pattern' ...". ToolRegistry runs this when a tool is registered.
 */
[[nodiscard]] Result<void> validate_tool_schema(const nlohmann::json& schema);

/**
 * @brief Checks `arguments` against `schema`.
 * @return ErrorCode::invalid_tool_arguments naming the first violation and its
 *         location (for example "arguments.items[2]: expected integer"); the
 *         message never contains argument values. ErrorCode::invalid_argument
 *         when the schema itself is unsupported or malformed (as from
 *         validate_tool_schema()).
 */
[[nodiscard]] Result<void> validate_tool_arguments(const nlohmann::json& schema, const nlohmann::json& arguments);

} // namespace arn::core
