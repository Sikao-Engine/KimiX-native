set_xmakever("3.0.6")
add_rules("mode.release", "mode.debug", "mode.releasedbg")
set_policy("build.ccache", not is_plat("windows"))
set_policy("check.auto_ignore_flags", false)

-- ============================================================================
-- Pre-defined options
-- ============================================================================

-- enable unity(jumbo) build, enable this option will optimize compile speed
option("kimix_enable_unity_build", {
    default = true
})
-- enable Pre-Compiled header
option("kimix_enable_pch", {
    default = true
})
-- enable SSE and SSE2 SIMD
option("kimix_enable_simd", {
    default = true
})
-- C++ standard version (e.g., cxx17, cxx20, cxx23)
option("kimix_cxx_standard", {
    default = 'cxx20'
})
-- C standard version (e.g., c11, clatest)
option("kimix_c_standard", {
    default = 'clatest'
})
-- enable C++ Run-Time Type Information (RTTI)
-- Default false: every kimix target is compiled with RTTI disabled, so
-- `dynamic_cast` and `typeid` (and therefore "read the type id out of the
-- vtable pointer" tricks) are forbidden in kimix code.  Use `static_cast`
-- plus an explicit tag (a virtual tag getter / enum member) instead.
option("kimix_rtti", {
    default = false
})
-- custom binary output directory
option("kimix_bin_dir", {
    default = "bin"
})
-- custom toolchain path or name
option("kimix_toolchain", {
    default = false
})
-- Windows runtime library (MT/MD/MTd/MDd)
option("kimix_win_runtime", {
    default = false
})
-- additional optimization flags
option("kimix_optimize", {
    default = false
})
-- enable Link Time Optimization (LTO) for smaller binary size
option("kimix_use_lto", {
    default = false
})
-- enable C++ exceptions
-- Default false: the whole project is built WITHOUT C++ exceptions.  No
-- `throw` / `try` / `catch` is allowed in kimix code; failures travel through
-- return values (bool + error message / error codes).  The only exceptions are
-- the pybind11 binding translation units, which pybind11 (third-party,
-- src/ext/pybind11) itself requires -- see kimix_exceptions_targets below.
option("kimix_enable_exception", {
    default = false
})
-- Targets that keep C++ exceptions enabled even though the project disables
-- them (comma separated).  pybind11 cannot be compiled without exceptions: its
-- PYBIND11_MODULE macro, pybind11_fail() and every PYBIND11_RUNTIME_EXCEPTION()
-- are implemented with try/catch/throw, and src/ext/pybind11 is third-party
-- code this project never modifies.  runtime_py is the pybind11 extension
-- module and test_pybind11 is the unit test for that binding layer.
option("kimix_exceptions_targets", {
    default = "runtime_py,test_pybind11"
})
-- enable tests module
option("kimix_enable_tests", {
    default = true
})
-- include the SLOW test suites in `xmake test`.  Default off: a handful of suites
-- are real-process / large-corpus e2e runs that take >= 10 s each on the release
-- build (measured; the table lives in tests/xmake.lua next to test_proj), i.e.
-- more than half of the whole suite's wall time, while the fast 180+ suites finish
-- in ~160 s together.  The targets are STILL BUILT and `xmake run <target>` never
-- needs this switch; it only decides whether `xmake test` executes them.
option("kimix_slow_tests", {
    default = false,
    description = "run the slow test suites as part of xmake test"
})
-- enable the kimix-llm library: the LLM providers (src/llm), the agent turn
-- loop (src/agent), the built-in tools (src/builtin_tools) and the MCP client
-- (src/mcp) as one static library.  Everything that links it is skipped with
-- it: kimix-cli, kimix_cli, runtime_py and the unit tests on top of them
-- (see the kimix_feature_gate rule in scripts/xmake_func.lua).
option("kimix_enable_llm", {
    default = true
})
-- enable the native CLI: the kimix-cli static library and the kimix_cli
-- executable.  It links kimix-llm, so kimix_enable_llm has to be on as well;
-- the after_check below only reports that, the gate does the skipping.
option("kimix_enable_cli")
    set_default(true)
    set_description("build kimix-cli / kimix_cli (requires kimix_enable_llm)")
    add_deps("kimix_enable_llm")
    after_check(function(option)
        if option:enabled() and not option:dep("kimix_enable_llm"):enabled() then
            print("note: kimix_enable_cli is ignored while kimix_enable_llm is off"
                .. " (skipping kimix-cli, kimix_cli)")
        end
    end)
option_end()
-- enable the Python extension module runtime_py (the src/runtime kernels plus
-- the pybind11 binding layer in src/runtime/py).  It links kimix-llm, because
-- part of the kernels is compiled into that library and re-exported from the
-- module, so kimix_enable_llm has to be on as well.
option("kimix_enable_runtime")
    set_default(true)
    set_description("build the runtime_py python module (requires kimix_enable_llm)")
    add_deps("kimix_enable_llm")
    after_check(function(option)
        if option:enabled() and not option:dep("kimix_enable_llm"):enabled() then
            print("note: kimix_enable_runtime is ignored while kimix_enable_llm is off"
                .. " (skipping runtime_py)")
        end
    end)
option_end()

-- CPython installation runtime_py is built against.  The module is a pybind11
-- extension: it compiles against ONE interpreter's headers and links that
-- interpreter's import library, so WHICH installation is used is a property of
-- the host, not of the project -- it is a configuration value here and never a
-- literal path inside a build file.  Two ways to set it:
--
--   per invocation            xmake f --kimix_python=C:/Python315/python.exe
--   once per machine          the gitignored local options.lua (kimix_options
--                             table, applied by the local-options block below):
--                                 kimix_options = {
--                                     kimix_python = "C:/Python315",
--                                 }
--
-- An install directory / prefix is accepted (Windows reads `<dir>/python.exe`,
-- a Unix prefix `<dir>/bin/python3[.*]`), a bare program name ("python3.15")
-- works too.  Empty -- the default -- means the HOST'S DEFAULT interpreter:
-- `python` on Windows, `python3` then `python` elsewhere, resolved through PATH
-- first and then through the standard prefixes (/usr/bin, /usr/local/bin), so a
-- bare environment still resolves.  Precedence: an explicit `--kimix_python` on
-- the command line beats the options.lua entry, and xmake keeps that value until
-- the next clean configure (`xmake f -c`), which re-applies options.lua.
-- Whatever is selected is published to the target through the kimix_python_probe
-- rule (scripts/xmake_func.lua SECTION 5), which derives the include directory,
-- the library directory and the library name (python315 / python3.15) from that
-- interpreter's sysconfig, so switching Python 3.14 -> 3.15 is a configuration
-- change, not a source change.
option("kimix_python")
    set_default("")
    set_showmenu(true)
    set_description("CPython used to build runtime_py (install dir/prefix, interpreter path, or name; empty = host default)")
option_end()

-- enable the C-FFI library: kimix_api (src/api), a shared library that exposes
-- a plain C ABI (mimalloc allocation, the yyjson JSON surface with the mimalloc
-- allocator baked in, the kimix::vector<std::byte> placeholder, and
-- kimix::repair) for foreign-language callers.  Only kimix-core is needed, so
-- this switch is independent of kimix_enable_llm / _cli / _runtime.
-- Turning it off skips the whole src/api/xmake.lua file: the target, its
-- headers and the test on top of it disappear from the configuration.
option("kimix_enable_api")
    set_default(true)
    set_showmenu(true)
    set_description("build the kimix_api C FFI shared library (src/api)")
option_end()

-- External third-party leg: build kimix-native against an external third-party
-- tree instead of the vendored src/ext libraries. scripts/xmake_luisa.lua
-- hardcodes the sibling checkout at thirdparty/LuisaCompute and declares the
-- minimal subgraph lc-core needs (EASTL with its mimalloc, spdlog, BTree,
-- lc-yyjson, lc-check-winsdk, src/core/xmake.lua), so kimix-core has exactly ONE
-- third-party dep: lc-core.
--
-- OFF by default and off has ZERO effect: the vendored mimalloc / kimix-xxhash /
-- kimix-yyjson / kimix-marl / kimix-pdqsort targets are declared as before.
-- That one tree is an OPT-IN submodule -- `update = none` + `shallow = true` in
-- the superproject .gitmodules -- so it may be absent; an external configure
-- without it fails closed in kimix_luisa_include().
option("kimix_external_thirdparty")
    set_default(false)
    set_showmenu(true)
    set_description("use the external third-party tree at thirdparty/LuisaCompute (the bridge's hardcoded checkout, an opt-in submodule) instead of the vendored src/ext libraries")
option_end()

-- SECOND, SEPARATE switch on top of that leg: the LuisaCompute EMBEDDING closure.
-- The external leg itself is deliberately minimal -- lc-core (with EASTL + its
-- mimalloc, spdlog, BTree, lc-yyjson, lc-check-winsdk) and nothing else, which is
-- the graph the dual-configuration gate asserts
-- (scripts/native_dual_config_gate.py: kimix-core has exactly ONE third-party dep
-- and no LC backend / example / test target exists).  Building LC's embedding
-- example needs far more than that -- src/runtime, src/dsl, src/tile, the DX/VK
-- backend aggregate with LMDB / volk / glslang / SPIRV-Tools, and
-- src/embedding's own six targets -- so it lives behind this second option
-- instead of leaking into every external configuration.
--
-- OFF by default, and off means the external leg is EXACTLY the minimal graph:
-- scripts/xmake_luisa.lua declares no embedding rule, target or include, probes
-- none of the embedding's inputs, and src/xmake.lua's
-- kimix_luisa_include_embedding() returns before touching the filesystem.  (The
-- embedding-only lc_* options are still DECLARED -- xmake registers options while
-- it parses the description, so they cannot be declared late; a declaration is
-- not a probe, and the closure is the only reader.)
-- ON has an effect ONLY together with kimix_external_thirdparty=true: there is no
-- external tree to embed from otherwise, so a standalone build ignores it (the
-- after_check below says so) and nothing is probed either way.
-- The GPU BACKENDS of that closure, declared here rather than next to the rest of
-- the lc_* defaults in scripts/xmake_luisa.lua: xmake checks command-line options
-- BEFORE a bridge file included from this script is parsed, so an
-- `xmake f --lc_cuda_backend=y` against an option the bridge alone declares is
-- rejected with "Invalid option".  Declared in the root script they are ordinary
-- options -- settable per invocation, from the gitignored local options.lua
-- (`kimix_options`), or from the environment variables xmake exports for options.
-- They are read by LuisaCompute's own backend files (has_config), which is why the
-- names keep the lc_ prefix; all three are inert unless kimix_luisa_embedding is on.
--
-- vk is the engine's default backend and always part of the closure on the
-- platforms this tree builds for; dx is the Windows-only plugin; cuda is the one
-- backend that needs a toolchain (nvcc + the CUDA SDK) and LuisaCompute's optix
-- headers, so it stays OFF unless asked for.
option("lc_vk_backend")
    set_default(true)
    set_showmenu(true)
    set_description("kimix_luisa_embedding only: build LuisaCompute's Vulkan backend (luisa-backend-vk)")
option_end()
option("lc_dx_backend")
    set_default(is_plat("windows"))
    set_showmenu(true)
    set_description("kimix_luisa_embedding only: build LuisaCompute's DirectX backend (luisa-backend-dx, Windows only)")
option_end()
option("lc_cuda_backend")
    set_default(false)
    set_showmenu(true)
    set_description("kimix_luisa_embedding only: also build the CUDA backend closure (luisa-backend-cuda + luisa_nvrtc + reproc + optix headers), so the engine can run on 'cuda'")
    after_check(function(option)
        if option:enabled() and not has_config("kimix_luisa_embedding") then
            print("note: lc_cuda_backend is ignored while kimix_luisa_embedding is off"
                .. " (no embedding closure is included)")
        end
    end)
option_end()

option("kimix_luisa_embedding")
    set_default(false)
    set_showmenu(true)
    set_description("kimix_external_thirdparty only: also build the LuisaCompute embedding closure (runtime/DSL/tile/DX+VK+CUDA backends) plus kimix-native's own src/embedding targets")
    after_check(function(option)
        if option:enabled() and not has_config("kimix_external_thirdparty") then
            print("note: kimix_luisa_embedding is ignored while kimix_external_thirdparty is off"
                .. " (no LuisaCompute embedding closure is included)")
        end
    end)
option_end()

-- Optional walk instrumentation for kimix-graph-db (optimize_plan.md §3.2).
-- Adds the public define KIMIX_GRAPH_DB_WALK_COUNTERS to kimix-graph-db (and, by
-- propagation, to everything that depends on it), which compiles a thread_local
-- WalkCounters record into the EDGE-filtered walk: vertex_locks, edge_locks,
-- edge_tests, links_snapshotted, visited_checks, edge_shards. The benchmark
-- tests/unit/graph_db/test_graph_db_bench_edges.cpp prints them as [ctr] rows.
-- OFF by default, and off means COMPILED OUT: no counter, no thread_local
-- access, no hot-path cost — a timing row of a default build is the record, and
-- an instrumented build is for attribution only. Diagnostic, never a behaviour
-- switch: nothing in the walk changes its result, its locks or its order.
option("graph_db_walk_counters")
    set_default(false)
    set_showmenu(true)
    set_description("compile the edge-filtered walk's [ctr] counters into kimix-graph-db")
option_end()

-- Lua memory arena (src/ext/lua/larena.c, KIMIX_LUA_ARENA).
-- ON by default. It is an extra entry point (luaL_newstate_arena), not a
-- behaviour change: luaL_newstate keeps using luaL_alloc -> mimalloc, so every
-- existing embedder (src/script, src/api, tests) is untouched. Off means the
-- vendored sources build completely unchanged, because every edit in
-- src/ext/lua is #if-guarded -- that is the compatibility gate (build the test
-- matrix both ways, run test_lua both ways).
-- See docs/lua_memory_arena.md and src/ext/lua.kimix.patch.
option("lua_arena")
    set_default(true)
    set_showmenu(true)
    set_description("compile the Lua memory arena (KIMIX_LUA_ARENA) into the lua target")
