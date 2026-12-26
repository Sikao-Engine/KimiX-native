// mem_db_store.cpp — SQLite schema init, row mapping, FTS sync, and audit helpers.

#include <runtime/memory/mem_db_store.h>
#include <runtime/memory/mem_hash.h>
#include <runtime/memory/mem_schema.h>
#include <runtime/memory/mem_tokenize.h>
#include <llm/yyjson_alc.h>

#include <atomic>
#include <chrono>
#include <ctime>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace src_runtime_memory_mem_db_store {
using namespace kimix::runtime::memory;

static KStr join_idents_with_space_f_dbs_dbs2(KStrView text) {
    auto toks = identifier_tokens(text);
    KStr out;
    for (size_t i = 0; i < toks.size(); ++i) {
        if (i) out.push_back(' ');
        out.append(toks[i]);
    }
    return out;
}

} // namespace src_runtime_memory_mem_db_store

using namespace src_runtime_memory_mem_db_store;

namespace kimix::runtime::memory {

const char *const kMemCols[21] = {
    "id", "repo_scope", "branch_scope", "kind", "title", "trigger_text", "body_json",
    "keywords_json", "scope_json", "lifecycle", "superseded_by", "trust_level",
    "locked_by_human", "importance", "version", "embed_model_id", "embed_source_hash",
    "created_by", "created_at", "updated_at", "last_verified_at",
};

const char *const kAncCols[17] = {
    "id", "repo_id", "kind", "path", "start_line", "end_line", "byte_start", "byte_end",
    "symbol_key", "watch_scope", "verified_rev_id", "bound_blob_hash", "bound_range_hash",
    "bound_norm_hash", "bound_sig_hash", "code_excerpt_at_verified", "version",
};

KStr now_iso() {
    using namespace std::chrono;
    auto now = system_clock::now();
    auto secs = time_point_cast<seconds>(now);
    auto us = duration_cast<microseconds>(now - secs).count();
    std::time_t tt = system_clock::to_time_t(now);
    std::tm tm_buf{};
#ifdef _WIN32
    gmtime_s(&tm_buf, &tt);
#else
    gmtime_r(&tt, &tm_buf);
#endif
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%06lldZ",
                  tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
                  tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec, static_cast<long long>(us));
    return KStr(buf);
}

KStr new_hex_id(KStrView prefix) {
    static std::atomic<uint64_t> ctr{0x9e3779b97f4a7c15ULL};
    uint64_t seq = ctr.fetch_add(0x517cc1b727220a95ULL);
    uint64_t t = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    uint64_t wt = static_cast<uint64_t>(std::chrono::system_clock::now().time_since_epoch().count());
#ifdef _WIN32
    uint64_t pid = static_cast<uint64_t>(GetCurrentProcessId());
#else
    uint64_t pid = static_cast<uint64_t>(::getpid());
#endif
    uintptr_t addr = reinterpret_cast<uintptr_t>(&seq);
    KStr seed = int_to_kstr(static_cast<int64_t>(seq)) + ":" + int_to_kstr(static_cast<int64_t>(t)) +
                ":" + int_to_kstr(static_cast<int64_t>(wt)) + ":" + int_to_kstr(static_cast<int64_t>(pid));
    seed.push_back(':');
    seed.append(reinterpret_cast<const char *>(&addr), sizeof(addr));
    seed.append(reinterpret_cast<const char *>(&seq), sizeof(seq));
    KStr hex1 = xxh128_hex(seed);
    KStr seed_b = seed + "b";
    KStr hex_with_b = xxh128_hex(seed_b);
    KStr out(prefix.data(), prefix.size());
    out.push_back('_');
    out.append(hex1.substr(0, 16));
    out.append(hex_with_b.substr(16, 16));
    return out;
}

