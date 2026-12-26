/* mem_db_store.h — SQLite schema, row serialization, FTS sync, and audit helpers. */

#pragma once

#include <runtime/memory/mem_common.h>
#include <runtime/memory/mem_git.h>

namespace kimix::runtime::memory {

extern const char *const kMemCols[21];
extern const char *const kAncCols[17];

KStr now_iso();
KStr new_hex_id(KStrView prefix); // prefix_<32 lowercase hex>

yyjson_mut_val *mem_row_to_mut(yyjson_mut_doc *doc, const Row &r, bool enrich);
yyjson_mut_val *anchor_row_to_mut(yyjson_mut_doc *doc, const Row &r);

class MemDb {
public:
    sqlite3 *raw = nullptr;
    bool closed = false;
    KStr db_path;

    bool open_db(const KStr &path, KStr &err);
    void close();

    bool get_meta(KStrView key, KStr &out);
    bool set_meta(KStrView key, KStrView val);

    bool upsert_snapshot(const SnapshotData &snap, KStrView repo_id);
    bool upsert_snapshot_files_only(const SnapshotData &snap);
    bool get_snapshot_row(KStrView sid, SnapshotData &out);
    // A missing entry inherits from the base commit. SQL NULL records a deletion.
    bool get_snapshot_file_blob(KStrView sid, KStrView path, KStr &out, bool &deleted);

    yyjson_mut_val *state_at_version(yyjson_mut_doc *doc, KStrView mid, int64_t version);
    bool get_memory_row(KStrView mid, Row &out);
    yyjson_mut_val *get_memory_obj(yyjson_mut_doc *doc, KStrView mid, bool enrich);
    yyjson_mut_val *memory_anchors_arr(yyjson_mut_doc *doc, KStrView mid, bool strip_excerpt);

    KStr path_symbol_text(KStrView mid);
    bool sync_fts(KStrView mid);

    bool insert_event(KStrView mid, int64_t version, KStrView op, KStrView actor,
                      bool has_reason, KStrView reason,
                      KStrView before_json, KStrView after_json, KStrView result_json,
                      bool has_key, KStrView idempotency_key);
    bool find_idempotent(KStrView key, KStr &result_json_out);

    // Optimistic-lock CAS update: appends version = expected+1, updated_at = now.
    bool cas_update_memory(KStrView mid, KStrView set_clause, const Params &set_vals,
                           int64_t expected_version, KStrView now, int64_t &new_ver);

    bool put_obs(const yyjson_mut_val *obs_obj);
    yyjson_mut_val *get_obs(yyjson_mut_doc *doc, KStrView anchor_id, KStrView snapshot_id);
};

} // namespace kimix::runtime::memory
