// Unit tests for src/runtime/memory/mem_db_store.cpp (schema, CAS, FTS sync, events).

#include "ut/ut.hpp"

#include <runtime/memory/mem_db_store.h>
#include <runtime/memory/mem_hash.h>

#include <chrono>
#include <ctime>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <system_error>

using namespace boost::ut;
using namespace boost::ut::literals;
using namespace kimix::runtime::memory;

namespace tests_unit_native_test_memory_store {

fs::path make_temp_dir() {
    auto base = fs::temp_directory_path();
    for (int i = 0; i < 1000; ++i) {
        std::string name = std::string("repomem_store_ut_") + std::to_string(static_cast<long long>(::time(nullptr))) + "_" + std::to_string(i) + "_" + std::to_string(std::rand());
        auto cand = base / name;
        std::error_code ec;
        if (fs::create_directories(cand, ec)) return cand;
    }
    return base;
}

bool exec_ok(sqlite3 *raw, KStrView sql) {
    char *em = nullptr;
    int rc = sqlite3_exec(raw, KStr(sql).c_str(), nullptr, nullptr, &em);
    if (em) sqlite3_free(em);
    return rc == SQLITE_OK;
}

} // namespace tests_unit_native_test_memory_store
using namespace tests_unit_native_test_memory_store;

int main(int argc, char *argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(argc, const_cast<const char **>(argv));

    "schema_meta_cas_and_events"_test = [] {
        fs::path dir = make_temp_dir();
        KStr db_path = path_utf8(dir / "memory.db");
        {
            MemDb db;
            KStr err;
            expect(db.open_db(db_path, err));
            expect(!err.empty() == false);

            KStr mv;
            expect(db.set_meta("k1", "v1"));
            expect(db.get_meta("k1", mv) && mv == "v1");
            KStr uv = now_iso();
            expect(uv.size() == 27 && uv[19] == '.' && uv[26] == 'Z');

            SnapshotData snap;
            snap.snapshot_id = "commit:deadbeef";
            snap.kind = "commit";
            snap.commit_sha = "deadbeef";
            snap.has_commit_sha = true;
            snap.tree_hash = "treehash";
            expect(db.upsert_snapshot(snap, "repo_test"));
            SnapshotData got;
            expect(db.get_snapshot_row("commit:deadbeef", got) && got.commit_sha == "deadbeef");

            auto qr = db_exec(db.raw,
                "INSERT INTO memories (id, repo_scope, branch_scope, kind, title, trigger_text, body_json, keywords_json, scope_json, lifecycle, trust_level, importance, version, locked_by_human, created_by, created_at, updated_at, embed_source_hash) "
                "VALUES ('m1', 'repo_test', '*', 'lesson', 'title one', '', '{\"when\":\"w\",\"rule\":\"r\"}', '[]', '{}', 'active', 'agent_inferred', 0.5, 1, 0, 'human:ut', ?, ?, 'esh')",
                {SqlVal::text(uv), SqlVal::text(uv)});
            expect(qr.ok);

            Row row;
            expect(db.get_memory_row("m1", row));
            expect(cell_int(row, 14) == 1);

            int64_t new_ver = 0;
            expect(db.cas_update_memory("m1", "title = ?", {SqlVal::text("title two")}, 1, uv, new_ver));
            expect(new_ver == 2);
            int64_t stale_new_ver = 0;
            expect(!db.cas_update_memory("m1", "title = ?", {SqlVal::text("bad")}, 1, uv, stale_new_ver));
            expect(db.get_memory_row("m1", row) && cell_str(row, 4) == "title two");

            expect(db.insert_event("m1", 2, "patch", "human:ut", false, "", "{}", "{\"title\":\"title two\"}", "{\"version\":2}", true, "idem-key-1"));
            KStr cached;
            expect(db.find_idempotent("idem-key-1", cached) && cached.find("\"version\":2") != KStr::npos);
            expect(!db.insert_event("m1", 2, "patch", "human:ut", false, "", "{}", "{}", "{}", true, "idem-key-1"));

            expect(exec_ok(db.raw, "DELETE FROM memories WHERE id = 'm1'"));
            db.close();
        }
        std::error_code ec;
        fs::remove_all(dir, ec);
    };
}