yyjson_mut_val *mem_row_to_mut(yyjson_mut_doc *doc, const Row &r, bool enrich) {
    yyjson_mut_val *obj = mut_obj(doc);
    for (size_t i = 0; i < 21; ++i) {
        yyjson_mut_val *v = nullptr;
        if (cell_is_null(r, i)) {
            v = yyjson_mut_null(doc);
        } else {
            switch (i) {
            case 12: // locked_by_human
            case 14: // version
                v = mut_int(doc, cell_int(r, i));
                break;
            case 13: // importance
                v = mut_real(doc, cell_real(r, i));
                break;
            default:
                v = mut_str(doc, cell_str(r, i));
                break;
            }
        }
        obj_put(doc, obj, kMemCols[i], v);
    }
    if (enrich) {
        yyjson_doc *bj = json_parse(cell_str(r, 6));
        if (bj) { obj_put(doc, obj, "body", clone_to_mut(doc, yyjson_doc_get_root(bj))); yyjson_doc_free(bj); }
        else obj_put(doc, obj, "body", mut_obj(doc));
        yyjson_doc *kj = json_parse(cell_str(r, 7));
        if (kj) { obj_put(doc, obj, "keywords", clone_to_mut(doc, yyjson_doc_get_root(kj))); yyjson_doc_free(kj); }
        else obj_put(doc, obj, "keywords", mut_arr(doc));
        yyjson_doc *sj = json_parse(cell_str(r, 8));
        if (sj) { obj_put(doc, obj, "scope", clone_to_mut(doc, yyjson_doc_get_root(sj))); yyjson_doc_free(sj); }
        else obj_put(doc, obj, "scope", mut_obj(doc));
    }
    return obj;
}

yyjson_mut_val *anchor_row_to_mut(yyjson_mut_doc *doc, const Row &r) {
    yyjson_mut_val *obj = mut_obj(doc);
    for (size_t i = 0; i < 17; ++i) {
        yyjson_mut_val *v = nullptr;
        if (cell_is_null(r, i)) v = yyjson_mut_null(doc);
        else if (i == 4 || i == 5 || i == 6 || i == 7 || i == 16) v = mut_int(doc, cell_int(r, i));
        else v = mut_str(doc, cell_str(r, i));
        obj_put(doc, obj, kAncCols[i], v);
    }
    return obj;
}

bool MemDb::open_db(const KStr &path, KStr &err) {
    db_path = path;
    KStr p8 = path;
#ifdef _WIN32
    std::wstring wpath;
        int n = MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), nullptr, 0);
        if (n > 0) {
            wpath.resize(static_cast<size_t>(n), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), wpath.data(), n);
        if (sqlite3_open16(wpath.c_str(), &raw) != SQLITE_OK) {
            const char *m = sqlite3_errmsg(raw);
            if (m) err = m;
            return false;
        }
    } else if (sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) {
        const char *m = sqlite3_errmsg(raw);
        if (m) err = m;
        return false;
    }
#else
    if (sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) {
        const char *m = sqlite3_errmsg(raw);
        if (m) err = m;
        return false;
    }
#endif
    KStr perr;
    if (!db_exec_script(raw, "PRAGMA journal_mode = WAL;", perr)) { err = perr; return false; }
    if (!db_exec_script(raw, "PRAGMA synchronous = NORMAL;", perr)) { err = perr; return false; }
    if (!db_exec_script(raw, "PRAGMA foreign_keys = ON;", perr)) { err = perr; return false; }
    if (!db_exec_script(raw, "PRAGMA busy_timeout = 5000;", perr)) { err = perr; return false; }
    if (!db_exec_script(raw, "PRAGMA temp_store = MEMORY;", perr)) { err = perr; return false; }

    Tx tx(raw);
    if (!db_exec_script(raw, kMemorySchemaSql, perr)) {
        err = "Failed to initialize schema: " + perr;
        if (perr.find("file is not a database") != KStr::npos || perr.find("malformed") != KStr::npos) {
            err = "CORRUPT:" + err;
        }
        tx.rollback();
        return false;
    }
    db_exec(raw, "PRAGMA user_version = 1;");
    db_exec(raw, "INSERT OR REPLACE INTO meta (key, value) VALUES ('schema_version', '1');");
    if (!tx.commit()) { err = "Schema commit failed"; return false; }
    closed = false;
    return true;
}

