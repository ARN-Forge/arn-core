# Tool Safety: Permissions, Policy and Confirmation

Headers:
- `arn/core/tool/tool_permissions.hpp`: `ToolPermission`, `ToolPermissions`, `ToolPolicy`, `authorize_tool()`
- `arn/core/tool/tool_schema.hpp`: `validate_tool_arguments()`
- `arn/core/tool/tool_executor.hpp`: `execute_tool_call()`, `ToolCallOutcome`
- `arn/core/tool/tool.hpp`: `ToolDefinition::permissions`, `ToolContext`

Tools are a generic ARN Core capability. A tool might look up a weather forecast, query a database, send an email, control a device, or edit a file.

## 1. What this is, and what it is not

The permission system is an **application-level policy mechanism**:

- **Authors declare.** A tool's author declares the kinds of effects the tool has.
- **The application decides.** Your application decides, in trusted configuration, which kinds are allowed, which need the user's confirmation, and which are refused.
- **ARN Core enforces.** It checks that decision before every call.
- **The model cannot change it.** The model only picks a tool name and arguments; nothing it writes can change a declaration or the policy.

It is **not a sandbox**:

- Tools are native code running in your process with your process's rights.
- A tool that declares `read` but writes files is not stopped. The declaration is a statement by a trusted author, not an enforced boundary.
- To contain code you do not trust, use operating-system mechanisms: separate accounts, containers, seccomp/AppArmor, Windows AppContainer, or a separate process with restricted rights.

**Side effects are not rolled back.** When a prompt fails or is cancelled after a tool ran, the conversation history is rolled back, but whatever the tool did (a file written, a message sent) stays done. Tools are never retried automatically.

## 2. Declaring permissions

```cpp
enum class ToolPermission : std::uint32_t {
    read,              // reads application data, files or local state
    write,             // creates, modifies or deletes persistent data
    execute,           // runs programs, scripts or code
    network,           // contacts other hosts
    external_effects,  // effects the application cannot undo: messages, payments, publishing, devices
};
```

- `ToolDefinition::permissions` is a `std::optional<ToolPermissions>`.
- An empty set (`ToolPermissions{}`) means pure computation.
- Leaving the field unset means **undeclared**.
- Permissions are never sent to the model.

```cpp
static const arn::core::ToolDefinition definition{
    .name = "send_invoice",
    .description = "Emails an invoice to a customer.",
    .parameter_schema = {{"type", "object"},
                         {"properties", {{"customer_id", {{"type", "string"}}},
                                         {"amount", {{"type", "number"}, {"exclusiveMinimum", 0}}}}},
                         {"required", {"customer_id", "amount"}},
                         {"additionalProperties", false}},
    .permissions = arn::core::ToolPermission::network | arn::core::ToolPermission::external_effects,
};
```

## 3. The application's policy

```cpp
struct ToolPolicy {
    PermissionDecision read{allow};
    PermissionDecision write{ask_user};
    PermissionDecision execute{ask_user};
    PermissionDecision network{ask_user};
    PermissionDecision external_effects{ask_user};
    PermissionDecision undeclared{deny};       // tools without a declaration
    bool legacy_self_confirmation{false};      // see section 8
    std::map<std::string, ToolPermissions, std::less<>> classifications; // the host's view of a tool, by name
    std::map<std::string, PermissionDecision, std::less<>> tool_decisions; // per-tool decision, by name
};
```

Decision for one tool (`authorize_tool()`):

1. **Effective permissions:** `classifications[name]` if the application classified the tool, otherwise the tool's own declaration. With neither, the tool is undeclared and gets `undeclared`.
2. **Category rule:** the strictest decision over the tool's categories (deny > ask_user > allow). Unknown permission bits are denied. An empty set is allowed.
3. **Per-tool override:** `tool_decisions[name]`, when present, replaces that result.
4. **Confirmation floor:** a tool whose `requires_confirmation()` is `true` is never below `ask_user`.

The defaults are conservative:

- reads run;
- writes, execution, network access and external effects need confirmation;
- undeclared tools are refused;
- invalid enum values count as `deny`.

