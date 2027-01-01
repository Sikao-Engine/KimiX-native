src/qjs/ — the QuickJS sandbox (kimix-qjs)

kimix::qjs::Sandbox wraps the vendored quickjs-ng (https://github.com/quickjs-ng/quickjs)
interpreter behind a QuickJS-free C++ surface: a fresh JSRuntime/JSContext per
run, function_body (strict-mode async wrapper) and script input modes,
canonical-JSON result marshalling, the P3 frozen tools.* host bridge with a
Promise event pump, the P2 erasable TypeScript stripper and the P4 throw-away
kimix_qjs_worker process protocol.  P0 P1 P2 P3 P4 P5 P6 are complete.

NOT an isolation boundary for untrusted code

> The in-process kimix-qjs library is for trusted scripts, unit tests and
> the trusted C ABI embedding surface only.  It must never be linked into the
> agent process to execute model-generated PTC (Programmatic Tool Calling) code.
> QuickJS is C code and an engine memory-safety bug would be a process
> compromise.  PTC code runs in a throw-away worker process
> (kimix_qjs_worker, supervisor in src/ptc); the worker talks JSON over
> frames and exposes only host-registered JSON tools.  See .kimix_cache/plan.md
> for the full threat model and the worker protocol, and the "Honest Residual
> Risk & OS Jail Roadmap" section below.

Vendored interpreter

- Submodule path: src/ext/quickjs-ng
- Upstream: https://github.com/quickjs-ng/quickjs.git
- Pinned commit: 1be9d97be830a174ac53ff64fa3d819d264c62df (tag v0.19.0)
- Compiled core only: quickjs.c, dtoa.c, libregexp.c, libunicode.c
  (target quickjs-ng in src/ext/xmake.lua).  qjs.c, qjsc.c,
  quickjs-libc.c, unicode_gen.c, tests, examples and fuzzers are excluded.
  In particular no stdlib/os modules, module loader or CLI are compiled in.

Patch / upgrade workflow

Any local edit to src/ext/quickjs-ng MUST be exported to
src/ext/quickjs-ng.kimix.patch and documented there with its reason.  Never
leave an unrecorded dirty modification in the submodule.  At the pinned
baseline the patch ledger is comment-only (no diff) and the submodule is clean.

1. export/replay the patch: git -C src/ext/quickjs-ng apply ../../quickjs-ng.kimix.patch
2. update the pin commit recorded here and in the patch header
3. re-run the full test suite (and the ASan/UBSan/fuzz legs)

Public header rule

Only src/qjs/qjs_engine.h (internal) may #include <quickjs.h>.
qjs_sandbox.h and qjs_status.h never mention JSValue, JSContext or any
QuickJS symbol; external callers never get an interpreter handle.
scripts/check_quickjs_sandbox.py enforces this tree-wide (see "Static Guard").

P0/P1/P3 files

| File | Responsibility |
|---|---|
| qjs_api.h | KIMIX_QJS_API linkage macro (KIMIX_QJS_STATIC) |
| qjs_status.h | Status, message prefixes, Value, Stats, Result |
| qjs_sandbox.h | public C++ surface (Language, RunMode, Limits, ToolSpec, RunSpec, HostCall, HostReply, HostDispatcher, CancelToken, Sandbox) |
| qjs_engine.h | INTERNAL: the only include of <quickjs.h> |
| qjs_alloc.* | budgeted QuickJS allocator over the kimix gateway |
| qjs_env.* | bare environment, console capture, seeded Math.random |
| qjs_error.* | message format, sticky violations, bounded exceptions |
| qjs_value.* | strict JSON validator/canonicalizer + JS <-> Value marshalling |
| qjs_run.cpp | single evaluation / Promise event-pump boundary (microtasks + host wait) |
| qjs_sandbox.cpp | public Status/Value/Sandbox facade + strict bind_tool validation |
| qjs_host.h | INTERNAL: HostBridgeState, PendingHostCall, host_install / host_apply_reply / host_release |
| qjs_host.cpp | frozen tools.* namespace tree, ToolError class, Promise bridge trampoline |

P2 (TypeScript) files: qjs_ts_lex.h, qjs_ts.h/.cpp (erasable stripper),
qjs_tscheck.h/.cpp (TsStaticChecker contract + suppression precheck).

P3 also adds the C ABI pair src/api/ffi_qjs.{h,cpp} (ABI 4 introduced the
area; ABI 5 extended it with kimix_qjs_abi_version / kimix_qjs_version_string
and the kimix_qjs_last_message / _last_output / _last_value_text / _last_js
handle-snapshot accessors so copying a result out never re-executes the script
or checker; documented in docs/ffi.md, tested by tests/unit/api/test_ffi_qjs.cpp)
— in-process TRUSTED embedding only, never an isolation boundary.

P4 (worker process) files: qjs_protocol.h/.cpp (QuickJS-free framed wire
protocol: 4-byte big-endian length + strict JSON, protocol version 1, all 7
message kinds, duplicate-key / bounds / UTF-8 / finite-double validation) and
qjs_worker_main.cpp (the kimix_qjs_worker executable; target declared in
xmake.lua, links only kimix-core + kimix-qjs, never spawns child processes,
accepts only JavaScript run requests, serves at most one run and exits).
Parent side: src/ptc/ptc_supervisor.{h,cpp} (bounded warm pool, one worker
per run, handshake / wall / cancel-grace / crash handling, tool dispatch) over
the framed_child API in src/builtin_tools/process_runner.{h,cpp} (the only
file that calls reproc; Windows Job Object with KILL_ON_JOB_CLOSE +
ActiveProcessLimit=1, POSIX process group / RLIMIT_AS). Tests:
tests/unit/qjs/test_qjs_worker.cpp with the protocol fixture
tests/unit/qjs/qjs_fake_worker.cpp.

P5 (PTC adapter layer) files: src/ptc/ptc_signature.{h,cpp} (JSON Schema subset
-> declare const tools: { ... }; text shared verbatim by the prompt contract
and TsCheckRequest::tools_declaration), src/ptc/ptc_tool_bridge.{h,cpp}
(PtcToolset: whitelist, read-only-only default policy, approval exclude
vs reject_at_call, host-side JSON Schema argument validation, result
normalization to canonical JSON / { "text": "..." }, ToolRegistry adapter),
src/ptc/ptc_session.{h,cpp} (PtcSession: precheck -> mandatory
TsStaticChecker::check -> strip_typescript -> PtcSupervisor::run; it
never instantiates qjs::Sandbox).  See src/ptc/README.md.

P6 (hardening) additions: qjs_value.cpp write_canonical_bounded now sizes the
yyjson mutable-writer scratch buffer as cap_bytes + 1 + 4096 (the writer keeps
its per-level context stack at the END of the caller buffer; 64 levels * 32 B
= 2048 B plus alignment/NUL headroom) and verifies the written length against
cap_bytes, so a small JsonCaps::max_bytes (e.g. 128) no longer rejects
documents whose canonical text fits that cap.  scripts/check_quickjs_sandbox.py
is the static guard; tests/unit/qjs/test_qjs_security.cpp holds the security
regression probes (in-process and real worker), the tiny-cap regression and the
env-gated benchmark.

Static Guard

python scripts/check_quickjs_sandbox.py

Scans the tree (skipping src/ext/quickjs-ng/, .git/, build/, bin/, .xmake/,
.kimix_cache/ and similar build dirs; C/C++ comments // and /* */, Lua -- and
--[[ ]], and Python # comments are stripped first so prose never triggers a
false positive) and exits 1 with file:line: rule diagnostics on any of:

1. #include of quickjs.h outside src/qjs/qjs_engine.h (and #include of
   quickjs-libc.h anywhere);
