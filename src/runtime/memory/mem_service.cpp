// mem_service.cpp — MemoryService lifecycle, dispatcher, and shared helpers.

#include <runtime/memory/mem_service.h>
#include <runtime/memory/mem_hash.h>
#include <runtime/memory/mem_paths.h>
#include <runtime/memory/mem_redact.h>

#include <system_error>

namespace src_runtime_memory_mem_service {
using namespace kimix::runtime::memory;

static const char *const kAncRelList[] = {
    "applies_to", "evidence_at", "demonstrated_by", "tested_by", "counterexample"
};
static const char *const kAncRoleList[] = {"primary", "context", "example", "anti_example", "test"};
static const char *const kAncStrengthList[] = {"explicit", "symbol", "inferred"};

static bool in_str_list_f_svc_svc2(KStrView s, const char *const *arr, size_t n) {
    for (size_t i = 0; i < n; ++i) if (s == arr[i]) return true;
    return false;
}

static KStr read_file_text_utf8_f_svc_svc2(KStrView bytes) {
    bool is_bin = false;
    return file_text_from_bytes(bytes, is_bin);
}

} // namespace src_runtime_memory_mem_service

using namespace src_runtime_memory_mem_service;

namespace kimix::runtime::memory {

Err EVal(KStrView msg) {
    return Err{"validation_error", KStr(msg.data(), msg.size()), "{}"};
}
Err ENotFound(KStrView msg, KStrView mid) {
    KStr det = "{}";
    if (!mid.empty()) {
        yyjson_mut_doc *d = new_doc();
        yyjson_mut_val *o = mut_obj(d);
        obj_put(d, o, "memory_id", mut_str(d, mid));
        det = json_stringify_sorted(o);
        free_doc(d);
    }
    return Err{"not_found", KStr(msg.data(), msg.size()), det};
}
Err EPerm(KStrView msg) {
    return Err{"permission_denied", KStr(msg.data(), msg.size()), "{}"};
}
Err ELocked(KStrView mid, int64_t version) {
    yyjson_mut_doc *d = new_doc();
    yyjson_mut_val *o = mut_obj(d);
    obj_put(d, o, "memory_id", mut_str(d, mid));
    obj_put(d, o, "version", mut_int(d, version));
    KStr det = json_stringify_sorted(o);
    free_doc(d);
    return Err{"locked_memory", "Memory " + KStr(mid.data(), mid.size()) + " is locked by a human maintainer", det};
}
Err EConflict(KStrView mid, int64_t expected, int64_t current, const Row &cur_row) {
    yyjson_mut_doc *d = new_doc();
    yyjson_mut_val *o = mut_obj(d);
    obj_put(d, o, "memory_id", mut_str(d, mid));
    obj_put(d, o, "expected_version", mut_int(d, expected));
    obj_put(d, o, "current_version", mut_int(d, current));
    obj_put(d, o, "current_item", mem_row_to_mut(d, cur_row, true));
    KStr det = json_stringify_sorted(o);
    free_doc(d);
    return Err{"conflict", "Version conflict on " + KStr(mid.data(), mid.size()) + ": expected " + int_to_kstr(expected) + ", current " + int_to_kstr(current), det};
}

KStr hard_delete_token(const kimix::vector<KStr> &ids) {
    kimix::vector<KStr> sorted;
    for (const auto &x : ids) sorted.push_back(x);
    std::sort(sorted.begin(), sorted.end());
    KStr joined;
    bool first = true;
    for (const auto &s : sorted) {
        if (s.empty()) continue;
        if (!first) joined.push_back('\n');
        first = false;
        joined.append(s);
    }
    KStr canon = "repomem-delete-v1:" + joined;
    return "xxh128:" + xxh128_hex(canon);
}

MemoryService::MemoryService(KStrView work_dir, KStrView db_path, KStrView options_json) {
    // Parse options JSON.
    yyjson_doc *od = options_json.empty() ? nullptr : json_parse(options_json);
    if (od) {
        const yyjson_val *o = yyjson_doc_get_root(od);
        KStr a = obj_str(o, "actor", "agent:repomem");
        if (!a.empty()) actor = a;
        KStr ar = obj_str(o, "actor_role", "agent");
        if (!ar.empty()) actor_role = ar;
        allow_agent_hard_delete = obj_bool(o, "allow_agent_hard_delete", false);
        yyjson_doc_free(od);
    }

    // Hard Git-only gate FIRST — zero disk side effects on failure.
    auto pr = probe_git_repo(fs_path_from_utf8(work_dir));
    // NOTE: fs::path(char*) on Windows interprets narrow string in ANSI codepage; use run_git/probe with UTF-8 via u8path conversion helper.
    if (!pr.ok) {
        open_err_code = pr.err.code;
        open_err_msg = pr.err.message;
        open_err_details = pr.err.details_json;
        ready = false;
        return;
    }
    repo = pr.value;
    has_repo = true;
    work_dir_s = work_dir.data() ? KStr(work_dir.data(), work_dir.size()) : KStr();
    repo_id_s = repo.repo_id;
    branch_s = repo.branch;
    has_branch = repo.has_branch;
    head_sha = repo.head_sha;
    has_head_sha = repo.has_head_sha;
    worktree_id_s = repo.worktree_id;

    KStr target_db(db_path.data() ? db_path.data() : "", db_path.size());
    if (target_db.empty()) {
        auto dp = db_path_for_repo(repo);
        target_db.assign(path_utf8(dp).data());
    }
    db_path_s = target_db;
    // Create parent directory only AFTER git gate succeeded.
    fs::path db_p = fs_path_from_utf8(db_path_s);
#ifdef _WIN32
    // Use UTF-8 aware parent path from repo git_common_dir when using default path.
    if (target_db == path_utf8(db_path_for_repo(repo))) {
        db_p = db_path_for_repo(repo);
    }
#endif
    std::error_code ec;
    fs::create_directories(db_p.parent_path(), ec);

    KStr db_err;
    if (!db.open_db(db_path_s, db_err)) {
        open_err_msg = db_err;
        open_err_details = "{}";
        if (db_err.find("not a database") != KStr::npos || db_err.find("malformed") != KStr::npos || db_err.find("CORRUPT") != KStr::npos) {
            open_err_code = "corrupt_database";
        } else {
            open_err_code = "repomem_error";
        }
        db.close();
        ready = false;
        return;
    }

    // Stable repo_id handling (unborn nonce persisted in meta).
    KStr existing_rid;
    KStr final_rid = repo_id_s;
    if (db.get_meta("repo_id", existing_rid)) {
        if (final_rid == "repo_unborn_pending" && existing_rid.size() > 11 && existing_rid.substr(0, 12) == "repo_unborn_") {
            final_rid = existing_rid;
        }
    }
    if (final_rid == "repo_unborn_pending") {
        KStr gn = path_utf8(repo.git_common_dir.filename());
        KStr seed = gn + ":" + new_hex_id("nonce");
        final_rid = "repo_unborn_" + xxh128_hex(seed);
    }
    // Only the clone-local store can safely adopt provisional scopes.
    if (repo.has_head_sha && db_p.lexically_normal() == db_path_for_repo(repo).lexically_normal()) {
        auto old = db_exec(db.raw, "SELECT DISTINCT repo_scope FROM memories WHERE repo_scope GLOB 'repo_unborn_*'");
        if (!old.ok || !old.rows.empty()) {
            Tx tx(db.raw);
            bool ok = old.ok;
            for (const auto &r : old.rows) {
                Params ids{SqlVal::text(final_rid), SqlVal::text(cell_str(r, 0))};
                ok = ok && db_exec(db.raw, "UPDATE memories SET repo_scope = ? WHERE repo_scope = ?", ids).ok;
                for (const char *table : {"anchors", "snapshots", "impact_batches", "task_runs"})
                    ok = ok && db_exec(db.raw, KStr("UPDATE ") + table + " SET repo_id = ? WHERE repo_id = ?", ids).ok;
            }
            if (!ok || !tx.commit()) {
                tx.rollback();
                open_err_code = "repomem_error";
                open_err_msg = "Could not migrate pre-commit memory scopes";
                return;
            }
        }
    }
    db.set_meta("repo_id", final_rid);
    if (!db.get_meta("root_commit_sha", existing_rid) && repo.has_head_sha) {
        GitRunResult rr = run_git(repo.root, {"rev-list", "--max-parents=0", "HEAD"});
        if (rr.code == 0) {
            KStr all = rr.out;
            KStr first;
            for (size_t i = 0; i < all.size(); ++i) {
                if (all[i] == '\n' || all[i] == ' ') break;
                first.push_back(all[i]);
            }
            // Sort roots and take min: re-split properly below.
            kimix::vector<KStr> roots;
            size_t st = 0;
            for (size_t i = 0; i <= all.size(); ++i) {
                if (i == all.size() || all[i] == '\n' || all[i] == ' ') {
                    if (i > st) roots.push_back(all.substr(st, i - st));
                    st = i + 1;
                }
            }
            std::sort(roots.begin(), roots.end());
            if (!roots.empty()) db.set_meta("root_commit_sha", roots[0]);
            (void)first;
        }
    }
    repo.repo_id = final_rid;
    repo_id_s = final_rid;
    ready = true;
}

MemoryService::~MemoryService() {
    db.close();
}

KStr MemoryService::eff_actor(KStrView a) const {
    return a.empty() ? actor : KStr(a.data(), a.size());
}
KStr MemoryService::eff_role(KStrView r) const {
    return r.empty() ? actor_role : KStr(r.data(), r.size());
}

Res<Row> MemoryService::require_mem_row(KStrView mid) {
    Row r;
    if (!db.get_memory_row(mid, r)) {
        return Res<Row>{false, Row{}, ENotFound("Memory not found: " + KStr(mid.data(), mid.size()), mid)};
    }
    return ok_val(std::move(r));
}

Res<bool> MemoryService::check_access(const Row &row, KStrView role) {
    KStr er = eff_role(role);
    KStr mid = cell_str(row, 0);
    int64_t locked = cell_int(row, 12);
    int64_t ver = cell_int(row, 14);
    if (er == "agent" && locked == 1) {
        return Res<bool>{false, false, ELocked(mid, ver)};
    }
    return ok_val<bool>(true);
}

Res<bool> MemoryService::check_base_ver(const Row &row, bool has_bv, int64_t base_version, yyjson_mut_doc *doc) {
    int64_t cur_ver = cell_int(row, 14);
    if (has_bv && cur_ver != base_version) {
        KStr mid = cell_str(row, 0);
        (void)doc;
        return Res<bool>{false, false, EConflict(mid, base_version, cur_ver, row)};
    }
    return ok_val<bool>(true);
}

yyjson_mut_val *MemoryService::enrich_row_with_anchors(yyjson_mut_doc *doc, const Row &row, bool include_anchors) {
    yyjson_mut_val *obj = mem_row_to_mut(doc, row, true);
    if (include_anchors) {
        KStr mid = cell_str(row, 0);
        yyjson_mut_val *anchors = db.memory_anchors_arr(doc, mid, true);
        obj_put(doc, obj, "anchors", anchors);
    }
    return obj;
}

Res<SnapshotData> MemoryService::resolve_snapshot(KStrView rev) {
    KStr r = rev.empty() ? KStr("worktree") : KStr(rev.data(), rev.size());
    size_t a = 0, b = r.size();
    while (a < b && (r[a] == ' ' || r[a] == '\t' || r[a] == '\n' || r[a] == '\r')) ++a;
    while (b > a && (r[b - 1] == ' ' || r[b - 1] == '\t' || r[b - 1] == '\n' || r[b - 1] == '\r')) --b;
    r = r.substr(a, b - a);
    if (r.empty() || r == ".") r = "worktree";

    bool use_memo = in_call_;
    if (use_memo) {
        auto it = snap_memo_.find(r);
        if (it != snap_memo_.end()) return ok_val(it->second);
    }
    if (r == "worktree" || r == "WORKTREE") {
        SnapshotData s = snapshot_worktree(repo, true);
        if (s.snapshot_id.empty())
            return err_val<SnapshotData>("validation_error", "Worktree snapshot exceeds 2000 changed files");
        if (!db.upsert_snapshot(s, repo_id_s))
            return err_val<SnapshotData>("repomem_error", "Could not persist worktree snapshot");
        if (use_memo) snap_memo_[r] = s;
        return ok_val(std::move(s));
    }
    if (r.size() > 3 && r.substr(0, 3) == "ws:") {
        SnapshotData s;
        if (!db.get_snapshot_row(r, s)) {
            return Res<SnapshotData>{false, SnapshotData{}, Err{"not_found", "Worktree snapshot not found in DB: " + r, "{}"}};
        }
        return ok_val(std::move(s));
    }
    auto sr = resolve_commit_sha(repo.root, r);
    if (!sr.ok) return err_val<SnapshotData>(sr.err.code, sr.err.message, sr.err.details_json);
    SnapshotData s = commit_snapshot_for_sha(repo, sr.value);
    db.upsert_snapshot(s, repo_id_s);
    if (use_memo) snap_memo_[r] = s;
    return ok_val(std::move(s));
}

SnapshotData MemoryService::base_snapshot_for(KStrView vid) {
    SnapshotData out;
    KStr v(vid.data(), vid.size());
    if (db.get_snapshot_row(v, out)) return out;
    if (v.size() > 7 && v.substr(0, 7) == "commit:") {
        out.snapshot_id = v;
        out.kind = "commit";
        out.commit_sha = v.substr(7); out.has_commit_sha = true;
        out.base_commit_sha = out.commit_sha; out.has_base_commit_sha = true;
        out.branch = branch_s; out.has_branch = has_branch;
        out.worktree_id = worktree_id_s;
        out.tree_hash = "";
        return out;
    }
    out.snapshot_id = v;
    out.kind = "worktree";
    out.base_commit_sha = head_sha; out.has_base_commit_sha = has_head_sha;
    out.branch = branch_s; out.has_branch = has_branch;
    out.worktree_id = worktree_id_s;
    out.tree_hash = v.size() > 3 ? v.substr(3) : "";
    return out;
}

Res<kimix::vector<ChangedFile>> MemoryService::changed_files_at(const SnapshotData &base, const SnapshotData &target) {
    using Files = kimix::vector<ChangedFile>;
    if (base.snapshot_id == target.snapshot_id) return ok_val(Files{});
    auto overlay = db_exec(db.raw, "SELECT path FROM snapshot_files WHERE snapshot_id IN (?, ?)",
                           {SqlVal::text(base.snapshot_id), SqlVal::text(target.snapshot_id)});
    if (!overlay.ok) return err_val<Files>("repomem_error", overlay.err_msg);
    kimix::map<KStr, bool> paths;
    for (const auto &row : overlay.rows) paths[cell_str(row, 0)] = true;
    const auto &a = base.base_commit_sha, &b = target.base_commit_sha;
    Files files;
    if (!a.empty() && !b.empty() && a != b) {
        for (auto &f : changed_files_between(repo, a, b)) {
            if (paths.count(f.path) || (f.has_old_path && paths.count(f.old_path))) {
                paths[f.path] = true;
                if (f.has_old_path) paths[f.old_path] = true;
            } else files.push_back(std::move(f));
        }
    } else if (a.empty() != b.empty()) {
        auto tree = run_git(repo.root, {"ls-tree", "-rz", "--name-only", a.empty() ? b : a});
        if (tree.code != 0) return err_val<Files>("not_found", "Cannot read snapshot base tree");
        size_t start = 0;
        for (size_t i = 0; i < tree.out.size(); ++i) {
            if (tree.out[i] == '\0') {
                paths[tree.out.substr(start, i - start)] = true;
                start = i + 1;
            }
        }
    }
    // Compare raw bytes so distinct binary blobs cannot collapse to empty text.
    auto read = [&](const SnapshotData &snap, const KStr &path, KStr &data) {
        bool deleted = false;
        if (db.get_snapshot_file_blob(snap.snapshot_id, path, data, deleted)) return !deleted;
        if (!snap.has_base_commit_sha) return false;
        auto r = run_git(repo.root, {"cat-file", "blob", snap.base_commit_sha + ":" + path});
        data = std::move(r.out);
        return r.code == 0;
    };
    for (const auto &[path, _] : paths) {
        KStr before, after;
        bool was = read(base, path, before), now = read(target, path, after);
        if (was != now || (was && before != after))
            files.push_back({path, "", false, !was ? "A" : (!now ? "D" : "M")});
    }
    std::sort(files.begin(), files.end(), [](const ChangedFile &x, const ChangedFile &y) { return x.path < y.path; });
    return ok_val(std::move(files));
}

KStr MemoryService::file_text_at(const SnapshotData &snap, KStrView path, bool &found) {
    found = false;
    auto nr = normalize_repo_path(path, false);
    if (!nr.ok) return "";
    KStr norm = nr.value;
    if (snap.kind == "worktree") {
        KStr blob;
        bool deleted = false;
        if (db.get_snapshot_file_blob(snap.snapshot_id, norm, blob, deleted)) {
            found = !deleted;
            return deleted ? KStr() : read_file_text_utf8_f_svc_svc2(blob);
        }
        if (!snap.has_base_commit_sha) return "";
    }
    KStr sha = snap.kind == "worktree" ? snap.base_commit_sha : snap.commit_sha;
    KStr ckey = sha + "\n" + norm;
    auto it = commit_text_cache.find(ckey);
    if (it != commit_text_cache.end()) {
        found = true;
        return it->second;
    }
    if (commit_text_missing.count(ckey)) {
        found = false;
        return "";
    }
    bool ok_file = false;
    KStr txt = git_show_file(repo.root, sha, norm, ok_file);
    if (!ok_file) {
        commit_text_missing[ckey] = true;
        return "";
    }
    commit_text_cache[ckey] = txt;
    found = true;
    return txt;
}

Res<yyjson_mut_val *> MemoryService::make_anchor(yyjson_mut_doc *doc, const yyjson_val *spec, KStrView default_rev, KStrView explicit_id, KStr *out_warning) {
    if (out_warning) out_warning->clear();
    KStr kind = obj_str(spec, "kind", "range");
    if (kind != "range" && kind != "file" && kind != "path_glob" && kind != "symbol" && kind != "test_ref") {
        return Res<yyjson_mut_val *>{false, nullptr, EVal("Invalid anchor kind: " + kind)};
    }
    KStr raw_path = obj_str(spec, "path", "");
    KStr path;
    bool has_path = false;
    if (!raw_path.empty()) {
        auto np = normalize_repo_path(raw_path, kind == "path_glob");
        if (!np.ok) return Res<yyjson_mut_val *>{false, nullptr, np.err};
        path = np.value;
        has_path = true;
    }
    if (kind != "path_glob" && !has_path) {
        return Res<yyjson_mut_val *>{false, nullptr, EVal("Anchor kind " + kind + " requires a non-empty path")};
    }
    KStr watch = obj_str(spec, "watch_scope", kind == "path_glob" ? "path_glob" : (kind == "file" ? "file" : "range"));
    if (watch != "range" && watch != "signature" && watch != "file" && watch != "path_glob") {
        return Res<yyjson_mut_val *>{false, nullptr, EVal("Invalid watch_scope: " + watch)};
    }

    const yyjson_val *sl_v = obj_get(spec, "start_line");
    const yyjson_val *el_v = obj_get(spec, "end_line");
    bool has_s = sl_v && yyjson_is_int(sl_v);
    bool has_e = el_v && yyjson_is_int(el_v);
    int64_t s_l = has_s ? yyjson_get_sint(sl_v) : 0;
    int64_t e_l = has_e ? yyjson_get_sint(el_v) : 0;

    KStr target_rev = obj_str(spec, "rev", default_rev.empty() ? "worktree" : default_rev);
    if (target_rev.empty()) target_rev = "worktree";
    auto snap_r = resolve_snapshot(target_rev);
    if (!snap_r.ok) return Res<yyjson_mut_val *>{false, nullptr, snap_r.err};
    SnapshotData snap = snap_r.value;

    KStr full_text;
    bool file_found = false;
    if (has_path && kind != "path_glob") {
        full_text = file_text_at(snap, path, file_found);
    }

    KStr bound_blob, bound_range, bound_norm, bound_sig, excerpt;
    bool has_blob = false, has_range = false, has_norm = false;
    if (kind == "range" || kind == "symbol" || (has_s && has_e && kind != "file")) {
        if (kind != "symbol" && !file_found) {
            return Res<yyjson_mut_val *>{false, nullptr, EVal("Cannot anchor range on missing file: " + path)};
        }
        if (!has_s || !has_e) {
            return Res<yyjson_mut_val *>{false, nullptr, EVal("range anchor requires integer start_line and end_line")};
        }
        if (s_l < 1 || e_l < s_l) {
            return Res<yyjson_mut_val *>{false, nullptr, EVal("Invalid anchor line span [" + int_to_kstr(s_l) + ", " + int_to_kstr(e_l) + "]")};
        }
        if (file_found) {
            auto lines = split_lines(full_text);
            int64_t n_lines = static_cast<int64_t>(lines.size());
            if (s_l > n_lines) {
                return Res<yyjson_mut_val *>{false, nullptr, EVal("start_line exceeds file line count for " + path)};
            }
            if (e_l > n_lines) e_l = n_lines;
            bound_blob = blob_hash(full_text); has_blob = true;
            auto rr = range_hash(full_text, s_l, e_l);
            if (rr.ok) { bound_range = rr.value; has_range = true; }
            auto nh = norm_hash(full_text, s_l, e_l);
            if (nh.ok) { bound_norm = nh.value; has_norm = true; }
            int64_t cap_end = e_l < n_lines ? e_l : n_lines;
            for (int64_t i = s_l; i <= cap_end && i <= static_cast<int64_t>(lines.size()); ++i) {
                if (i > s_l) excerpt.push_back('\n');
                excerpt.append(lines[static_cast<size_t>(i - 1)]);
            }
            if (excerpt.size() > 4096) excerpt = excerpt.substr(0, 4096);
        }
    } else {
        if (file_found) {
            bound_blob = blob_hash(full_text); has_blob = true;
            auto lines = split_lines(full_text);
            int64_t n_lines = lines.empty() ? 1 : static_cast<int64_t>(lines.size());
            auto nh = norm_hash(full_text, 1, n_lines);
            if (nh.ok) { bound_norm = nh.value; has_norm = true; }
            excerpt = full_text.substr(0, full_text.size() < 4096 ? full_text.size() : 4096);
        }
    }
    if (watch == "signature") {
        if (out_warning) *out_warning = "signature_scope_requires_adapter";
    }

    KStr aid = explicit_id.empty() ? obj_str(spec, "id", "") : KStr(explicit_id.data(), explicit_id.size());
    if (aid.empty()) aid = new_hex_id("anc");

    yyjson_mut_val *row = mut_obj(doc);
    obj_put(doc, row, "id", mut_str(doc, aid));
    obj_put(doc, row, "repo_id", mut_str(doc, repo_id_s));
    obj_put(doc, row, "kind", mut_str(doc, kind));
    obj_put(doc, row, "path", has_path ? mut_str(doc, path) : yyjson_mut_null(doc));
    obj_put(doc, row, "start_line", has_s ? mut_int(doc, s_l) : yyjson_mut_null(doc));
    obj_put(doc, row, "end_line", has_e ? mut_int(doc, e_l) : yyjson_mut_null(doc));
    const yyjson_val *bs_v = obj_get(spec, "byte_start");
    const yyjson_val *be_v = obj_get(spec, "byte_end");
    const yyjson_val *sk_v = obj_get(spec, "symbol_key");
    obj_put(doc, row, "byte_start", (bs_v && yyjson_is_int(bs_v)) ? mut_int(doc, yyjson_get_sint(bs_v)) : yyjson_mut_null(doc));
    obj_put(doc, row, "byte_end", (be_v && yyjson_is_int(be_v)) ? mut_int(doc, yyjson_get_sint(be_v)) : yyjson_mut_null(doc));
    obj_put(doc, row, "symbol_key", (sk_v && yyjson_is_str(sk_v)) ? mut_str(doc, val_str(sk_v)) : yyjson_mut_null(doc));
    obj_put(doc, row, "watch_scope", mut_str(doc, watch));
    obj_put(doc, row, "verified_rev_id", mut_str(doc, snap.snapshot_id));
    obj_put(doc, row, "bound_blob_hash", has_blob ? mut_str(doc, bound_blob) : yyjson_mut_null(doc));
    obj_put(doc, row, "bound_range_hash", has_range ? mut_str(doc, bound_range) : yyjson_mut_null(doc));
    obj_put(doc, row, "bound_norm_hash", has_norm ? mut_str(doc, bound_norm) : yyjson_mut_null(doc));
    obj_put(doc, row, "bound_sig_hash", yyjson_mut_null(doc));
    obj_put(doc, row, "code_excerpt_at_verified", mut_str(doc, excerpt));
    obj_put(doc, row, "version", mut_int(doc, 1));
    return ok_val<yyjson_mut_val *>(row);
}

KStr MemoryService::call(KStrView method, KStrView params_json) {
    snap_memo_.clear();
    neg_sig_cache_.clear();
    anchor_arr_memo_.clear();
    if (method != "search" && method != "reverse_lookup" && method != "evaluate_change" &&
        method != "get" && method != "status" && method != "init" && method != "tx_begin" &&
        method != "tx_commit" && method != "tx_rollback") {
        obs_json_cache_.clear();
    }
    in_call_ = true;
    if (closed_) { in_call_ = false;
        return json_envelope_err(Err{"repomem_error", "Memory service is closed", "{}"});
    }
    yyjson_doc *pd = params_json.empty() ? nullptr : json_parse(params_json);
    const yyjson_val *p = pd ? yyjson_doc_get_root(pd) : nullptr;
    if (p && !yyjson_is_obj(p)) p = nullptr;

    // Method names allowed before ready check: none (even close is harmless after init).
    if (!ready) {
        in_call_ = false;
        if (pd) yyjson_doc_free(pd);
        Err e{open_err_code.empty() ? "repomem_error" : open_err_code, open_err_msg, open_err_details};
        return json_envelope_err(e);
    }

    yyjson_mut_doc *doc = new_doc();
    Res<yyjson_mut_val *> r;
    bool known = true;
    if (method == "init") r = m_init(doc, p);
    else if (method == "status") r = m_status(doc, p);
    else if (method == "close") r = m_close(doc, p);
    else if (method == "tx_begin") r = m_tx_begin(doc, p);
    else if (method == "tx_commit") r = m_tx_commit(doc, p);
    else if (method == "tx_rollback") r = m_tx_rollback(doc, p);
    else if (method == "add") r = m_add(doc, p);
    else if (method == "get") r = m_get(doc, p);
    else if (method == "patch") r = m_patch(doc, p);
    else if (method == "archive") r = m_archive(doc, p);
    else if (method == "restore") r = m_restore(doc, p);
    else if (method == "delete_preview") r = m_delete_preview(doc, p);
    else if (method == "delete") r = m_delete(doc, p);
    else if (method == "purge_history") r = m_purge_history(doc, p);
    else if (method == "link") r = m_link(doc, p);
    else if (method == "unlink") r = m_unlink(doc, p);
    else if (method == "keep") r = m_keep(doc, p);
    else if (method == "verify") r = m_verify(doc, p);
    else if (method == "rebind") r = m_rebind(doc, p);
    else if (method == "supersede") r = m_supersede(doc, p);
    else if (method == "feedback") r = m_feedback(doc, p);
    else if (method == "related") r = m_related(doc, p);
    else if (method == "history") r = m_history(doc, p);
    else if (method == "diff") r = m_diff(doc, p);
    else if (method == "rollback") r = m_rollback(doc, p);
    else if (method == "rebuild_fts") r = m_rebuild_fts(doc, p);
    else if (method == "gc_obs") r = m_gc_obs(doc, p);
    else if (method == "record_task_run") r = m_record_task_run(doc, p);
    else if (method == "get_task_run") r = m_get_task_run(doc, p);
    else if (method == "export_jsonl") r = m_export_jsonl(doc, p);
    else if (method == "export_markdown") r = m_export_markdown(doc, p);
    else if (method == "import_records") r = m_import_records(doc, p);
    else if (method == "reverse_lookup") r = m_reverse_lookup(doc, p);
    else if (method == "search") r = m_search(doc, p);
    else if (method == "evaluate_change") r = m_evaluate_change(doc, p);
    else if (method == "resolve_impacts") r = m_resolve_impacts(doc, p);
    else { known = false; }

    KStr out;
    if (!known) {
        out = json_envelope_err(Err{"validation_error", "Unknown RepoMem method: " + KStr(method.data(), method.size()), "{}"});
    } else if (r.ok) {
        KStr data = json_stringify(r.value);
        out = json_envelope_ok(data);
    } else {
        out = json_envelope_err(r.err);
    }
    free_doc(doc);
    if (pd) yyjson_doc_free(pd);
    in_call_ = false;
    return out;
}

Res<yyjson_mut_val *> MemoryService::m_init(yyjson_mut_doc *doc, const yyjson_val *p) {
    (void)p;
    return m_status(doc, nullptr);
}

Res<yyjson_mut_val *> MemoryService::m_status(yyjson_mut_doc *doc, const yyjson_val *p) {
    (void)p;
    yyjson_mut_val *o = mut_obj(doc);
    obj_put(doc, o, "repo_id", mut_str(doc, repo_id_s));
    obj_put(doc, o, "root", mut_str(doc, path_utf8(repo.root)));
    obj_put(doc, o, "git_common_dir", mut_str(doc, path_utf8(repo.git_common_dir)));
    obj_put(doc, o, "db_path", mut_str(doc, db_path_s));
    obj_put(doc, o, "branch", has_branch ? mut_str(doc, branch_s) : yyjson_mut_null(doc));
    obj_put(doc, o, "head_sha", has_head_sha ? mut_str(doc, head_sha) : yyjson_mut_null(doc));
    obj_put(doc, o, "worktree_id", mut_str(doc, worktree_id_s));
    obj_put(doc, o, "backend", mut_str(doc, "cpp"));
    obj_put(doc, o, "native_active", mut_bool(doc, true));
    obj_put(doc, o, "schema_version", mut_int(doc, 1));
    return ok_val<yyjson_mut_val *>(o);
}

Res<yyjson_mut_val *> MemoryService::m_tx_begin(yyjson_mut_doc *doc, const yyjson_val *p) {
    (void)p;
    if (batch_depth_ == 0) {
        batch_tx_ = std::make_unique<Tx>(db.raw);
        if (!batch_tx_->ok()) {
            batch_tx_.reset();
            return err_val<yyjson_mut_val *>("repomem_error", "Failed to BEGIN IMMEDIATE transaction");
        }
    }
    ++batch_depth_;
    yyjson_mut_val *o = mut_obj(doc);
    obj_put(doc, o, "depth", mut_int(doc, batch_depth_));
    return ok_val<yyjson_mut_val *>(o);
}

Res<yyjson_mut_val *> MemoryService::m_tx_commit(yyjson_mut_doc *doc, const yyjson_val *p) {
    (void)p;
    if (batch_depth_ <= 0) return err_val<yyjson_mut_val *>("repomem_error", "No active batch transaction");
    --batch_depth_;
    if (batch_depth_ == 0) {
        bool okc = batch_tx_ && batch_tx_->commit();
        batch_tx_.reset();
        if (!okc) return err_val<yyjson_mut_val *>("repomem_error", "COMMIT failed");
    }
    yyjson_mut_val *o = mut_obj(doc);
    obj_put(doc, o, "committed", mut_bool(doc, batch_depth_ == 0));
    return ok_val<yyjson_mut_val *>(o);
}

Res<yyjson_mut_val *> MemoryService::m_tx_rollback(yyjson_mut_doc *doc, const yyjson_val *p) {
    (void)p;
    if (batch_tx_) batch_tx_->rollback();
    batch_tx_.reset();
    batch_depth_ = 0;
    yyjson_mut_val *o = mut_obj(doc);
    obj_put(doc, o, "rolled_back", mut_bool(doc, true));
    return ok_val<yyjson_mut_val *>(o);
}

Res<yyjson_mut_val *> MemoryService::m_close(yyjson_mut_doc *doc, const yyjson_val *p) {
    (void)p;
    if (batch_tx_) { batch_tx_->rollback(); batch_tx_.reset(); }
    batch_depth_ = 0;
    db.close();
    closed_ = true;
    yyjson_mut_val *o = mut_obj(doc);
    obj_put(doc, o, "closed", mut_bool(doc, true));
    return ok_val<yyjson_mut_val *>(o);
}

} // namespace kimix::runtime::memory