```cpp
arn::core::ToolPolicy policy;                         // conservative defaults
policy.network = arn::core::PermissionDecision::allow; // this app may call web APIs freely
policy.tool_decisions["delete_account"] = arn::core::PermissionDecision::deny;
policy.classifications["legacy_export"] = arn::core::ToolPermission::write; // classify an old tool

arn::core::AgentSession session({.system_instruction = "...", .tool_policy = policy});
session.set_tool_policy(policy); // or later; applies to the next prompt
```

Both the policy and the confirmation handler come from your code. Prompt text, tool arguments, tool results and stored conversations cannot grant anything.

## 4. The execution pipeline

`AgentSession` runs every model tool call through `execute_tool_call()`. `AgentRuntime` does the same through its session. You can also call it yourself when driving `IChatModel` directly.

| Step | On failure | Sent to the model (`error_code`) | `ToolCallStatus` |
|---|---|---|---|
| 1. Cancellation check | prompt ends with `canceled` | — | `canceled` |
| 2. Malformed arguments (`argument_error`, not an object) | not executed | `invalid_tool_arguments` | `invalid_arguments` |
| 3. Lookup in the registry | not executed | `unknown_tool` | `unknown_tool` |
| 4. Schema validation (`validate_tool_arguments`) | not executed | `invalid_tool_arguments` | `invalid_arguments` |
| 5. Policy | not executed | `permission_denied` | `denied` |
| 6. Confirmation (when `ask_user`) | not executed | `confirmation_required` (no handler), `confirmation_denied` (declined) | `confirmation_required`, `denied` |
| 7. Cancellation check (a stop during confirmation wins over the approval) | prompt ends with `canceled` | — | `canceled` |
| 8. Execution | tool exception: the prompt ends with `tool_execution` (`send()`), or the exception propagates (`prompt()`) | `tool_failed` | `exception` |
| 9. Result | `ToolResult::failure()` is passed to the model as is | the tool's payload | `completed` / `tool_failed` |

- **Order:** results go back to the model in the order of the calls, each with its call ID, so the model can recover from refusals and errors.
- **Cancellation:** a cancelled prompt rolls the history back.
- **Error codes:** `ToolCallOutcome::error` carries the classified Stage 2 `Error`:
  - `invalid_tool_arguments`, `unknown_tool` (new, 21) and `permission_denied`;
  - `canceled`;
  - `tool_execution`;
  - `internal`, for a confirmation handler that threw.
- **No retries:** a call is executed at most once. Provider retries resend the HTTP request, never the tool. Each call needs its own approval.
- **No session locks held:** while the pipeline waits for a confirmation or runs a tool, `history()`, `session_entries()`, `export_conversation()` and every settings getter and setter answer at once. They show the conversation as of the last completed prompt.

### Schema validation (fail-closed, Stage 5.1)

ARN Core validates arguments with a deliberately small subset of JSON Schema. Since Stage 5.1 the subset **fails closed**: a schema that uses a constraint the validator cannot enforce is rejected, so a constraint is never silently left unchecked.

| Group | Keywords | Effect |
|---|---|---|
| Enforced | `type` (incl. arrays of types; `integer` accepts `3.0`), `properties`, `required`, `additionalProperties` (boolean or schema), `items` (one schema), `enum`, `const`, `minimum`, `maximum`, `exclusiveMinimum`, `exclusiveMaximum`, `minLength`, `maxLength` (code points), `minItems`, `maxItems`, `nullable` (OpenAPI/Gemini), `propertyOrdering` (Gemini hint) | checked |
| Annotations | `title`, `description`, `default`, `examples`, `$comment`, `$schema`, `$id`, `deprecated`, `readOnly`, `writeOnly`, `format`, `contentEncoding`, `contentMediaType`, `$defs`, `definitions`, any `x-*` | ignored, never affect validity |
| Rejected | everything else, for example `pattern`, `patternProperties`, `anyOf`, `oneOf`, `allOf`, `not`, `$ref`, `if`/`then`/`else`, `dependentRequired`, `propertyNames`, `minProperties`, `multipleOf`, `uniqueItems`, `contains`, `prefixItems`, `unevaluatedProperties`, unknown or misspelled keywords | the tool is refused |

