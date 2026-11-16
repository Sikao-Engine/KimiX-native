-- Minimal LuisaCompute bridge for kimix-native.
-- The external tree is the sibling checkout at thirdparty/LuisaCompute.

local lc_root = path.normalize(path.join(os.scriptdir(), "../../LuisaCompute"))
local lc_ext = path.join(lc_root, "src/ext")

local function lc_file(relative)
    return path.join(lc_root, relative)
end

local lc_options = {
    -- Where this checkout keeps its own Lua modules (scripts/cuda_sdkdir.lua,
    -- scripts/find_sdk.lua) and its third-party trees: LuisaCompute's backend
    -- files read them through get_config(), and a nil there is a hard error, not
    -- a default.  Declared here so a configuration that pulls in the CUDA
    -- backend (which imports cuda_sdkdir by that config) can find them.
    {"lc_scripts_path", path.join(lc_root, "scripts")},
    {"lc_ext_path", path.join(lc_root, "src/ext")},
    {"lc_enable_mimalloc", true},
    {"lc_enable_custom_malloc", false},
    {"lc_external_marl", false},
    {"lc_use_system_stl", false},
    {"lc_disable_win_message_box", true},
    {"lc_check_unity_build", false},
    {"lc_spdlog_use_xrepo", false},
    {"lc_enable_dsl", true},
    {"lc_yyjson_use_xrepo", false},
    {"lc_lmdb_use_xrepo", false},
    {"lc_enable_xir", true},
    {"lc_safe_mode", false},
    {"lc_tile_tirx_bridge", false},
    -- lc_vk_backend / lc_dx_backend / lc_cuda_backend are NOT declared here: they are
    -- options of the root xmake.lua so the command line can set them (see the comment
    -- there).  This table only carries the defaults nobody has to touch.
    {"lc_enable_tests", false},
    {"lc_metal_backend", false},
    {"lc_fallback_backend", false},
    {"lc_dx_cuda_interop", false},
    {"lc_vk_cuda_interop", false},
    {"lc_enable_win_pix", false},
    {"lc_enable_dxagsdk", false},
    {"lc_vk_backend_use_xir_spirv", false},
    {"lc_vk_backend_use_ast_llvm_spirv", false},
    {"lc_vk_backend_enable_dxc_compatibility", true},
    {"lc_vk_bindless_heap_capacity", 262144},
    {"lc_vk_min_api_version", "auto"},
    {"lc_sdk_dir", false},
}

for _, entry in ipairs(lc_options) do
    option(entry[1])
        set_default(entry[2])
        set_showmenu(false)
    option_end()
end

local function lc_apply_option_defaults()
    -- NOTE: these are DEFAULTS only. xmake resolves an option's value from its own
    -- declaration (`option(...) set_default(...)`, in this file or in the root
    -- xmake.lua) and ignores set_config() for option-backed names in this scope --
    -- so an option the command line must be able to set is declared in the ROOT
    -- script (lc_vk_backend / lc_dx_backend / lc_cuda_backend are).
    for _, entry in ipairs(lc_options) do
        if get_config(entry[1]) == nil then
            set_config(entry[1], entry[2])
        end
    end
end

function lc_set_pcxxheader(...)
    if get_config("kimix_enable_pch") then
        set_pcxxheader(...)
    end
end

function kimix_luisa_embedding_enabled()
    return has_config("kimix_external_thirdparty") and has_config("kimix_luisa_embedding")
end

-- The embedding closure compiles LuisaCompute's runtime/DSL/backend sources with
-- THIS tree's toolchain: nothing here pins one.  (One trap worth knowing, because it
-- costs an afternoon: LuisaCompute's ContextImpl scans the runtime directory for
-- `luisa-backend-*` modules, and `std::filesystem::is_regular_file` on a BROKEN
-- SYMLINK in that directory throws -- with exceptions compiled out (_HAS_EXCEPTIONS=0,
-- which is what both this tree's and LuisaCompute's rules set) the throw is
-- `abort()`, i.e. 0xC0000409 FAST_FAIL_INVALID_ARG inside ucrtbase with NO
-- LuisaCompute-level message, before any backend is loaded.  A `lua -> bin/release/...`
-- leftover in bin/<mode> did exactly that here.  Keep bin/<mode> free of dangling
-- links.)