option_end()
-- MI_TRACK_ASAN: make the vendored mimalloc report its blocks to ASan so an
-- `--policies=build.sanitizer.address` build can see the project's REAL heap.
-- mimalloc is MI_WIN_NOREDIRECT and this project patches only its own
-- operator new, so without this define the ASan leg sees CRT/stack/global
-- memory only -- i.e. almost nothing of the new host-function path.  The define
-- is a documented switch in src/ext/mimalloc/include/mimalloc/types.h:58; this
-- option is what turns it on WITHOUT editing the vendored source.  Keep it OFF
-- by default: it only makes sense together with an ASan build and it costs
-- per-allocation tracking.
-- Consumed on the `mimalloc` target in src/ext/xmake.lua (private define).
option("kimix_mi_track_asan")
    set_default(false)
    set_showmenu(true)
    set_description("compile the vendored mimalloc with MI_TRACK_ASAN=1 (ASan builds only)")
option_end()
-- KIMIX_MEMORY_STRICT: compile the per-allocation leak tracker of kimix-core
-- (src/core/memory.cpp) into debug builds.  OFF by default and off means
-- COMPILED OUT: without the option kimix::allocate/deallocate are thin same-call
-- forwards to mimalloc and cost one predictable call.  ON wraps every
-- allocation in a std::mutex + hash-map insert/erase and reports the blocks still
-- live at process exit -- diagnostic, never a behaviour switch (no allocation
-- changes its size, alignment, address source or failure mode).
-- Ignored when NDEBUG is defined (release / releasedbg), where memory.cpp emits
-- a #pragma message instead of compiling the tracker.
-- Consumed as a PUBLIC define on the `kimix-core` target (src/xmake.lua), so
-- every dependent -- kimix_api, kimix-llm, runtime_py and the test binaries --
-- compiles against the same declaration shape.
-- See .agents/skills/test/SKILL.md ("Allocation Tracking") and
-- .agents/skills/debug/SKILL.md (leak hunting).
option("kimix_memory_strict")
    set_default(false)
    set_showmenu(true)
    set_description("track every kimix::allocate/deallocate in debug builds (leak report at exit)")