void MemDb::close() {
    if (!closed && raw) {
        sqlite3_close(raw);
        closed = true;
        raw = nullptr;
    }
}

bool MemDb::get_meta(KStrView key, KStr &out) {
    auto qr = db_exec(raw, "SELECT value FROM meta WHERE key = ?", {SqlVal::text(KStr(key.data(), key.size()))});
    if (!qr.ok || qr.rows.empty() || cell_is_null(qr.rows[0], 0)) return false;
    out = cell_str(qr.rows[0], 0);
    return true;
}

bool MemDb::set_meta(KStrView key, KStrView val) {
    auto qr = db_exec(raw, "INSERT OR REPLACE INTO meta (key, value) VALUES (?, ?)",
                      {SqlVal::text(KStr(key.data(), key.size())), SqlVal::text(KStr(val.data(), val.size()))});
    return qr.ok;
}

bool MemDb::upsert_snapshot_files_only(const SnapshotData &snap) {
    for (const auto &fb : snap.file_blobs) {
        auto qr = db_exec(raw,
            "INSERT OR REPLACE INTO snapshot_files (snapshot_id, path, content) VALUES (?, ?, ?)",
            {SqlVal::text(snap.snapshot_id), SqlVal::text(fb.path),
             fb.is_null ? SqlVal::null() : SqlVal::blob(fb.data)});
        if (!qr.ok) return false;
    }
    return true;
}

bool MemDb::upsert_snapshot(const SnapshotData &snap, KStrView repo_id) {
    Tx tx(raw);
    auto qr = db_exec(raw,
        "INSERT OR IGNORE INTO snapshots (snapshot_id, repo_id, kind, commit_sha, base_commit_sha, branch, worktree_id, tree_hash, created_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
        {SqlVal::text(snap.snapshot_id), SqlVal::text(KStr(repo_id.data(), repo_id.size())), SqlVal::text(snap.kind),
         snap.has_commit_sha ? SqlVal::text(snap.commit_sha) : SqlVal::null(),
         snap.has_base_commit_sha ? SqlVal::text(snap.base_commit_sha) : SqlVal::null(),
         snap.has_branch ? SqlVal::text(snap.branch) : SqlVal::null(),
         SqlVal::text(snap.worktree_id), SqlVal::text(snap.tree_hash), SqlVal::text(now_iso())});
    if (!qr.ok) { tx.rollback(); return false; }
    if (!upsert_snapshot_files_only(snap)) { tx.rollback(); return false; }
    return tx.commit();
}

bool MemDb::get_snapshot_row(KStrView sid, SnapshotData &out) {
    auto qr = db_exec(raw,
        "SELECT snapshot_id, kind, commit_sha, base_commit_sha, branch, worktree_id, tree_hash FROM snapshots WHERE snapshot_id = ?",
        {SqlVal::text(KStr(sid.data(), sid.size()))});
    if (!qr.ok || qr.rows.empty()) return false;
    const Row &r = qr.rows[0];
    out.snapshot_id = cell_str(r, 0);
    out.kind = cell_str(r, 1);
    out.commit_sha = cell_str(r, 2); out.has_commit_sha = !cell_is_null(r, 2);
    out.base_commit_sha = cell_str(r, 3); out.has_base_commit_sha = !cell_is_null(r, 3);
    out.branch = cell_str(r, 4); out.has_branch = !cell_is_null(r, 4);
    out.worktree_id = cell_str(r, 5);
    out.tree_hash = cell_str(r, 6);
    return true;
}

bool MemDb::get_snapshot_file_blob(KStrView sid, KStrView path, KStr &out, bool &deleted) {
    auto qr = db_exec(raw, "SELECT content FROM snapshot_files WHERE snapshot_id = ? AND path = ?",
                      {SqlVal::text(KStr(sid.data(), sid.size())), SqlVal::text(KStr(path.data(), path.size()))});
    if (!qr.ok || qr.rows.empty()) return false;
    deleted = cell_is_null(qr.rows[0], 0);
    out = qr.rows[0][0].s;
    return true;
}