**`format` is an annotation.** In JSON Schema 2019-09 and later, `"format": "email"` does not validate anything; ARN Core does not check it either.

Malformed constructs are rejected too:
- an unknown type name (`"type": "date"`);
- a non-array `required`;
- a negative or fractional `minLength`;
- the tuple form of `items`;
- a schema that is neither an object nor a boolean;
- nesting deeper than 64 levels.

Boolean schemas work: `true` accepts everything, `false` accepts nothing. A null or empty schema accepts any argument object.

**Where it is checked:**
- **Registration.** `ToolRegistry::register_tool()` returns `false` for such a tool. The new `ToolRegistry::add_tool()` returns `invalid_argument` naming the keyword and its location:

  ```
  Tool 'search': Tool schema schema.properties.path: unsupported keyword 'pattern' (it would not be enforced; see tool_schema.hpp)
  ```

  `validate_tool_schema()` runs the same check on its own.
- **Call time.** A definition that changes after registration is caught: the call ends with `ToolCallStatus::invalid_tool_definition` (`invalid_configuration`; `error_code: "tool_unavailable"` for the model) and is never executed.

Argument errors name the location (`arguments.items[2]: expected integer`) and never the values.

**Migrating a schema that is now rejected:** remove the unsupported keyword, enforce the rule inside `execute()`, and describe it to the model in `description`, for example "a path below /tmp".

## 5. Confirmation

When the policy says `ask_user`, the handler receives a `ConfirmationRequest` for **this exact call**:

| Field | Content |
|---|---|
| `name`, `arguments` | the tool and the exact arguments that will be executed |
| `summary` | `Allow tool 'send_invoice' (network\|external_effects)?` |
| `permissions` | the effective permissions |
| `changes_state` | true for anything beyond `read` (and for undeclared tools) |
| `call_id` | the model's tool-call ID |
| `stop_token` | triggered when the prompt is cancelled; stop waiting and return `false` |

The approval is bound to the action:

- **Exact arguments run.** The tool receives exactly the arguments shown. If they were modified during approval (for example by a handler casting away `const`), the call is refused.
- **No double prompt for the same action.** If the tool asks again through `ToolContext::confirm` for the same name and arguments, the answer is "yes" without asking. Any other request (different arguments or another action) goes to the handler again.
- **One call only.** An approval never carries over to another call.

**Cancellation while waiting:** `ConfirmationGate::wait(emit, timeout, request.stop_token)` returns `false` as soon as the prompt is stopped. `emit` now runs without the gate's lock, so it may call `answer()` directly.

**Handler exceptions:**
- `send()`: the tool is not executed and the prompt fails with `internal`;
- `prompt()`: the exception propagates, as before.

Ordinary read-only calls are not confirmed unless the policy says so.

## 6. ToolContext

```cpp
struct ToolContext {
    const std::atomic_bool* cancel_requested; // older flag (prompt())
    ConfirmationFn confirm;                   // ask for an additional, more specific approval
    std::stop_token stop_token;               // send(), AgentRuntime: cancellation
    std::string_view call_id;                 // Stage 5
    ToolPermissions permissions;              // Stage 5: what the policy granted (informational)
    bool confirmed;                           // Stage 5: the user approved this exact call
};
```

`ToolContext` carries no API keys, no provider objects and no session internals, and there is no global context.

Long-running tools should check `stop_token.stop_requested()` or register a `std::stop_callback`. Since Stage 5, `AgentRuntime` passes a real stop token too.

## 7. Examples

**A generic tool that needs no confirmation**:

```cpp
class ConvertTemperature final : public arn::core::ITool {
public:
    const arn::core::ToolDefinition& definition() const noexcept override {
        static const arn::core::ToolDefinition definition{
            .name = "convert_temperature",
            .description = "Converts Celsius to Fahrenheit.",
            .parameter_schema = {{"type", "object"},
                                 {"properties", {{"celsius", {{"type", "number"}}}}},
                                 {"required", {"celsius"}},
                                 {"additionalProperties", false}},
            .permissions = arn::core::ToolPermissions{}, // pure computation
        };
        return definition;
    }
    arn::core::ToolResult execute(const nlohmann::json& args, const arn::core::ToolContext&) override {
        return arn::core::ToolResult::success({{"fahrenheit", args.at("celsius").get<double>() * 9 / 5 + 32}});
    }
};
```

