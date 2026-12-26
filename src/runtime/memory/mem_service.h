/* mem_service.h — Stateful RepoMem C++ facade combining git repo + SQLite store.
 * Method handlers live across mem_service.cpp, mem_ops_crud.cpp, mem_ops_extra.cpp,
 * mem_ops_proj.cpp, and mem_ops_search_impact.cpp.
 */

#pragma once

#include <runtime/memory/mem_common.h>
#include <runtime/memory/mem_db_store.h>
#include <runtime/memory/mem_git.h>

namespace kimix::runtime::memory {

inline constexpr const char *kLifecycles[] = {"draft", "active", "superseded", "archived"};
inline constexpr const char *kTrust[] = {"human_verified", "test_verified", "agent_inferred", "untrusted_import"};
inline constexpr const char *kLinkRels[] = {"supports", "contradicts", "supersedes", "related", "derived_from", "part_of"};
inline constexpr const char *kAncRels[] = {"applies_to", "evidence_at", "demonstrated_by", "tested_by", "counterexample"};
inline constexpr const char *kAncRoles[] = {"primary", "context", "example", "anti_example", "test"};
inline constexpr const char *kAncStrs[] = {"explicit", "symbol", "inferred"};
inline constexpr const char *kAnchorKinds[] = {"range", "file", "path_glob", "symbol", "test_ref"};
inline constexpr const char *kWatchScopes[] = {"range", "signature", "file", "path_glob"};

struct FreshInfo {
    KStr freshness{"unknown"};
    yyjson_mut_val *obs_map = nullptr; // allocated in caller's doc
};

// Shared error builders (implemented in mem_service.cpp).
Err EVal(KStrView msg);
Err ENotFound(KStrView msg, KStrView mid = "");
Err EPerm(KStrView msg);
Err ELocked(KStrView mid, int64_t version);
Err EConflict(KStrView mid, int64_t expected, int64_t current, const Row &cur_row);

KStr hard_delete_token(const kimix::vector<KStr> &ids);

class MemoryService {
public:
    MemoryService(KStrView work_dir, KStrView db_path, KStrView options_json);
    ~MemoryService();

    // Never throws. Returns envelope JSON {"ok":true,"data":...} or {"ok":false,"error":...}.
    KStr call(KStrView method, KStrView params_json);

    // State.
    GitRepo repo{};
    bool has_repo = false;
    MemDb db;
    KStr work_dir_s, db_path_s, repo_id_s, branch_s, worktree_id_s;
    bool has_branch = false, has_head_sha = false;
    KStr head_sha;
    KStr actor{"agent:repomem"}, actor_role{"agent"};
    bool allow_agent_hard_delete = false;
    KStr open_err_code, open_err_msg, open_err_details{"{}"};
    bool ready = false;
      bool closed_ = false;
      std::unique_ptr<Tx> batch_tx_;
      int batch_depth_ = 0;
      kimix::map<KStr, KStr> commit_text_cache;
      kimix::map<KStr, SnapshotData> snap_memo_;
      kimix::map<KStr, KStr> obs_json_cache_;
      kimix::map<KStr, bool> neg_sig_cache_;
      kimix::map<KStr, yyjson_mut_val *> anchor_arr_memo_;
      bool in_call_ = false;
    kimix::map<KStr, bool> commit_text_missing;

    // Helpers implemented in mem_service.cpp.
    KStr eff_actor(KStrView a) const;
    KStr eff_role(KStrView r) const;
    Res<Row> require_mem_row(KStrView mid); // error code "not_found"
    Res<bool> check_access(const Row &row, KStrView role);
    Res<bool> check_base_ver(const Row &row, bool has_bv, int64_t base_version, yyjson_mut_doc *doc);
    yyjson_mut_val *enrich_row_with_anchors(yyjson_mut_doc *doc, const Row &row, bool include_anchors = true);
    Res<SnapshotData> resolve_snapshot(KStrView rev);
    SnapshotData base_snapshot_for(KStrView vid);
    Res<kimix::vector<ChangedFile>> changed_files_at(const SnapshotData &base, const SnapshotData &target);
    KStr file_text_at(const SnapshotData &snap, KStrView path, bool &found);
    Res<yyjson_mut_val *> make_anchor(yyjson_mut_doc *doc, const yyjson_val *spec, KStrView default_rev, KStrView explicit_id, KStr *out_warning);

    // Shared projection/freshness helpers implemented in mem_ops_proj.cpp.
    Res<yyjson_mut_val *> project_anchor(yyjson_mut_doc *doc, const yyjson_val *anchor_obj, const SnapshotData &target_snap, bool use_cache = true, bool persist = true);
    KStr watched_freshness(const yyjson_val *anchor_obj, const yyjson_val *obs_obj);
    bool has_negative_signal(KStrView mid, KStrView since_ts);
    void compute_freshness(yyjson_mut_doc *doc, const yyjson_val *mem_obj, const SnapshotData &target_snap, FreshInfo &out);

    // Lifecycle / status (mem_service.cpp).
    Res<yyjson_mut_val *> m_init(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_status(yyjson_mut_doc *doc, const yyjson_val *p);
          Res<yyjson_mut_val *> m_close(yyjson_mut_doc *doc, const yyjson_val *p);
      Res<yyjson_mut_val *> m_tx_begin(yyjson_mut_doc *doc, const yyjson_val *p);
      Res<yyjson_mut_val *> m_tx_commit(yyjson_mut_doc *doc, const yyjson_val *p);
      Res<yyjson_mut_val *> m_tx_rollback(yyjson_mut_doc *doc, const yyjson_val *p);

    // CRUD (mem_ops_crud.cpp).
    Res<yyjson_mut_val *> m_add(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_get(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_patch(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_archive(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_restore(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_delete_preview(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_delete(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_purge_history(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_link(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_unlink(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_keep(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_verify(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_rebind(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_supersede(yyjson_mut_doc *doc, const yyjson_val *p);

    // Extra/audit/export (mem_ops_extra.cpp).
    Res<yyjson_mut_val *> m_feedback(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_related(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_history(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_diff(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_rollback(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_rebuild_fts(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_gc_obs(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_record_task_run(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_get_task_run(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_export_jsonl(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_export_markdown(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_import_records(yyjson_mut_doc *doc, const yyjson_val *p);

    // Projection / lookup (mem_ops_proj.cpp).
    Res<yyjson_mut_val *> m_reverse_lookup(yyjson_mut_doc *doc, const yyjson_val *p);

    // Search & impact (mem_ops_search_impact.cpp).
    Res<yyjson_mut_val *> m_search(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_evaluate_change(yyjson_mut_doc *doc, const yyjson_val *p);
    Res<yyjson_mut_val *> m_resolve_impacts(yyjson_mut_doc *doc, const yyjson_val *p);
};

} // namespace kimix::runtime::memory
