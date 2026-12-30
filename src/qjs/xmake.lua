-- Kimix QuickJS sandbox (src/qjs)
--
-- Target: kimix-qjs -- a STATIC library wrapping the vendored quickjs-ng core
-- (src/ext/quickjs-ng, submodule pinned at commit
-- 1be9d97be830a174ac53ff64fa3d819d264c62df, tag v0.19.0) behind the public
-- C++ surface of qjs_sandbox.h / qjs_status.h.  The public headers never
-- include quickjs.h or mention JSValue / JSContext; only the internal
-- qjs_engine.h includes the QuickJS C API.
--
-- IMPORTANT SECURITY NOTE: kimix-qjs is an in-process library for trusted
-- scripts, unit tests and the trusted C ABI embedding surface.  It is NOT an
-- isolation boundary for untrusted PTC code: PTC runs in a throw-away worker
-- process (src/ptc).  See src/qjs/README.md.
--
-- Files (P1 bare JS sandbox, one concern each):
--   qjs_api.h      the KIMIX_QJS_API linkage macro family
--   qjs_status.h   Status, message prefixes, Value, Stats (incl. memory_leaked), Result
--   qjs_sandbox.h  the public C++ surface (Sandbox, Limits, RunSpec, ...)
--   qjs_value.h    QuickJS-free strict JSON validation/canonicalization helpers
--   qjs_engine.h   INTERNAL: the only header allowed to include <quickjs.h>
--   qjs_alloc.*    budgeted JSMallocFunctions over the kimix gateway
--   qjs_error.*    unified message format, sticky violations, bounded exceptions
--   qjs_value.*    JS <-> canonical JSON marshalling + strict JSON reader
--   qjs_env.*      bare environment, console capture, seeded Math.random
--   qjs_run.cpp    single evaluation/event-pump boundary, budgets, cancel
--   qjs_sandbox.cpp  public Status/Value/Sandbox facade
--
-- Dependencies: kimix-core (kimix::string/vector, Clock, mimalloc gateway) and
-- the vendored `quickjs-ng` core static library.  `quickjs-ng` cannot live
-- inside kimix-core, so (exactly like src/script's `lua` dep) this module
-- declares it directly.
--
-- Build: xmake build kimix-qjs -> bin/<mode>/kimix-qjs.lib (libkimix-qjs.a)
target("kimix-qjs")
    set_kind("static")
    -- Project-wide flags (C++ standard, RTTI/exceptions off, SIMD, LTO via
    -- scripts/xmake_func.lua).  Also applied by _config_project below; rules
    -- are kept in a name-keyed set so this is not applied twice.
    add_rules("kimix_basic_settings")
    add_files("*.cpp")
    -- The worker entry point defines main() and belongs to the separate
    -- kimix_qjs_worker executable below, never to this static library.
    remove_files("qjs_worker_main.cpp")
    add_headerfiles("*.h")
    -- `src/` on the public include path so module sources and consumers spell
    -- headers as <qjs/qjs_sandbox.h>; `.` public as well for the flat spelling.
    add_includedirs("..", { public = true })
    add_includedirs(".", { public = true })
    -- Linked into the shared kimix_api image eventually, so the archive has to
    -- be position independent on POSIX toolchains.
    if is_plat("linux") then
        add_cxflags("-fPIC", { public = true })
    end
    add_deps("kimix-core", "quickjs-ng")
    -- Static linkage of this library's own symbols: KIMIX_QJS_API expands to
    -- nothing (src/qjs/qjs_api.h).
    add_defines("KIMIX_QJS_STATIC", { public = true })
    on_load(function(target)
        if target:is_plat("windows") then
            target:add("defines", "NOMINMAX", "_CRT_SECURE_NO_WARNINGS", { public = true })
        end
    end)
    _config_project({ batch_size = 8, project_kind = "static" })
target_end()

-- Standalone PTC worker executable (P4): the ONLY process allowed to run
-- untrusted QuickJS code.  It links ONLY kimix-core + kimix-qjs (and their
-- transitive inputs, including the vendored quickjs-ng core): no kimix-llm, no
-- SQLite, no mbedTLS, no reproc and no tool implementations.  The worker never
-- spawns child processes; the parent talks to it through the framed protocol
-- of qjs_protocol.h over stdin/stdout.  Lands next to every other binary in
-- bin/<mode>/ through the project-wide set_targetdir(kimix_bin_dir).
target("kimix_qjs_worker")
    set_kind("binary")
    add_files("qjs_worker_main.cpp")
    add_deps("kimix-core", "kimix-qjs")
    _config_project({})
target_end()
