// Unit tests for src/runtime/memory/mem_git.cpp and C++ MemoryService git gate + CRUD.

#include "ut/ut.hpp"

#include <runtime/memory/mem_git.h>
#include <runtime/memory/mem_service.h>

#include <cstdlib>
#include <fstream>
#include <system_error>

using namespace boost::ut;
using namespace boost::ut::literals;
using namespace kimix::runtime::memory;

namespace tests_unit_native_test_memory_git {

fs::path make_unique_dir() {
    auto base = fs::temp_directory_path();
    for (int i = 0; i < 1000; ++i) {
        std::string name = std::string("repomem_git_ut_") + std::to_string(static_cast<long long>(std::clock())) + "_" + std::to_string(i) + "_" + std::to_string(::rand());
        auto cand = base / name;
        std::error_code ec;
        if (fs::create_directories(cand, ec)) return cand;
    }
    return base;
}

bool must_git(const fs::path &repo, kimix::vector<KStr> args) {
    return run_git(repo, args).code == 0;
}

bool init_git_repo(const fs::path &repo) {
    if (!must_git(repo, {"init", "-q", "-b", "main"})) return false;
    if (!must_git(repo, {"config", "user.email", "ut@example.com"})) return false;
    if (!must_git(repo, {"config", "user.name", "UT"})) return false;
    if (!must_git(repo, {"config", "core.autocrlf", "false"})) return false;
    {
        std::ofstream f(repo / "mod.py", std::ios::binary);
        f << "def alpha():\n    return 1\n\n";
    }
    if (!must_git(repo, {"add", "."})) return false;
    return must_git(repo, {"commit", "-qm", "c1"});
}

size_t count_dir_entries(const fs::path &p) {
    size_t n = 0;
    for (auto it = fs::directory_iterator(p); it != fs::directory_iterator(); ++it) ++n;
    return n;
}

} // namespace tests_unit_native_test_memory_git
using namespace tests_unit_native_test_memory_git;

