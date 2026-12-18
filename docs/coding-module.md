# The Coding Module and the Generic Core

ARN Core is a general-purpose agent framework. Coding-agent functionality (used by ARN Code) lives in an optional module, so non-coding applications can build and ship the core without it.

## 1. What is where

| Generic core (always built) | Optional coding module (`ARN_CORE_WITH_CODING_WORKFLOW`, ON by default) |
|---|---|
| `AgentSession`, `IChatModel`, providers | `coding/standard_agents.hpp`: `standard_agents::explorer()`, `planner()`, `coder()`, `reviewer()`, `make_registry()` |
| Tools: `ITool`, `ToolRegistry`, `ToolPolicy`, `execute_tool_call()` | `coding/agent_orchestrator.hpp`: `AgentOrchestrator`, the fixed Explorer → Planner → Coder → Reviewer workflow |
| `ContextManager`, `ContextBuilder`, conversation persistence | |
| `AgentRuntime`, `AgentRegistry`, `AgentProfile`, `AgentTask`, `AgentResult` | |

ARN Core contains **no file, shell or git tools**. The standard coding profiles refer to tool names (`list_files`, `read_file`, `search_files`, `write_file`, `delete_file`) that the host application implements and registers.

## 2. Building without the coding module

```bash
cmake -S . -B build -DARN_CORE_WITH_CODING_WORKFLOW=OFF
```

- The library is built without `src/coding/`.
- `arn::core` gets `ARN_CORE_CODING_WORKFLOW=0` as a public compile definition.
- The coding headers are not installed.
- The two coding tests are not built.

Everything else, including AgentRuntime with tool bindings, works the same.

## 3. Compatibility

- `arn/core/agent/agent_orchestrator.hpp` still exists: it includes `arn/core/coding/agent_orchestrator.hpp`.
- `arn/core/agent/agent_registry.hpp` still declares `standard_agents` by including `arn/core/coding/standard_agents.hpp`, unless `ARN_CORE_CODING_WORKFLOW` is `0`.
- Namespaces and names are unchanged, so ARN Code compiles without edits.

New code should include the `coding/` headers directly; the forwarding headers will be removed in a later major version.

## 4. Coding-flavored parts that stay in the core (deferred)

These are in the core's public API and are used by `AgentRuntime` or the data model. Moving them would break existing users without a clear benefit in this stage.

- **`OperationClass`** (`read_file`, `write_file`, `delete_file`, `run_command`, `network`, `git_commit`, `git_push`) and **`AgentPermissions`** classify `AgentRuntime` tool bindings. Stage 5 maps them onto the generic `ToolPermission` categories (`tool_permissions_for()`), and `AgentRuntime` enforces them through the generic `ToolPolicy`.
  - Recommended later step: let `AgentToolBinding` and `AgentProfile` take `ToolPermissions` and decisions per category directly, and deprecate `OperationClass`.
- **`ArtifactType`** values such as `exploration_report`, `implementation_plan`, `change_summary`, `test_result` and `review_report`. Non-coding applications use `ArtifactType::generic`.
- **`AgentTask::working_directory`**, which `AgentTask::valid()` requires. Non-coding tasks can pass any non-empty placeholder; it is metadata only (never `chdir`, never a sandbox).
  - Recommended later step: make it optional.
- **`ConfirmationRequest::changes_files`**: deprecated alias of `changes_state`.
- **Progress text "Running project tool: <name>":** kept because applications may match on it.