option_end()
-- disable Windows message box (redirect asserts/errors to stderr instead)
option("kimix_disable_win_message_box", {
    default = true
})


-- ============================================================================
-- Local user options (options.lua, gitignored)
-- ============================================================================
-- Optional user config file; each entry is applied to the config via
-- set_config(). Same pattern as C:/dev/LuisaCompute/xmake.lua
-- (lc_options + set_config loop).
--
-- Keep the values FLAT (key = string): xmake's set_config() keys are a single
-- value per config name and a second write for the same name inside one load is
-- ignored, so a nested per-platform table cannot be resolved reliably here
-- (verified: the first write of kimix_python in a load pass is the one that
-- sticks).  A per-machine value that differs per platform therefore belongs on
-- the command line of that leg (`xmake f --kimix_python=...`) or is unnecessary
-- because each host's DEFAULT interpreter is the right one -- kimix_python is
-- only an override.
if os.exists("options.lua") then
    includes("options.lua")
end
if kimix_options then
    for k, v in pairs(kimix_options) do
        set_config(k, v)
    end
end

-- ============================================================================
-- PCH helper
-- ============================================================================

function kimix_set_pcxxheader(...)
    if get_config('kimix_enable_pch') then
        set_pcxxheader(...)
    end
end

-- ============================================================================
-- Target feature gates
-- ============================================================================
--
-- kimix_enable_llm / kimix_enable_cli / kimix_enable_runtime decide which
-- targets a build contains, and a target that links a skipped target is
-- skipped too.  The gate itself (the maps, kimix_feature_enabled(),
-- kimix_target_gate() and the kimix_feature_gate rule that applies them) lives
-- in scripts/xmake_func.lua, because that is the scope every kimix target
-- shares through _config_project().
--
-- kimix_enable_api uses the other mechanism: it is a file-level skip, so
-- src/api/xmake.lua is not even included when the option is off (see src/
-- xmake.lua).  Nothing links kimix_api except its own test, which is skipped
-- with the same condition.
--