2. direct QuickJS C API calls (JS_NewRuntime, JS_NewRuntime2, JS_NewContext,
   JS_NewContextRaw, JS_Eval, JS_AddIntrinsicEval, js_init_module_std,
   js_init_module_os) outside src/qjs/;
3. JS_SetModuleLoaderFunc anywhere in src/ or tests/;
4. compiling quickjs-libc / qjs.c / qjsc.c in src/ext/xmake.lua or
   src/qjs/xmake.lua;
5. direct reproc includes/calls in src/qjs/ or src/ptc/ (process creation
   goes only through src/builtin_tools/process_runner.*);
6. direct qjs::Sandbox usage/instantiation in src/ptc/ (PTC always runs in
   kimix_qjs_worker);
7. a dirty src/ext/quickjs-ng working tree (git -C src/ext/quickjs-ng status
   --porcelain non-empty) without a real diff (diff --git or --- / +++ lines)
   in src/ext/quickjs-ng.kimix.patch.

The sibling guard for the Lua sandbox, python scripts/check_lua_sandbox.py,
stays unchanged.  Run both guards after touching src/qjs, src/ptc, src/api/
ffi_qjs.*, the xmake build files or the vendored submodules.

QuickJS Memory-Safety & Submodule Upgrade/Patch Playbook