bool MemDb::get_memory_row(KStrView mid, Row &out) {
    KStr sql = "SELECT id, repo_scope, branch_scope, kind, title, trigger_text, body_json, keywords_json, scope_json, lifecycle, superseded_by, trust_level, locked_by_human, importance, version, embed_model_id, embed_source_hash, created_by, created_at, updated_at, last_verified_at FROM memories WHERE id = ?";
    auto qr = db_exec(raw, sql, {SqlVal::text(KStr(mid.data(), mid.size()))});
    if (!qr.ok || qr.rows.empty()) return false;
    out = qr.rows[0];
    return true;
}

yyjson_mut_val *MemDb::get_memory_obj(yyjson_mut_doc *doc, KStrView mid, bool enrich) {
    Row r;
    if (!get_memory_row(mid, r)) return nullptr;
    return mem_row_to_mut(doc, r, enrich);
}

yyjson_mut_val *MemDb::state_at_version(yyjson_mut_doc *doc, KStrView mid, int64_t version) {
    auto qr = db_exec(raw,
        "SELECT version, op, patch_json FROM memory_events WHERE memory_id = ?1 "
        "AND seq >= (SELECT MAX(seq) FROM memory_events WHERE memory_id = ?1 "
        "AND op IN ('create', 'purge')) ORDER BY seq",
        {SqlVal::text(KStr(mid))});
    if (!qr.ok || qr.rows.empty()) return nullptr;

    // A purge must never store another copy of the body. Undo later deltas in
    // memory, stopping at the purge boundary. Otherwise replay from creation.
    bool reverse = cell_str(qr.rows.front(), 1) == "purge";
    auto *state = reverse ? get_memory_obj(doc, mid, false) : mut_obj(doc);
    if (!state) return nullptr;
    for (size_t i = 0; i < qr.rows.size(); ++i) {
        const auto &r = qr.rows[reverse ? qr.rows.size() - i - 1 : i];
        auto ver = cell_int(r, 0);
        if (!reverse || ver != version) {
            auto *pd = json_parse(cell_str(r, 2));
            if (!pd) return nullptr;
            auto *delta = obj_get(yyjson_doc_get_root(pd), reverse ? "before" : "after");
            if (yyjson_is_obj(delta)) {
                size_t idx, max;
                yyjson_val *k, *v;
                yyjson_obj_foreach(delta, idx, max, k, v) {
                    obj_put(doc, state, val_str(k), clone_to_mut(doc, v));
                }
            }
            yyjson_doc_free(pd);
        }
        if (ver == version) {
            obj_put(doc, state, "version", mut_int(doc, ver));
            return state;
        }
    }
    return nullptr;
}

yyjson_mut_val *MemDb::memory_anchors_arr(yyjson_mut_doc *doc, KStrView mid, bool strip_excerpt) {
    auto qr = db_exec(raw,
        "SELECT a.id, a.repo_id, a.kind, a.path, a.start_line, a.end_line, a.byte_start, a.byte_end, "
        "a.symbol_key, a.watch_scope, a.verified_rev_id, a.bound_blob_hash, a.bound_range_hash, "
        "a.bound_norm_hash, a.bound_sig_hash, a.code_excerpt_at_verified, a.version, "
        "l.rel, l.role, l.strength, l.weight "
        "FROM memory_anchors l JOIN anchors a ON a.id = l.anchor_id WHERE l.memory_id = ? "
        "ORDER BY a.id, l.rel, l.role",
        {SqlVal::text(KStr(mid.data(), mid.size()))});
    yyjson_mut_val *arr = mut_arr(doc);
    if (!qr.ok) return arr;
    for (const Row &r : qr.rows) {
        yyjson_mut_val *obj = mut_obj(doc);
        for (size_t i = 0; i < 17; ++i) {
            if (strip_excerpt && i == 15) continue;
            yyjson_mut_val *v;
            if (cell_is_null(r, i)) v = yyjson_mut_null(doc);
            else if (i == 4 || i == 5 || i == 6 || i == 7 || i == 16) v = mut_int(doc, cell_int(r, i));
            else v = mut_str(doc, cell_str(r, i));
            obj_put(doc, obj, kAncCols[i], v);
        }
        obj_put(doc, obj, "rel", mut_str(doc, cell_str(r, 17)));
        obj_put(doc, obj, "role", mut_str(doc, cell_str(r, 18)));
        obj_put(doc, obj, "strength", mut_str(doc, cell_str(r, 19)));
        obj_put(doc, obj, "weight", mut_real(doc, cell_real(r, 20)));
        arr_push(doc, arr, obj);
    }
    return arr;
}

