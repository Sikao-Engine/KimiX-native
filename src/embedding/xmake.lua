-- bge-m3 embedding engine and its front-ends.
--
-- WHERE THIS COMES FROM.  The engine (embed/, the bge-m3 XLM-R encoder + the
-- dense/sparse/ColBERT heads), the C-ABI front-end (api/, target
-- example_embed_retrieval_lib, C ABI 1.2) and the four host-facing binaries were
-- LuisaCompute's examples/embedding.  When the examples moved out of
-- LuisaCompute into the LuisaComputeGallery repository this tree came along, and
-- it now lives HERE: kimix-native owns the embedding TARGET, so the C# facade
-- (semevia-next src/core/EmbedRetrieval.cs) builds instead of borrowing it from
-- a third-party examples directory.  The sources are the gallery's, unchanged
-- except for the two include lines that reach the vendored headless.h
-- (common/headless.h) and this build script, which replaces the gallery's
-- generated one (LuisaComputeGallery/scripts/gen_build.py).
--
-- WHERE THIS FILE RUNS.  It is included by kimix_luisa_include_embedding() in
-- scripts/xmake_luisa.lua, i.e. only when BOTH kimix_external_thirdparty and
-- kimix_luisa_embedding are on, and only AFTER the lc-* targets this file
-- depends on have been declared (src/runtime, src/dsl, src/vstl, src/tile,
-- lc-yyjson and the backend closure).  The LuisaCompute checkout is the one the
-- bridge hardcodes; KIMIX_LUISA_ROOT is published there for the include dirs
-- below, so nothing here re-derives that path.
--
-- EVERY TARGET IS A DEFAULT TARGET, IN EVERY MODE.  Six targets, no
-- set_default(false), no is_mode() condition: a plain `xmake build` of an
-- embedding configuration compiles all six, and `-m debug` builds exactly the
-- same set as `-m release`.  Nothing here is release-only -- the engine's debug
-- build differs in symbols/optimisation only, which is what mode.debug and
-- mode.release already express.  (The build.py leg still names its target on the
-- command line: `xmake build kimix_api example_embed_retrieval_lib`.)
--
-- Target graph (identical to the one the examples had in LuisaCompute):
--
--   lc-example-embedding          static engine: embed/*.cpp + embed/kernels/*.cpp
--   example_embed_pack_model      host-only weight packer (ONNX/.pt -> model.bgm)
--   example_embed_retrieval_lib   SHARED C ABI (eer_*) -- what C# loads
--   example_embed_retrieval       REPL / newline-delimited JSON-RPC server
--   example_embed_dump_golden     activation-dump / layer-parity dev tool
--   example_embed_text            sentence-encoding demo (M6)
--
-- Every backend is a RUNTIME plugin here: lc-backends-dummy is taken with
-- links = false, so the binaries link no backend and load luisa-backend-{dx,vk,
-- cuda}.dll from their own directory (bin/<mode>) at run time.

local embedding_dir = path.unix(os.scriptdir())
local src_dir = path.unix(path.join(os.projectdir(), "src"))

-- The LuisaCompute checkout, published by kimix_luisa_include().  Fail closed
-- rather than invent a path: a relative guess would silently pick up a different
-- LuisaCompute than the one the lc-* targets were compiled against.
local lc_root = KIMIX_LUISA_ROOT
if type(lc_root) ~= "string" or lc_root == "" then
    raise("src/embedding/xmake.lua needs KIMIX_LUISA_ROOT from scripts/xmake_luisa.lua: "
        .. "it is included by kimix_luisa_include_embedding() only")
end

-- "embedding/embed/session.h" spells the repository's src/ root as its include
-- root (the gallery convention, kept so the sources stay byte-comparable with
-- LuisaComputeGallery's copy).  PUBLIC on every target, so the C-ABI header's
-- own consumers see the same root.
local embedding_include_root = src_dir

-- ---------------------------------------------------------------------------
-- 1. The engine: bge-m3 session, executor, tokenizer, chunker, retrieval
--    service/index/disk cache and the DSL kernels.  Static archive: the C-ABI
--    shared library and the three binaries all link it.
-- ---------------------------------------------------------------------------
target("lc-example-embedding")
    _config_project({project_kind = "static"})
    -- Backends are runtime plugins; build them, never link them.
    add_deps("lc-backends-dummy", {inherit = false, links = false})
    add_files("embed/*.cpp", "embed/kernels/*.cpp")
    add_headerfiles("embed/*.h", "embed/kernels/*.h")
    add_includedirs(embedding_include_root, {public = true})
    add_deps("lc-runtime", "lc-dsl", "lc-vstl", "lc-yyjson")
    -- lc-yyjson publishes LuisaCompute's bundled yyjson include dir, which is
    -- what embed/*.cpp includes as <yyjson.h>.  The explicit dir keeps the
    -- archive self-contained if that ever stops being public.
    add_includedirs(path.join(lc_root, "src/ext/yyjson/src"), {public = true})
target_end()

-- ---------------------------------------------------------------------------
-- 2. Offline weight packer: bge-m3 ONNX + the two .pt heads -> model.bgm.
--    Host-only by design -- no lc library, no GPU, no device: it is the tool
--    that PRODUCES the file every other target consumes, so it must build and
--    run on a machine with no GPU at all.
-- ---------------------------------------------------------------------------
target("example_embed_pack_model")
    _config_project({project_kind = "binary"})
    add_files("tools/pack_model.cpp")
    add_includedirs(embedding_include_root, {public = true})
target_end()

-- ---------------------------------------------------------------------------
-- 3. The C-ABI shared library the C# side loads (example_embed_retrieval_lib,
--    C ABI 1.2: semevia-next src/core/Native.Retrieval.cs).
--    kind = shared + the EXAMPLE_EMBED_RETRIEVAL_LIB_BUILD define, which is what
--    api/example_embed_retrieval_lib.h uses to switch between its
--    dllimport/dllexport and static-call forms.
-- ---------------------------------------------------------------------------
target("example_embed_retrieval_lib")
    _config_project({project_kind = "shared"})
    add_files("api/*.cpp")
    add_headerfiles("api/*.h")
    add_defines("EXAMPLE_EMBED_RETRIEVAL_LIB_BUILD")
    add_includedirs(path.join(embedding_dir, "api"), {public = true})
    add_includedirs(embedding_include_root, {public = true})
    add_deps("lc-example-embedding", "lc-runtime", "lc-dsl", "lc-vstl")
target_end()

-- ---------------------------------------------------------------------------
-- 4. Interactive retrieval REPL / newline-delimited JSON-RPC server.
--    ws2_32 carries the TCP listener on Windows only.
-- ---------------------------------------------------------------------------
target("example_embed_retrieval")
    _config_project({project_kind = "binary"})
    add_files("example_embed_retrieval.cpp")
    add_includedirs(embedding_dir, {public = true})
    add_includedirs(embedding_include_root, {public = true})
    add_deps("lc-example-embedding")
    if is_plat("windows") then
        add_syslinks("ws2_32")
    end
target_end()

-- ---------------------------------------------------------------------------
-- 5. Activation-dump / layer-parity dev tool ("which of the 24 layers diverged").
-- ---------------------------------------------------------------------------
target("example_embed_dump_golden")
    _config_project({project_kind = "binary"})
    add_files("tools/dump_golden.cpp")
    add_includedirs(embedding_dir, {public = true})
    add_includedirs(embedding_include_root, {public = true})
    add_deps("lc-example-embedding")
target_end()

-- ---------------------------------------------------------------------------
-- 6. The M6 demo: encode sentences from the command line.
-- ---------------------------------------------------------------------------
target("example_embed_text")
    _config_project({project_kind = "binary"})
    add_files("example_embed_text.cpp")
    add_includedirs(embedding_dir, {public = true})
    add_includedirs(embedding_include_root, {public = true})
    add_deps("lc-example-embedding")
target_end()