Pinned interpreter: src/ext/quickjs-ng at commit
1be9d97be830a174ac53ff64fa3d819d264c62df (tag v0.19.0), built as the static
quickjs-ng target from the four core translation units only (see "Vendored
interpreter").  The submodule is a reviewed pin, never an automatic tracking
branch; any local change is recorded in src/ext/quickjs-ng.kimix.patch as a
real unified diff with a reason, and the static guard (rule 7) fails the tree
on an unrecorded dirty submodule.

Manual upgrade drill (run by a developer on a reviewed upstream commit):

1. Select the target upstream commit/tag.  Read its release notes, security
   advisories and the diff; review the high-risk paths listed below.  Record
   the exact commit hash and tag.
2. Update the gitlink only:
     git -C src/ext/quickjs-ng fetch origin
     git -C src/ext/quickjs-ng checkout <commit>
     git add src/ext/quickjs-ng      (parent repo: stage the new gitlink)
   Do not touch src/ext/lua-language-server.
3. Replay the local patch:
     git -C src/ext/quickjs-ng apply ../../quickjs-ng.kimix.patch
   (use a 3-way apply if upstream moved lines, resolve conflicts, then
   re-export: git -C src/ext/quickjs-ng diff > ../quickjs-ng.kimix.patch and
   keep the reason/intent notes in the ledger header).  Update the pinned
   commit/tag in this README, src/qjs/xmake.lua, src/ext/xmake.lua and the
   patch header.
4. Run the static guard + full verification sweep:
     python scripts/check_quickjs_sandbox.py
     python scripts/check_lua_sandbox.py
     xmake build kimix-qjs kimix_qjs_worker kimix-llm kimix_api test_qjs_security
     xmake run test_qjs_sandbox test_qjs_ts test_qjs_tscheck test_qjs_worker \
               test_qjs_security test_ptc_bridge test_ffi_qjs test_kimix_api \
               test_ffi_lua test_builtin_process_runner
     KIMIX_QJS_BENCH=1 xmake run test_qjs_security   (record new numbers below)
5. Sanitizer / fuzz legs (separate CI jobs, not part of the default Windows
   debug build): ASan + UBSan (and LSan where available) over the sandbox,
   worker protocol, PTC adapter and FFI suites; libFuzzer/coverage fuzz runs
   for the TS stripper, the qjs_protocol decoder and the strict JSON reader
   (validate_strict_json / canonicalize_json).  No sanitizer finding may be
   suppressed; prefer fixing upstream and keep a local patch only when
   required.  (ASan/UBSan/fuzz harnesses are still outstanding repo work — see
   "Honest Residual Risk & OS Jail Roadmap".)
6. Confirm the submodule state:
     git -C src/ext/quickjs-ng status --porcelain   (empty, or exactly the
   working tree described by src/ext/quickjs-ng.kimix.patch) and re-run the
   static guard.

High-risk interpreter paths to watch in every audit/upgrade:

- allocator: src/qjs/qjs_alloc.* wraps the QuickJS JSMallocFunctions over the
  kimix::allocate/deallocate gateway with budget + single-allocation cap +
  sticky OOM.  jsmalloc_usable_size / realloc / OOM-unwind paths are a prime
  source of memory-safety bugs; never let QuickJS see the system allocator.
- GC / reference counting: cycle collection, JS_FreeValue teardown, job queue
  (Promise) ownership, and the memory_leaked == 0 assertion in every run.
- Proxy and exotic objects: the serializer checks JS_IsProxy / prototype /
  class ids at C level and must never invoke guest hooks; changes to Proxy
  traps, prototype chains or class IDs deserve targeted probes.
- regex engine (libregexp.c): catastrophic backtracking is a ReDoS hazard and
  regex execution is native code — the worker wall deadline + supervisor
  kill_tree is the containment (see the ReDoS regression test).
- atomics / SharedArrayBuffer: SAB and Atomics are deliberately NOT installed
  in the raw context/environment; watch upstream changes to the raw-context
  intrinsics or stdatomic-backed Atomics wait/notify (quickjs.c is compiled
  with C11 atomics on MSVC / pthread on POSIX).
- also: dtoa number formatting, UTF-8 string handling, ArrayBuffer / TypedArray
  bounds, and the QuickJS interrupt handler reentrancy used for cancel/timeouts.

Honest Residual Risk & OS Jail Roadmap

Process isolation is the primary containment, and it is NOT an OS permission
jail.  PTC code runs in a throw-away kimix_qjs_worker process, never in the
agent process; the supervisor bounds frames/results, kills on wall timeout /
cancel grace expiry / crash, caps worker memory, and runs the worker with a
clean environment and a fresh temporary working directory (Windows Job Object
with KILL_ON_JOB_CLOSE + ActiveProcessLimit=1; POSIX process group +
RLIMIT_AS).  However, the worker still runs with the CURRENT USER'S OS
permissions: a successful memory-corruption exploit inside QuickJS/libregexp
(or a bug in the host tool bridge) could read/write files and open network
connections that the user can reach.  The JS-level capability surface is
minimal (no fs/net/env/process/module loader/eval/Function/timers/SAB/Atomics/
WebAssembly; frozen tools.* tree; no host object or pointer crosses the
boundary) and every probe is a regression test, but the native memory-safety
risk is real and is not overstated here.

Planned pluggable OS jail backends (follow-up; not implemented yet):

- Windows: AppContainer profile for the worker process (least-privilege
  token, no network capability unless explicitly granted, restricted file
  access) combined with the existing Job Object mitigations (KILL_ON_JOB_CLOSE,
  ActiveProcessLimit=1, add memory/CPU limits).
- Linux: Bubblewrap (bwrap) / unprivileged namespaces (mount, user, pid, net
  via --unshare-all, --new-session), a seccomp-BPF filter allowing only the
  syscalls the worker needs, no_new_privs, read-only root plus an empty
  private tmpfs as the working directory.
- macOS: sandbox-exec (deny-default SBPL profile) or the App Sandbox, allowing
  only process and temp-dir operations required by the worker.
- Interface: a pluggable WorkerJail / launcher layer behind framed_child /
  SupervisorConfig, plus a fail-closed preflight: when a jail backend is
  configured as required and unavailable, PtcSupervisor refuses to spawn/run
  with a clear WORKER: error instead of silently degrading to no jail.

Other outstanding follow-ups (caveats): Linux/macOS test and benchmark runs;
ASan/UBSan/LSan CI legs and libFuzzer harnesses for the TS stripper, protocol
codec and strict JSON reader; release-build benchmarks (numbers below are a
debug build).

Benchmark Results

Measured once with `KIMIX_QJS_BENCH=1 xmake run test_qjs_security` on a
Windows x64 MSVC DEBUG build (unoptimized; default xmake debug configuration),
10-run averages unless noted.  Debug numbers are for regression/relative
comparison only — re-measure a release build before tuning default Limits or
the warm-pool size.  The benchmark is env-gated: without KIMIX_QJS_BENCH=1 the
suite skips it and stays fast.

| Measurement | Result |
|---|---|
| Cold worker run (spawn + ready handshake + eval + exit), 10 runs | 10.86 ms avg |
| Worker spawn + ready handshake only (warm_up), 10 runs | 7.50 ms avg |
| Warm-pool run (claim idle worker + eval + synchronous replenish), 10 runs | 10.83 ms avg |
| Warm idle hit + eval + teardown (warm-pool run minus spawn+handshake) | 3.34 ms |
| TS strip (356-byte sample, 200 iterations) | 0.1645 ms/strip (2164 bytes/ms) |
| 100 sequential tool calls over worker IPC | 1591.16 ms total (62.8 calls/sec) |
| Infinite JS loop cancel latency (cancel_grace_ms = 100) | 3.27 ms after cancel (−96.73 ms past grace, status cancelled: the sandbox interrupt handler cancelled gracefully, no kill needed) |
| ReDoS wall-deadline hard kill (max_wall_ms = 500) | 512.99 ms elapsed (12.99 ms past deadline, status timeout; supervisor kill_tree) |

Notes on these numbers:
- With idle_pool_size = 1 the supervisor replenishes the warm pool
  SYNCHRONOUSLY inside run() before returning, so the warm-pool run number
  includes the replacement spawn; the warm worker saves spawn latency before
  the script starts, but the next worker's spawn is paid before run() returns.
  A background replenish would make warm hits visibly cheaper — follow-up if
  PTC latency becomes tool-call dominated.
- The 100-tool-call path includes the supervisor's per-call host thread and
  its 5-20 ms poll slices on a debug build; it is IPC + host-dispatch
  overhead, not QuickJS execution time.
- The ReDoS wall-deadline row is the real hard-kill measurement (supervisor
  kill_tree); a plain infinite JS loop is stopped earlier by the worker's own
  sandbox interrupt handler via the cancel frame, so it lands well before
  cancel_grace_ms expires.

Packaging / worker locator

publish.py currently packages ONLY runtime_py (runtime_py.pyd on Windows
/ runtime_py.so on Linux; BUILD_TARGETS = ("runtime_py",)), so the
release archive contains no CLI/agent binary and needs no kimix_qjs_worker
companion today.  When CLI or agent binaries are packaged, ship
kimix_qjs_worker (kimix_qjs_worker.exe on Windows) in the SAME directory as
the main executable.  PtcSupervisor::locate_worker_executable resolves the
worker in this order:
  1. explicit path (SupervisorConfig::worker_executable) - returned as-is,
     so a misconfigured path fails at spawn instead of silently falling back;
  2. a sibling of the current executable named kimix_qjs_worker(.exe);
  3. the KIMIX_QJS_WORKER_PATH environment variable (development/test only).
When no worker resolves or the worker fails, the run fails with
Status::worker ("WORKER: ...") - there is never an in-process fallback.