KStr MemDb::path_symbol_text(KStrView mid) {
    auto qr = db_exec(raw,
        "SELECT DISTINCT a.path, a.symbol_key FROM memory_anchors l JOIN anchors a ON a.id = l.anchor_id WHERE l.memory_id = ?",
        {SqlVal::text(KStr(mid.data(), mid.size()))});
    kimix::map<KStr, bool> toks;
    if (qr.ok) {
        for (const Row &r : qr.rows) {
            KStr joined;
            if (!cell_is_null(r, 0)) { KStr p = cell_str(r, 0); if (!p.empty()) toks[p] = true; if (!p.empty()) { if (!joined.empty()) joined.push_back(' '); joined.append(p); } }
            if (!cell_is_null(r, 1)) { KStr s = cell_str(r, 1); if (!s.empty()) toks[s] = true; if (!s.empty()) { if (!joined.empty()) joined.push_back(' '); joined.append(s); } }
            if (!joined.empty()) {
                auto it = identifier_tokens(joined);
                for (const auto &t : it) toks[t] = true;
            }
        }
    }
    KStr out;
    bool first = true;
    for (const auto &kv : toks) {
        if (!first) out.push_back(' ');
        first = false;
        out.append(kv.first);
    }
    return out;
}

bool MemDb::sync_fts(KStrView mid) {
    int64_t rid = fts_rowid(KStrView(mid.data(), mid.size()));
    db_exec(raw, "DELETE FROM memories_fts_word WHERE rowid = ?", {SqlVal::integer(rid)});
    db_exec(raw, "DELETE FROM memories_fts_ngram WHERE rowid = ?", {SqlVal::integer(rid)});
    Row row;
    if (!get_memory_row(mid, row)) return true;

    KStr kind = cell_str(row, 3);
    KStr title = cell_str(row, 4);
    KStr trig = cell_str(row, 5);
    yyjson_doc *bd = json_parse(cell_str(row, 6));
    yyjson_doc *kd = json_parse(cell_str(row, 7));
    KStr body_text, kw_text;
    if (bd) {
        body_text = body_text_for_indexing(kind, yyjson_doc_get_root(bd));
        yyjson_doc_free(bd);
    }
    if (kd) {
        const yyjson_val *arr = yyjson_doc_get_root(kd);
        if (yyjson_is_arr(arr)) {
            size_t idx, max;
            yyjson_val *item;
            bool first = true;
            yyjson_arr_foreach(arr, idx, max, item) {
                if (yyjson_is_str(item)) {
                    if (!first) kw_text.push_back(' ');
                    first = false;
                    kw_text.append(yyjson_get_str(item), yyjson_get_len(item));
                }
            }
        }
        yyjson_doc_free(kd);
    }
    KStr all_for_ident = title + " " + trig + " " + kw_text + " " + body_text.substr(0, body_text.size() < 4000 ? body_text.size() : 4000);
    KStr ident = join_idents_with_space_f_dbs_dbs2(all_for_ident);
    KStr path_sym = path_symbol_text(mid);
    db_exec(raw,
        "INSERT INTO memories_fts_word (rowid, memory_id, title, trigger_text, body_text, keywords_text, identifier_tokens, path_symbol_text) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
        {SqlVal::integer(rid), SqlVal::text(KStr(mid.data(), mid.size())), SqlVal::text(title), SqlVal::text(trig),
         SqlVal::text(body_text), SqlVal::text(kw_text), SqlVal::text(ident), SqlVal::text(path_sym)});
    KStr all_for_ng = title + " " + trig + " " + kw_text + " " + body_text.substr(0, body_text.size() < 8000 ? body_text.size() : 8000);
    auto ngt = ngram_tokens(all_for_ng, 4096);
    KStr ng_joined;
    for (size_t i = 0; i < ngt.size(); ++i) { if (i) ng_joined.push_back(' '); ng_joined.append(ngt[i]); }
    auto q2 = db_exec(raw,
        "INSERT INTO memories_fts_ngram (rowid, memory_id, ngram_tokens) VALUES (?, ?, ?)",
        {SqlVal::integer(rid), SqlVal::text(KStr(mid.data(), mid.size())), SqlVal::text(ng_joined)});
    return q2.ok;
}