-- ============================================================================
-- Internal options
-- ============================================================================

-- internal: xmake scripts directory path
option("kimix_scripts_path")
set_showmenu(false)
set_default(false)
after_check(function(option)
    option:set_value(path.join(os.scriptdir(), 'scripts'))
end)
option_end()

-- ============================================================================
-- Include build functions
-- ============================================================================

includes("scripts/xmake_func.lua")
-- External third-party bridge (option kimix_external_thirdparty): only declares
-- functions here; the include of the external tree happens inside the
-- _kimix_check_env pass below, so the external targets inherit the project
-- targetdir and are declared before kimix-core names lc-core.  Loading this file
-- touches no filesystem path at all; every probe lives inside the functions and
-- runs only once the option that needs it is on (kimix_luisa_embedding for the
-- embedding closure).
includes("scripts/xmake_luisa.lua")
-- ============================================================================
-- Build targets
-- ============================================================================

if has_config('_kimix_check_env') then
    local kimix_bin_dir = get_config("_kimix_bin_dir")
    if kimix_bin_dir then
        set_targetdir(kimix_bin_dir)
    end
    -- External third-party leg, after the targetdir and before src/: kimix-core
    -- add_deps("lc-core") must find lc-core already declared, and luisa-core.dll
    -- lands in the same bin/<mode> as everything else.  A no-op while the option
    -- is off (default).  It declares the MINIMAL lc-core subgraph only; the
    -- embedding closure inside it is gated by kimix_luisa_embedding (off by
    -- default) and src/xmake.lua's kimix_luisa_include_embedding() call is gated
    -- the same way.
    kimix_luisa_include()
    includes("src")
    -- Include test targets
    includes("tests/xmake.lua")
end