int main(int argc, char *argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(argc, const_cast<const char **>(argv));

    "hard_git_only_gate_creates_nothing"_test = [] {
        fs::path plain = make_unique_dir();
        auto pr = probe_git_repo(plain);
        expect(!pr.ok && pr.err.code == "not_a_git_repo");

        {
            MemoryService svc(path_utf8(plain), "", "{}");
            KStr env = svc.call("status", "{}");
            yyjson_doc *d = json_parse(env);
            expect(d != nullptr);
            if (d) {
                const yyjson_val *root = yyjson_doc_get_root(d);
                expect(!obj_bool(root, "ok", true));
                expect(obj_str(obj_get(root, "error"), "code") == "not_a_git_repo");
                yyjson_doc_free(d);
            }
        }
        expect(count_dir_entries(plain) == 0u);

        fs::path bare = make_unique_dir() / "bare.git";
        expect(must_git(bare.parent_path(), {"init", "--bare", path_utf8(bare)}));
        auto br = probe_git_repo(bare);
        expect(!br.ok && br.err.code == "not_a_git_repo");

        std::error_code ec;
        fs::remove_all(plain, ec);
        fs::remove_all(bare.parent_path(), ec);
    };

    "memory_mutations_respect_trust_versions_and_anchor_identity"_test = [] {
        fs::path dir = make_unique_dir();
        expect(init_git_repo(dir));
        {
            MemoryService svc(path_utf8(dir), "", "{}");
            auto check = [&](KStrView method, KStrView params, KStrView code = "") {
                auto result = svc.call(method, params);
                auto *d = json_parse(result);
                expect(d != nullptr);
                if (!d) return;
                auto *root = yyjson_doc_get_root(d);
                expect(obj_bool(root, "ok", false) == code.empty()) << method.data();
                if (!code.empty()) expect(obj_str(obj_get(root, "error"), "code") == code) << code.data();
                yyjson_doc_free(d);
            };
            check("add", R"({"kind":"fact","title":"test","body":{"statement":"a"},"trust_level":"human_verified"})", "permission_denied");
            check("add", R"({"id":"m","kind":"fact","title":"test","body":{"statement":"a"},"anchors":[{"path":"mod.py","kind":"file"}]})");
            check("patch", R"({"id":"m","base_version":5,"changes":{"title":"future"},"merge_non_overlapping":true})", "conflict");
            check("keep", R"({"id":"m","base_version":1,"anchor_id":"absent"})", "not_found");
            check("purge_history", R"({"id":"m"})");
            check("patch", R"({"id":"m","base_version":2,"changes":{"title":"new"}})");
            check("diff", R"({"id":"m","from_version":2,"to_version":3})");
            check("diff", R"({"id":"m","from_version":1,"to_version":3})", "not_found");
        }
        std::error_code ec;
        fs::remove_all(dir, ec);
    };

    "saved_worktree_keeps_deleted_and_unchanged_paths"_test = [] {
        fs::path dir = make_unique_dir();
        expect(init_git_repo(dir));
        {
            MemoryService svc(path_utf8(dir), "", "{}");
            std::ofstream(dir / "extra") << "extra\n";
            auto first = svc.resolve_snapshot("worktree");
            expect(first.ok);
            expect(must_git(dir, {"mv", "mod.py", "renamed.py"}));
            auto moved = svc.resolve_snapshot("worktree");
            expect(moved.ok);
            std::ofstream(dir / "mod.py") << "later\n";
            bool found = false;
            auto original = svc.file_text_at(first.value, "mod.py", found);
            expect(found && original.find("alpha") != KStr::npos);
            svc.file_text_at(moved.value, "mod.py", found);
            expect(!found);
            auto changes = svc.changed_files_at(first.value, moved.value);
            expect(changes.ok && changes.value.size() == 2u);
            if (changes.value.size() == 2u) {
                expect(changes.value[0].path == "mod.py" && changes.value[0].status == "D");
                expect(changes.value[1].path == "renamed.py" && changes.value[1].status == "A");
            }
        }
        std::error_code ec;
        fs::remove_all(dir, ec);
    };

    "reverse_lookup_persists_the_bytes_used_for_the_snapshot_id"_test = [] {
        fs::path dir = make_unique_dir();
        expect(init_git_repo(dir));
        {
            MemoryService svc(path_utf8(dir), "", "{}");
            auto original = single_file_worktree_snapshot(svc.repo, "mod.py");
            // Simulate a concurrent save just as the captured bytes hit SQLite.
            sqlite3_update_hook(svc.db.raw, [](void *ctx, int op, const char *, const char *table, sqlite3_int64) {
                if (op == SQLITE_INSERT && KStrView(table) == "snapshot_files")
                    std::ofstream(*static_cast<fs::path *>(ctx) / "mod.py") << "saved later\n";
            }, &dir);
            auto result = svc.call("reverse_lookup", R"({"path":"mod.py","start_line":1,"end_line":2})");
            sqlite3_update_hook(svc.db.raw, nullptr, nullptr);
            expect(result.find("\"ok\":true") != KStr::npos);
            bool found = false;
            auto text = svc.file_text_at(original, "mod.py", found);
            expect(found && text.find("alpha") != KStr::npos);
        }
        std::error_code ec;
        fs::remove_all(dir, ec);
    };

    "import_links_and_roll_back_on_conflicting_anchor"_test = [] {
        fs::path dir = make_unique_dir();
        expect(init_git_repo(dir));
        {
            MemoryService svc(path_utf8(dir), "", "{}");
            auto result = svc.call("import_records", R"({"records":[
                {"id":"a","kind":"fact","title":"a","body":{"statement":"a"},
                 "links":[{"src_id":"a","dst_id":"b","rel":"supports"}]},
                {"id":"b","kind":"fact","title":"b","body":{"statement":"b"}}
            ]})");
            expect(result.find("\"ok\":true") != KStr::npos);
            auto links = db_exec(svc.db.raw, "SELECT 1 FROM memory_links WHERE src_id = 'a' AND dst_id = 'b'");
            expect(links.ok && links.rows.size() == 1u);
            result = svc.call("import_records", R"({"records":[
                {"id":"c","kind":"fact","title":"c","body":{"statement":"c"},
                 "anchors":[{"anchor":{"id":"shared","kind":"file","path":"mod.py","watch_scope":"file","verified_rev_id":"ws:abc","version":1}}]},
                {"id":"d","kind":"fact","title":"d","body":{"statement":"d"},
                 "anchors":[{"anchor":{"id":"shared","kind":"file","path":"elsewhere","watch_scope":"file","verified_rev_id":"ws:abc","version":1}}]}
            ]})");
            expect(result.find("validation_error") != KStr::npos);
            auto rows = db_exec(svc.db.raw, "SELECT id FROM memories ORDER BY id");
            expect(rows.ok && rows.rows.size() == 2u);
            expect(db_exec(svc.db.raw, "SELECT id FROM anchors").rows.empty());
        }
        std::error_code ec;
        fs::remove_all(dir, ec);
    };

    "git_probe_snapshot_and_service_crud"_test = [] {
        fs::path dir = make_unique_dir();
        fs::path repo_path = dir / "repo";
        fs::create_directories(repo_path);
        expect(init_git_repo(repo_path));

        auto pr = probe_git_repo(repo_path);
        expect(pr.ok);
        if (!pr.ok) {
            std::error_code ec; fs::remove_all(dir, ec);
            return;
        }
        expect(!pr.value.head_sha.empty() && pr.value.repo_id.substr(0, 5) == "repo_");

        SnapshotData clean = snapshot_worktree(pr.value, true);
        expect(clean.kind == "commit" && clean.snapshot_id == "commit:" + pr.value.head_sha);

        {
            std::ofstream f(repo_path / "mod.py", std::ios::app | std::ios::binary);
            f << "extra = 2\n";
        }
        SnapshotData dirty = snapshot_worktree(pr.value, true);
        expect(dirty.kind == "worktree" && dirty.snapshot_id.substr(0, 3) == "ws:" && !dirty.file_blobs.empty());

        KStr svc_db = path_utf8(pr.value.git_common_dir / "repomem" / "memory.db");
        {
            MemoryService svc(path_utf8(repo_path), svc_db, "{\"actor_role\":\"human\",\"actor\":\"human:ut\"}");
            expect(svc.ready);
            KStr init_env = svc.call("init", "{}");
            yyjson_doc *idoc = json_parse(init_env);
            expect(idoc && obj_bool(yyjson_doc_get_root(idoc), "ok", false));
            if (idoc) yyjson_doc_free(idoc);

            KStr add_env = svc.call("add", "{\"kind\":\"lesson\",\"id\":\"m1\",\"title\":\"ut lesson\",\"lifecycle\":\"active\",\"body\":{\"when\":\"w\",\"rule\":\"r\"},\"anchors\":[{\"path\":\"mod.py\",\"start_line\":1,\"end_line\":2,\"rel\":\"applies_to\"}]}");
            yyjson_doc *ad = json_parse(add_env);
            expect(ad && obj_bool(yyjson_doc_get_root(ad), "ok", false));
            if (ad) yyjson_doc_free(ad);

            KStr patch_env = svc.call("patch", "{\"id\":\"m1\",\"base_version\":99,\"changes\":{\"body\":{\"rule\":\"x\"}}}");
            yyjson_doc *pd = json_parse(patch_env);
            expect(pd && !obj_bool(yyjson_doc_get_root(pd), "ok", true));
            if (pd) {
                expect(obj_str(obj_get(yyjson_doc_get_root(pd), "error"), "code") == "conflict");
                yyjson_doc_free(pd);
            }

            KStr get_env = svc.call("get", "{\"id\":\"m1\"}");
            yyjson_doc *gd = json_parse(get_env);
            expect(gd && obj_bool(yyjson_doc_get_root(gd), "ok", false));
            if (gd) {
                expect(obj_int(obj_get(yyjson_doc_get_root(gd), "data"), "version", 0) == 1);
                yyjson_doc_free(gd);
            }
            svc.call("close", "{}");
        }
        std::error_code ec;
        fs::remove_all(dir, ec);
    };
}