bool MemDb::insert_event(KStrView mid, int64_t version, KStrView op, KStrView actor,
                         bool has_reason, KStrView reason,
                         KStrView before_json, KStrView after_json, KStrView result_json,
                         bool has_key, KStrView idempotency_key) {
    yyjson_mut_doc *d = yyjson_mut_doc_new(&kimix::llm::kYYJsonAlcMi);
    if (!d) return false;
    yyjson_mut_val *root = mut_obj(d);
    yyjson_doc *b = before_json.empty() ? nullptr : json_parse(before_json);
    yyjson_doc *a = after_json.empty() ? nullptr : json_parse(after_json);
    yyjson_doc *r = result_json.empty() ? nullptr : json_parse(result_json);
    obj_put(d, root, "before", b ? clone_to_mut(d, yyjson_doc_get_root(b)) : yyjson_mut_null(d));
    obj_put(d, root, "after", a ? clone_to_mut(d, yyjson_doc_get_root(a)) : yyjson_mut_null(d));
    obj_put(d, root, "result", r ? clone_to_mut(d, yyjson_doc_get_root(r)) : yyjson_mut_null(d));
    if (b) yyjson_doc_free(b);
    if (a) yyjson_doc_free(a);
    if (r) yyjson_doc_free(r);
    KStr pj = json_stringify_sorted(root);
    yyjson_mut_doc_free(d);
    auto qr = db_exec(raw,
        "INSERT INTO memory_events (memory_id, version, op, actor, reason, patch_json, idempotency_key, created_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
        {SqlVal::text(KStr(mid.data(), mid.size())), SqlVal::integer(version), SqlVal::text(KStr(op.data(), op.size())),
         SqlVal::text(KStr(actor.data(), actor.size())),
         has_reason ? SqlVal::text(KStr(reason.data(), reason.size())) : SqlVal::null(),
         SqlVal::text(pj), has_key ? SqlVal::text(KStr(idempotency_key.data(), idempotency_key.size())) : SqlVal::null(),
         SqlVal::text(now_iso())});
    return qr.ok;
}

bool MemDb::find_idempotent(KStrView key, KStr &result_json_out) {
    if (key.empty()) return false;
    auto qr = db_exec(raw, "SELECT patch_json FROM memory_events WHERE idempotency_key = ?",
                      {SqlVal::text(KStr(key.data(), key.size()))});
    if (!qr.ok || qr.rows.empty()) return false;
    KStr pj = cell_str(qr.rows[0], 0);
    yyjson_doc *d = json_parse(pj);
    if (!d) return false;
    const yyjson_val *res = obj_get(yyjson_doc_get_root(d), "result");
    if (res) {
        yyjson_mut_doc *md = yyjson_mut_doc_new(&kimix::llm::kYYJsonAlcMi);
        yyjson_mut_val *m = clone_to_mut(md, res);
        result_json_out = json_stringify(m);
        yyjson_mut_doc_free(md);
    }
    yyjson_doc_free(d);
    return true;
}