**A tool that requires confirmation.** Under the default policy, `external_effects` already means `ask_user`, so the tool only has to declare it:

```cpp
class SendSms final : public arn::core::ITool {
public:
    const arn::core::ToolDefinition& definition() const noexcept override {
        static const arn::core::ToolDefinition definition{
            .name = "send_sms",
            .description = "Sends a text message.",
            .parameter_schema = {{"type", "object"},
                                 {"properties", {{"to", {{"type", "string"}}}, {"text", {{"type", "string"}, {"maxLength", 160}}}}},
                                 {"required", {"to", "text"}}},
            .permissions = arn::core::ToolPermission::network | arn::core::ToolPermission::external_effects,
        };
        return definition;
    }
    arn::core::ToolResult execute(const nlohmann::json& args, const arn::core::ToolContext& context) override {
        // Runs only after the user approved exactly these arguments.
        if (context.stop_token.stop_requested())
            return arn::core::ToolResult::failure("Cancelled.");
        return arn::core::ToolResult::success({{"sent", gateway_.send(args.at("to"), args.at("text"))}});
    }
private:
    SmsGateway gateway_;
};

session.set_confirmation_handler([](const arn::core::ConfirmationRequest& request) {
    std::cout << request.summary << '\n' << request.arguments.dump(2) << "\nApprove? [y/N] ";
    std::string answer;
    std::getline(std::cin, answer);
    return answer == "y";
});
```

## 8. Migrating existing tools

**What keeps working:**
- Existing tools compile unchanged, because every new field has a default.
- `requires_confirmation()`, `ToolContext::confirm`, `ConfirmationFn`, `IConfirmationHandler` and `ConfirmationGate` keep their meaning.

**Compatibility mode** (`AgentConfig::tool_policy` unset, which means `ToolPolicy::compatible()`):

| Tool | Behavior |
|---|---|
| Undeclared, `requires_confirmation() == false` | runs as before |
| Undeclared, `requires_confirmation() == true`, handler set | runs; the tool asks through `ToolContext::confirm` itself, as before |
| Undeclared, `requires_confirmation() == true`, **no handler** | **refused** (`confirmation_required`). Before Stage 5 it ran unconfirmed, because the usual `if (context.confirm && !context.confirm(req))` check skips an empty handler. |
| Declared | full policy: reads run; other categories need confirmation |

Recommended migration:

1. **Declare** `permissions` on each tool.
2. **Remove the self-confirmation** from `execute()`. Keep it only for extra, situation-specific approvals, such as "delete more than 100 records?". If you keep a self-check for the same action, it is answered without a second prompt.
3. **Configure** a `ToolPolicy` explicitly. Its default refuses undeclared tools.

Other changes:

- **Schema validation is new:** calls whose arguments violate the tool's schema are no longer executed. Make schemas match what the tool accepts.
- **Unsupported schema keywords (Stage 5.1):** a tool whose schema uses `pattern`, `anyOf`, `$ref` or another unsupported keyword is no longer registered (`register_tool()` returns `false`; `add_tool()` says why). See the schema section above.
- **`ToolRegistry::execute()`** still exists for low-level dispatch, but performs no validation, policy or confirmation. Use `execute_tool_call()`.
- **`ToolRegistry::definition_list()`** returns the definitions without copying them; `definitions()` still copies.
- **`ConfirmationRequest::changes_files`** is deprecated: use `changes_state` and `permissions`.

## 9. Future extension points (not implemented)

- An application-supplied context object for tools (user or tenant identity).
- Resumable confirmations: return `needs_confirmation`, then continue the turn after an asynchronous approval.
- Per-argument policies, for example allowing writes only below a directory. Today these belong in the tool or in a per-tool `tool_decisions` entry.
- OS-level isolation for tool processes.
