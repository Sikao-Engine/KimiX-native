# src/ptc/ — the PTC adapter layer (kimix-llm)

`kimix::ptc` turns the QuickJS worker process (`kimix_qjs_worker`, protocol in
`src/qjs/qjs_protocol.h`) into Programmatic Tool Calling for the agent: it
generates the TypeScript `tools` declaration from JSON Schemas, adapts the
built-in tools / `ToolRegistry` into validated JSON tools, and runs one
throw-away worker per script through the mandatory TypeScript
check → erase pipeline.

## Modules

| File | Responsibility |
|---|---|
| `ptc_signature.{h,cpp}` | JSON Schema subset → `declare const tools: { ... };` (dotted tool names become nested readonly namespaces, tools sorted deterministically, JSDoc sanitized). One generator feeds both `ptc_prompt_contract()` (model prompt) and `TsCheckRequest::tools_declaration` (static check harness). Unmappable / too-deep schemas degrade to `JsonValue` / `Record<string, JsonValue>` or fail in `strict_schemas` mode. |
| `ptc_tool_bridge.{h,cpp}` | `PtcToolset` = whitelist + policy + host-side argument validation + result normalization. `ToolAccessPolicy::read_only_only` (default) rejects mutating tools; `ApprovalMode::exclude` (default) refuses approval-gated tools at add time while `reject_at_call` exposes them and answers `ToolError("APPROVAL_REQUIRED", ...)` without invoking the handler. Arguments are validated against the JSON Schema subset BEFORE the handler runs (`INVALID_ARGS`); schema meta-validation reuses `builtin_tools::schema_validate`. Results: valid JSON canonicalized, text wrapped into `{ "text": "..." }`, invalid/oversized rejected (`INVALID_RESULT`). `add_from_registry()` adapts `Tool` subclasses (fresh instance per call on a session copy) and external wire tools by allowlist, with a pluggable classifier and dotted exposed-name aliases. `classify_ptc_error()` maps `qjs::Status` to `tool_status` + stable code. |
| `ptc_session.{h,cpp}` | `PtcSession` owns a `PtcToolset` + `PtcSupervisor`. TypeScript: `precheck_typescript_source` → mandatory `TsStaticChecker::check` (null checker / unavailable checker fail closed with `TYPECHECK:` and zero workers spawned) → `strip_typescript` → supervisor; JavaScript passes straight through and NEVER calls the checker. `PtcResult` records `typechecked`, `typecheck_ms`, `typecheck_diagnostics`, `strip_ms`. `format_ptc_tool_output()` renders `{ ok, status, message, value, output, stats }` JSON for a future agent `ptc/run_code` entry. |
| `ptc_supervisor.{h,cpp}` | P4: bounded warm pool, one worker per run, handshake / wall timeout / cancel grace / crash handling, host-side tool dispatch over `process_runner`'s `framed_child` (the only reproc caller). |
| `ptc_tscheck_tsc.{h,cpp}` | P2: default `TsStaticChecker` adapter (`tsc --noEmit` in a private temp dir through `process_runner`, diagnostics mapped back to the original chunk/line, temp paths redacted). |

Rules kept by every file here: no QuickJS header or engine type, no
`qjs::Sandbox` instantiation (PTC always runs inside `kimix_qjs_worker`), no
direct `reproc` use, no exceptions / RTTI, `kimix::` containers and the
`kimix::allocate` / `kimix::deallocate` gateway.

## Packaging / worker deployment

`publish.py` currently ships only `runtime_py` (`runtime_py.pyd` /
`runtime_py.so`), not the CLI/agent binaries, so it does not need a worker
companion today.  When packaging CLI or agent executables, ship
`kimix_qjs_worker` (`kimix_qjs_worker.exe` on Windows) beside the main
executable: `PtcSupervisor::locate_worker_executable` resolves an explicit
`SupervisorConfig::worker_executable`, then a sibling of the current
executable, then `KIMIX_QJS_WORKER_PATH` (development/test only).  A missing
worker fails with `Status::worker` ("WORKER: ...").

## Tests

- `tests/unit/ptc/test_ptc_bridge.cpp` — signature mapping, prompt contract,
  toolset policy / approval / argument validation / result normalization,
  registry adapter, and end-to-end `PtcSession` runs against the real
  `kimix_qjs_worker` (JS Promise.all, TS check → strip → worker with a fake
  checker, fail-closed type errors / null / unavailable checker / suppression
  directives / non-erasable TS, catchable `ToolError`, cancellation, output
  envelope, warm_up/shutdown).
- `tests/unit/qjs/test_qjs_tscheck.cpp` — the `TscProcessChecker` adapter and
  the precheck contract.
- `tests/unit/qjs/test_qjs_worker.cpp` — protocol, worker executable and
  supervisor.