local function lc_include_embedding_closure()

    rule("lc_install_sdk")
        before_build(function(target)
            import("find_sdk", {rootdir = lc_file("scripts")})
            find_sdk.on_install_sdk(target, "lc_install_sdk")
        end)
    rule_end()

    -- `add_rules("lc_llvm")` is applied by LuisaCompute's CUDA backend
    -- (src/backends/cuda/xmake.lua).  Its real body lives in LuisaCompute's own
    -- scripts/xmake_func.lua, which this bridge deliberately does NOT include:
    -- it redefines _config_project / lc_set_pcxxheader and would silently replace
    -- the kimix settings every target here is compiled with.  The LLVM codegen is
    -- not part of the embedding closure, so this stands in as a NO-OP for the
    -- supported configuration (lc_llvm_path unset) and fails closed otherwise --
    -- a configured lc_llvm_path means "compile the XIR->LLVM path", which this
    -- rule does not implement, and quietly producing a PTX-only backend would be
    -- a wrong binary instead of an error.
    rule("lc_llvm")
        on_load(function(target)
            local path_value = get_config("lc_llvm_path")
            if type(path_value) == "string" and #path_value > 0 then
                raise("lc_llvm_path is set but the embedding closure does not implement "
                    .. "LuisaCompute's lc_llvm rule; configure the CUDA backend without "
                    .. "lc_llvm_path (PTX-only) or build it from the LuisaCompute tree")
            end
        end)
    rule_end()

    includes(lc_file("src/ext/liblmdb/xmake.lua"))
    includes(lc_file("src/ext/volk/xmake.lua"))

    if has_config("lc_vk_backend") then
        includes(lc_file("src/ext/glslang/xmake.lua"))
        target("lc-glslang")
            add_defines("ENABLE_HLSL", {public = true})
            add_files(lc_file("src/ext/glslang/glslang/HLSL/*.cpp"))
        target_end()

        target("spirv-headers")
            set_kind("headeronly")
            add_includedirs(lc_file("src/ext/spirv-headers/include"),
                lc_file("src/ext/spirv-headers/include/spirv/unified1"), {public = true})
        target_end()
        includes(lc_file("src/ext/SPIRV-Tools/xmake.lua"))
        target("spirv-tools")
            remove_files(lc_file("src/ext/SPIRV-Tools/source/mimalloc.cpp"))
        target_end()
    end

    includes(lc_file("src/vstl/xmake.lua"))
    includes(lc_file("src/runtime/xmake.lua"))
    includes(lc_file("src/dsl/xmake.lua"))
    includes(lc_file("src/tile/xmake.lua"))
    includes(lc_file("src/backends/common/xmake.lua"))

    -- The CUDA backend's own prerequisites (src/backends/cuda/xmake.lua):
    -- * reproc -- cuda_compiler.cpp spawns the PTX compiler through it (the same
    --   vendored library kimix-native carries for its standalone leg; here it is
    --   LuisaCompute's copy, because the backend names the target directly).
    -- * LuisaCompute's optix headers -- the backend asserts them at configure
    --   time (`git submodule update --init src/ext/optix`).
    -- Both are pulled in ONLY when the backend is on: a vk-only closure probes
    -- neither.
    if has_config("lc_cuda_backend") then
        includes(lc_file("src/ext/reproc/xmake.lua"))
    end

    target("lc_backend_sdk")
        set_kind("phony")
        local libnames = {}
        if os.host() == "windows" and (has_config("lc_dx_backend") or has_config("lc_vk_backend")) then
            table.insert(libnames, "dx_sdk")
        end
        if os.host() == "linux" and os.arch() == "x86_64" and has_config("lc_vk_backend") then
            table.insert(libnames, "vk_sdk")
        end
        if #libnames > 0 then
            add_rules("lc_install_sdk", {libnames = libnames})
        end
    target_end()

    if has_config("lc_dx_backend") then
        includes(lc_file("src/backends/dx/xmake.lua"))
    end
    if has_config("lc_cuda_backend") then
        includes(lc_file("src/backends/cuda/xmake.lua"))
    end
    if has_config("lc_vk_backend") then
        includes(lc_file("src/backends/vk/xmake.lua"))
    end
    includes(lc_file("src/backends/validation/xmake.lua"))

    rule("lc-backend-deps")
        on_load(function(target)
            target:add("deps", "lc-validation-layer", {inherit = false, links = false})
            target:add("deps", "lc_backend_sdk")
            if has_config("lc_dx_backend") then
                target:add("deps", "lc-backend-dx", {inherit = false, links = false})
            end
            if has_config("lc_cuda_backend") then
                target:add("deps", "lc-backend-cuda", {inherit = false, links = false})
                -- luisa_nvrtc(.exe) is the runtime's CUDA JIT helper: the backend
                -- spawns it from its own program directory, so it must be built
                -- beside the backend module, never linked into it.
                target:add("deps", "lc-nvrtc", {inherit = false, links = false})
            end
            if has_config("lc_vk_backend") then
                target:add("deps", "lc-backend-vk", {inherit = false, links = false})
            end
        end)
    rule_end()
    target("lc-backends-dummy")
        set_kind("phony")
        add_rules("lc-backend-deps")
    target_end()

end

function kimix_luisa_include()
    if not has_config("kimix_external_thirdparty") then
        return
    end
    -- Fail closed: the tree above is an OPT-IN submodule (`update = none` +
    -- `shallow = true` in .gitmodules), so it can legitimately be absent -- and
    -- without it every include below points at nothing.
    if not os.isdir(lc_root) then
        raise("kimix_external_thirdparty=true needs the LuisaCompute checkout at " .. lc_root
            .. "; get it with: git submodule update --init --checkout --depth 1 thirdparty/LuisaCompute")
    end
    lc_apply_option_defaults()
    -- Published for the ONE consumer that needs the checkout path as a raw string:
    -- src/embedding/xmake.lua, whose targets include LuisaCompute's bundled
    -- yyjson headers.  Set before the include() below so it is visible to every
    -- file loaded afterwards.
    KIMIX_LUISA_ROOT = lc_root
    print("note: external third-party leg: kimix-thirdparty -> LuisaCompute (" .. lc_root .. ")")

    includes(lc_file("src/ext/EASTL/packages/mimalloc/xmake.lua"))
    lc_eastl_enable_mimalloc = true
    lc_eastl_enable_custom_malloc = false
    includes(lc_file("src/ext/EASTL/xmake.lua"))
    target("eastl")
        add_deps("mimalloc")
    target_end()
    includes(lc_file("src/ext/spdlog/xmake.lua"))

    target("btree")
        set_kind("headeronly")
        add_includedirs(lc_file("src/ext/BTree/include"), {public = true})
    target_end()

    target("lc-yyjson")
        _config_project({project_kind = "static"})
        on_load(function(target)
            target:add("files", lc_file("src/ext/yyjson/src/yyjson.c"))
            target:add("includedirs", lc_file("src/ext/yyjson/src"), {public = true})
            target:add("cxflags", "/utf-8", {tools = "cl"})
        end)
    target_end()

    target("lc-check-winsdk")
        set_kind("phony")
    target_end()

    includes(lc_file("src/core/xmake.lua"))
    target("lc-core")
        add_deps("lc-yyjson")
    target_end()

    if kimix_luisa_embedding_enabled() then
        lc_include_embedding_closure()
    end
end

function kimix_luisa_include_embedding()
    if not kimix_luisa_embedding_enabled() then
        return
    end
    -- The embedding targets are kimix-native's OWN tree (src/embedding, ported
    -- from the LuisaComputeGallery repository), not LuisaCompute's examples:
    -- they are declared here, after the lc-* closure above exists, and they carry
    -- their own include dirs and dependencies.  The LuisaCompute checkout only
    -- contributes libraries and headers now, never targets.
    includes(path.join(os.projectdir(), "src/embedding/xmake.lua"))
end