bool MemDb::cas_update_memory(KStrView mid, KStrView set_clause, const Params &set_vals,
                              int64_t expected_version, KStrView now, int64_t &new_ver) {
    new_ver = expected_version + 1;
    KStr sql = "UPDATE memories SET ";
    sql.append(set_clause.data(), set_clause.size());
    if (!set_clause.empty()) sql.append(", ");
    sql.append("version = ?, updated_at = ? WHERE id = ? AND version = ?");
    Params p = set_vals;
    p.push_back(SqlVal::integer(new_ver));
    p.push_back(SqlVal::text(KStr(now.data(), now.size())));
    p.push_back(SqlVal::text(KStr(mid.data(), mid.size())));
    p.push_back(SqlVal::integer(expected_version));
    auto qr = db_exec(raw, sql, p);
    return qr.ok && qr.changes > 0;
}

bool MemDb::put_obs(const yyjson_mut_val *obs_obj) {
    auto get_s = [&](KStrView k) -> SqlVal {
        yyjson_mut_val *v = yyjson_mut_obj_getn(obs_obj, k.data(), k.size());
        if (!v || yyjson_mut_is_null(v)) return SqlVal::null();
        const char *s = yyjson_mut_get_str(v);
        return SqlVal::text(KStr(s ? s : "", yyjson_mut_get_len(v)));
    };
    auto get_i = [&](KStrView k) -> SqlVal {
        yyjson_mut_val *v = yyjson_mut_obj_getn(obs_obj, k.data(), k.size());
        if (!v || yyjson_mut_is_null(v)) return SqlVal::null();
        return SqlVal::integer(yyjson_mut_get_sint(v));
    };
    auto qr = db_exec(raw,
        "INSERT OR REPLACE INTO anchor_observations "
        "(anchor_id, snapshot_id, path, start_line, end_line, match_state, norm_hash, sig_hash, "
        "candidate_path, candidate_start_line, candidate_end_line, confidence, observed_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
        {get_s("anchor_id"), get_s("snapshot_id"), get_s("path"), get_i("start_line"), get_i("end_line"),
         get_s("match_state"), get_s("norm_hash"), get_s("sig_hash"), get_s("candidate_path"),
         get_i("candidate_start_line"), get_i("candidate_end_line"),
         SqlVal::real(yyjson_mut_get_real(yyjson_mut_obj_getn(obs_obj, "confidence", 10)) ), get_s("observed_at")});
    return qr.ok;
}

yyjson_mut_val *MemDb::get_obs(yyjson_mut_doc *doc, KStrView anchor_id, KStrView snapshot_id) {
    auto qr = db_exec(raw,
        "SELECT anchor_id, snapshot_id, path, start_line, end_line, match_state, norm_hash, sig_hash, "
        "candidate_path, candidate_start_line, candidate_end_line, confidence, observed_at "
        "FROM anchor_observations WHERE anchor_id = ? AND snapshot_id = ?",
        {SqlVal::text(KStr(anchor_id.data(), anchor_id.size())), SqlVal::text(KStr(snapshot_id.data(), snapshot_id.size()))});
    if (!qr.ok || qr.rows.empty()) return nullptr;
    static const char *const cols[13] = {
        "anchor_id", "snapshot_id", "path", "start_line", "end_line", "match_state",
        "norm_hash", "sig_hash", "candidate_path", "candidate_start_line", "candidate_end_line",
        "confidence", "observed_at"
    };
    const Row &r = qr.rows[0];
    yyjson_mut_val *obj = mut_obj(doc);
    for (int i = 0; i < 13; ++i) {
        yyjson_mut_val *v = nullptr;
        if (cell_is_null(r, i)) v = yyjson_mut_null(doc);
        else if (i == 3 || i == 4 || i == 9 || i == 10) v = mut_int(doc, cell_int(r, i));
        else if (i == 11) v = mut_real(doc, cell_real(r, i));
        else v = mut_str(doc, cell_str(r, i));
        obj_put(doc, obj, cols[i], v);
    }
    return obj;
}

} // namespace kimix::runtime::memory
