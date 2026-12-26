// mem_ops_extra.cpp — Audit/graph/history/task-run/export-import methods for MemoryService.

#include <runtime/memory/mem_service.h>
#include <runtime/memory/mem_redact.h>
#include <runtime/memory/mem_hash.h>
#include <runtime/memory/mem_paths.h>

#include <cstring>

namespace src_runtime_memory_mem_ops_extra {
using namespace kimix::runtime::memory;

static KStr m_str_f_ext_ext2(yyjson_mut_val *o, KStrView key, KStrView def = "") {
    if (!o) return KStr(def.data(), def.size());
    yyjson_mut_val *v = yyjson_mut_obj_getn(o, key.data(), key.size());
    if (!v || yyjson_mut_is_null(v) || !yyjson_mut_is_str(v)) return KStr(def.data(), def.size());
    const char *s = yyjson_mut_get_str(v);
    return KStr(s ? s : "", yyjson_mut_get_len(v));
}
static int64_t m_int_f_ext_ext2(yyjson_mut_val *o, KStrView key, int64_t def = 0) {
    if (!o) return def;
    yyjson_mut_val *v = yyjson_mut_obj_getn(o, key.data(), key.size());
    if (!v || yyjson_mut_is_null(v)) return def;
    return yyjson_mut_get_sint(v);
}
static double m_real_f_ext_ext2(yyjson_mut_val *o, KStrView key, double def = 0.0) {
    if (!o) return def;
    yyjson_mut_val *v = yyjson_mut_obj_getn(o, key.data(), key.size());
    if (!v || yyjson_mut_is_null(v)) return def;
    return yyjson_mut_get_real(v);
}
static yyjson_mut_val *mclone_ext2(yyjson_mut_doc *dst, const yyjson_mut_val *src) {
    if (!src) return yyjson_mut_null(dst);
    KStr s = json_stringify(const_cast<yyjson_mut_val *>(src));
    yyjson_doc *d = json_parse(s);
    yyjson_mut_val *out = d ? clone_to_mut(dst, yyjson_doc_get_root(d)) : yyjson_mut_null(dst);
    if (d) yyjson_doc_free(d);
    return out;
}
static yyjson_mut_val *mut_or_null_ext2(yyjson_mut_doc *dst, yyjson_mut_val *src) {
    return src ? mclone_ext2(dst, src) : yyjson_mut_null(dst);
}
static yyjson_mut_val *links_arr_ext2(yyjson_mut_doc *doc, sqlite3 *raw, KStrView mid) {
    yyjson_mut_val *arr = mut_arr(doc);
    auto qr = db_exec(raw,
        "SELECT src_id, dst_id, rel, weight, created_at FROM memory_links WHERE src_id = ? OR dst_id = ? ORDER BY src_id, dst_id, rel",
        {SqlVal::text(KStr(mid.data(), mid.size())), SqlVal::text(KStr(mid.data(), mid.size()))});
    if (qr.ok) {
        for (const auto &r : qr.rows) {
            yyjson_mut_val *o = mut_obj(doc);
            obj_put(doc, o, "src_id", mut_str(doc, cell_str(r, 0)));
            obj_put(doc, o, "dst_id", mut_str(doc, cell_str(r, 1)));
            obj_put(doc, o, "rel", mut_str(doc, cell_str(r, 2)));
            obj_put(doc, o, "weight", mut_real(doc, cell_real(r, 3)));
            obj_put(doc, o, "created_at", mut_str(doc, cell_str(r, 4)));
            arr_push(doc, arr, o);
        }
    }
    return arr;
}

struct ImportRecord {
    KStr id;
    KStr kind;
    const yyjson_val *record;
    yyjson_mut_val *fields;
    int64_t base_version;
};

static bool restore_imported_anchors(MemoryService &s, const ImportRecord &item) {
    auto *anchors = obj_get(item.record, "anchors");
    if (!yyjson_is_arr(anchors)) return true;
    size_t idx, max;
    yyjson_val *link;
    yyjson_arr_foreach(anchors, idx, max, link) {
        auto *a = obj_get(link, "anchor");
        auto path = normalize_repo_path(obj_str(a, "path", ""), obj_str(a, "kind", "") == "path_glob");
        if (!path.ok) return false;
        KStr cols, qs, match;
        Params ps;
        for (size_t c = 0; c < 17; ++c) {
            if (c) { cols += ","; qs += ","; match += " AND "; }
            cols += kAncCols[c];
            qs += "?";
            match += kAncCols[c];
            match += " IS ?";
            auto *cv = obj_get(a, kAncCols[c]);
            if (c == 1) ps.push_back(SqlVal::text(s.repo_id_s));
            else if (c == 3) ps.push_back(SqlVal::text(path.value));
            else if (!cv || yyjson_is_null(cv)) ps.push_back(SqlVal::null());
            else if ((c >= 4 && c <= 7) || c == 16) ps.push_back(SqlVal::integer(yyjson_get_sint(cv)));
            else ps.push_back(SqlVal::text(val_str(cv)));
        }
        // A shared ID is safe to reuse only for the same exported anchor.
        auto put = db_exec(s.db.raw, "INSERT INTO anchors (" + cols + ") VALUES (" + qs + ") ON CONFLICT(id) DO NOTHING", ps);
        if (!put.ok || db_exec(s.db.raw, "SELECT 1 FROM anchors WHERE " + match, ps).rows.empty()) return false;
        auto linked = db_exec(s.db.raw,
            "INSERT INTO memory_anchors (memory_id, anchor_id, rel, role, strength, weight) VALUES (?, ?, ?, ?, ?, ?)",
            {SqlVal::text(item.id), SqlVal::text(obj_str(a, "id", "")), SqlVal::text(obj_str(link, "rel", "applies_to")),
             SqlVal::text(obj_str(link, "role", "primary")), SqlVal::text(obj_str(link, "strength", "explicit")),
             SqlVal::real(obj_real(link, "weight", 1.0))});
        if (!linked.ok) return false;
    }
    return s.db.sync_fts(item.id);
}

static Res<yyjson_mut_val *> apply_import(MemoryService &s, yyjson_mut_doc *doc,
                                         const kimix::vector<ImportRecord> &items, const KStr &actor) {
    bool detached = false;
    for (const auto &item : items) {
        if (item.base_version && obj_has(item.record, "anchors")) {
            if (!db_exec(s.db.raw, "DELETE FROM memory_anchors WHERE memory_id = ?", {SqlVal::text(item.id)}).ok)
                return err_val<yyjson_mut_val *>("repomem_error", "Could not detach imported anchors");
            detached = true;
        }
    }
    if (detached && !db_exec(s.db.raw, "DELETE FROM anchors WHERE id NOT IN (SELECT anchor_id FROM memory_anchors)").ok)
        return err_val<yyjson_mut_val *>("repomem_error", "Could not remove orphan anchors");

    auto *imported = mut_arr(doc);
    for (const auto &item : items) {
        auto *m = obj_get(item.record, "memory");
        if (!m) m = item.record;
        auto *params = item.base_version ? mut_obj(doc) : item.fields;
        obj_put(doc, params, "id", mut_str(doc, item.id));
        obj_put(doc, params, "actor", mut_str(doc, actor));
        if (item.base_version) {
            obj_put(doc, params, "base_version", mut_int(doc, item.base_version));
            obj_put(doc, params, "changes", item.fields);
            obj_put(doc, params, "reason", mut_str(doc, "Import update"));
        } else {
            obj_put(doc, params, "kind", mut_str(doc, item.kind));
            obj_put(doc, params, "created_by", mut_str(doc, obj_str(m, "created_by", actor)));
            obj_put(doc, params, "dedupe", mut_str(doc, "off"));
        }
        auto *p = json_parse(json_stringify(params));
        if (!p) return err_val<yyjson_mut_val *>("validation_error", "Invalid imported fields");
        auto result = item.base_version ? s.m_patch(doc, yyjson_doc_get_root(p)) : s.m_add(doc, yyjson_doc_get_root(p));
        yyjson_doc_free(p);
        if (!result.ok) return result;
        if (!item.base_version) {
            auto created = obj_str(m, "created_at", ""), updated = obj_str(m, "updated_at", "");
            if ((!created.empty() || !updated.empty()) && !db_exec(s.db.raw,
                "UPDATE memories SET created_at = COALESCE(?, created_at), updated_at = COALESCE(?, updated_at) WHERE id = ?",
                {created.empty() ? SqlVal::null() : SqlVal::text(created),
                 updated.empty() ? SqlVal::null() : SqlVal::text(updated), SqlVal::text(item.id)}).ok)
                return err_val<yyjson_mut_val *>("repomem_error", "Failed to restore timestamps");
        }
        if (!restore_imported_anchors(s, item))
            return err_val<yyjson_mut_val *>("validation_error", "Invalid or conflicting imported anchor");
        arr_push(doc, imported, mut_str(doc, item.id));
    }
    // Both endpoints export an edge. Only an imported source can write it,
    // and only after every referenced destination has been created.
    for (const auto &item : items) {
        auto *links = obj_get(item.record, "links");
        if (!yyjson_is_arr(links)) continue;
        size_t idx, max;
        yyjson_val *link;
        yyjson_arr_foreach(links, idx, max, link) {
            if (obj_str(link, "src_id", "") != item.id) continue;
            auto insert = db_exec(s.db.raw,
                "INSERT INTO memory_links (src_id, dst_id, rel, weight, created_at) "
                "SELECT ?1, ?2, ?3, ?4, ?5 WHERE EXISTS (SELECT 1 FROM memories WHERE id = ?2) "
                "ON CONFLICT(src_id, dst_id, rel) DO UPDATE SET weight = excluded.weight",
                {SqlVal::text(item.id), SqlVal::text(obj_str(link, "dst_id", "")), SqlVal::text(obj_str(link, "rel", "")),
                 SqlVal::real(obj_real(link, "weight", 1.0)), SqlVal::text(obj_str(link, "created_at", now_iso()))});
            if (!insert.ok) return err_val<yyjson_mut_val *>("validation_error", "Invalid imported link");
        }
    }
    return ok_val(imported);
}

static Res<yyjson_mut_val *> export_generic_f_ext_ext2(MemoryService &s, yyjson_mut_doc *doc, const yyjson_val *p, bool markdown) {
    // Gather target ids sorted by id.
    kimix::vector<KStr> mid_list;
    const yyjson_val *ids_v = obj_get(p, "ids");
    if (ids_v && yyjson_is_arr(ids_v)) {
        size_t i = 0, m = 0; yyjson_val *it = nullptr;
        yyjson_arr_foreach(ids_v, i, m, it) mid_list.push_back(py_scalar_str(it));
        std::sort(mid_list.begin(), mid_list.end());
        mid_list.erase(std::unique(mid_list.begin(), mid_list.end()), mid_list.end());
    } else {
        const yyjson_val *life_v = obj_get(p, "lifecycles");
        KStr sql = "SELECT id FROM memories";
        Params ps;
        if (life_v && yyjson_is_arr(life_v)) {
            size_t n = yyjson_arr_size(life_v);
            if (n == 0) { mid_list.clear(); }
            else {
                sql.append(" WHERE lifecycle IN (");
                for (size_t k = 0; k < n; ++k) { if (k) sql.push_back(','); sql.push_back('?'); ps.push_back(SqlVal::text(val_str(yyjson_arr_get(life_v, k)))); }
                sql.append(") ORDER BY id");
            }
        } else sql.append(" ORDER BY id");
        auto qr = db_exec(s.db.raw, sql, ps);
        if (qr.ok) for (const auto &r : qr.rows) mid_list.push_back(cell_str(r, 0));
    }

    yyjson_mut_val *docs = mut_arr(doc); // strings in doc
    for (const auto &mid : mid_list) {
        Row row;
        if (!s.db.get_memory_row(mid, row)) continue;
        // Build rec in a temporary doc for clean serialization.
        yyjson_mut_doc *rd = new_doc();
        yyjson_mut_val *rec = mut_obj(rd);
        obj_put(rd, rec, "schema_version", mut_int(rd, 1));
        obj_put(rd, rec, "type", mut_str(rd, "memory"));
        yyjson_mut_val *mrow = mem_row_to_mut(rd, row, false);
        obj_put(rd, rec, "memory", mrow);

        // Export anchors with link meta.
        yyjson_mut_val *anchors = mut_arr(rd);
        auto cur = db_exec(s.db.raw,
            "SELECT l.rel, l.role, l.strength, l.weight, "
            "a.id, a.repo_id, a.kind, a.path, a.start_line, a.end_line, a.byte_start, a.byte_end, "
            "a.symbol_key, a.watch_scope, a.verified_rev_id, a.bound_blob_hash, a.bound_range_hash, "
            "a.bound_norm_hash, a.bound_sig_hash, a.code_excerpt_at_verified, a.version "
            "FROM memory_anchors l JOIN anchors a ON a.id = l.anchor_id WHERE l.memory_id = ? "
            "ORDER BY a.id, l.rel, l.role",
            {SqlVal::text(mid)});
        if (cur.ok) {
            for (const auto &r : cur.rows) {
                yyjson_mut_val *wrap = mut_obj(rd);
                obj_put(rd, wrap, "rel", mut_str(rd, cell_str(r, 0)));
                obj_put(rd, wrap, "role", mut_str(rd, cell_str(r, 1)));
                obj_put(rd, wrap, "strength", mut_str(rd, cell_str(r, 2)));
                obj_put(rd, wrap, "weight", mut_real(rd, cell_real(r, 3)));
                Row arow(r.begin() + 4, r.end());
                obj_put(rd, wrap, "anchor", anchor_row_to_mut(rd, arow));
                arr_push(rd, anchors, wrap);
            }
        }
        obj_put(rd, rec, "anchors", anchors);
        obj_put(rd, rec, "links", links_arr_ext2(rd, s.db.raw, mid));
        KStr rec_json = json_stringify_sorted(rec);
        free_doc(rd);

        KStr piece;
        if (!markdown) {
            piece = rec_json;
        } else {
            yyjson_mut_doc *fd = new_doc();
            yyjson_mut_val *fm = mut_obj(fd);
            obj_put(fd, fm, "schema_version", mut_int(fd, 1));
            obj_put(fd, fm, "type", mut_str(fd, "memory"));
            obj_put(fd, fm, "id", mut_str(fd, cell_str(row, 0)));
            obj_put(fd, fm, "kind", mut_str(fd, cell_str(row, 3)));
            obj_put(fd, fm, "lifecycle", mut_str(fd, cell_str(row, 9)));
            obj_put(fd, fm, "trust_level", mut_str(fd, cell_str(row, 11)));
            obj_put(fd, fm, "version", mut_int(fd, cell_int(row, 14)));
            obj_put(fd, fm, "record_json", mut_str(fd, rec_json));
            KStr fm_json = json_stringify_sorted(fm);
            free_doc(fd);
            KStr body_canon;
            {
                yyjson_doc *bd = json_parse(cell_str(row, 6));
                if (bd) {
                    yyjson_mut_doc *td = new_doc();
                    yyjson_mut_val *tm = clone_to_mut(td, yyjson_doc_get_root(bd));
                    body_canon = json_stringify_sorted(tm);
                    free_doc(td);
                    yyjson_doc_free(bd);
                }
            }
            piece = "---\n" + fm_json + "\n---\n\n# " + cell_str(row, 4) + "\n\n```json repomem-body\n" + body_canon + "\n```\n";
        }
        arr_push(doc, docs, mut_str(doc, piece));
    }

    KStr text;
    size_t n = yyjson_mut_arr_size(docs);
    for (size_t i = 0; i < n; ++i) {
        if (i) text.append(markdown ? "\n---\n\n" : "\n");
        yyjson_mut_val *item = yyjson_mut_arr_get(docs, i);
        text.append(yyjson_mut_get_str(item), yyjson_mut_get_len(item));
    }
    if (n > 0) text.push_back('\n');
    yyjson_mut_val *out = mut_obj(doc);
    obj_put(doc, out, "text", mut_str(doc, text));
    return ok_val<yyjson_mut_val *>(out);
}

} // namespace src_runtime_memory_mem_ops_extra

using namespace src_runtime_memory_mem_ops_extra;

namespace kimix::runtime::memory {

Res<yyjson_mut_val *> MemoryService::m_feedback(yyjson_mut_doc *doc, const yyjson_val *p) {
    KStr mid = obj_str(p, "memory_id", "");
    KStr sig = obj_str(p, "signal", "");
    KStr tid = obj_str(p, "task_id", "");
    KStr note = redact_secrets(obj_str(p, "note", ""));
    KStr ea = eff_actor(obj_str(p, "actor", ""));
    const char *valid_sigs[] = {"helpful", "misleading", "irrelevant", "test_failed"};
    bool ok_sig = false;
    for (const char *vs : valid_sigs) if (sig == vs) ok_sig = true;
    if (!ok_sig) return err_val<yyjson_mut_val *>("validation_error", "Invalid feedback signal: '" + sig + "'");

    Tx tx(db.raw);
    auto rr = require_mem_row(mid);
    if (!rr.ok) { tx.rollback(); return err_val<yyjson_mut_val *>(rr.err.code, rr.err.message, rr.err.details_json); }
    if (ea == "agent:distill" && !tid.empty()) {
        auto prior = db_exec(db.raw, "SELECT id FROM memory_feedback WHERE memory_id = ? AND task_id = ? AND signal = ? AND actor = ?",
                             {SqlVal::text(mid), SqlVal::text(tid), SqlVal::text(sig), SqlVal::text(ea)});
        if (!prior.ok) return err_val<yyjson_mut_val *>("repomem_error", prior.err_msg);
        if (!prior.rows.empty()) {
            auto *out = mut_obj(doc);
            obj_put(doc, out, "id", mut_int(doc, cell_int(prior.rows[0], 0)));
            obj_put(doc, out, "memory_id", mut_str(doc, mid));
            obj_put(doc, out, "signal", mut_str(doc, sig));
            if (!tx.commit()) return err_val<yyjson_mut_val *>("repomem_error", "Feedback commit failed");
            return ok_val(out);
        }
    }
    auto ins = db_exec(db.raw,
        "INSERT INTO memory_feedback (memory_id, task_id, signal, note, actor, created_at) VALUES (?, ?, ?, ?, ?, ?)",
        {SqlVal::text(mid), tid.empty() ? SqlVal::null() : SqlVal::text(tid), SqlVal::text(sig),
         SqlVal::text(note), SqlVal::text(ea), SqlVal::text(now_iso())});
    if (!tx.commit() || !ins.ok) return err_val<yyjson_mut_val *>("repomem_error", "feedback insert failed");
    yyjson_mut_val *out = mut_obj(doc);
    obj_put(doc, out, "id", mut_int(doc, ins.last_rowid));
    obj_put(doc, out, "memory_id", mut_str(doc, mid));
    obj_put(doc, out, "signal", mut_str(doc, sig));
    return ok_val<yyjson_mut_val *>(out);
}

Res<yyjson_mut_val *> MemoryService::m_related(yyjson_mut_doc *doc, const yyjson_val *p) {
    KStr start_id = obj_str(p, "id", "");
    int64_t depth = obj_int(p, "depth", 2);
    if (depth < 0) depth = 0;
    if (depth > 8) depth = 8;
    auto rr = require_mem_row(start_id);
    if (!rr.ok) return err_val<yyjson_mut_val *>(rr.err.code, rr.err.message, rr.err.details_json);

    const yyjson_val *rels_v = obj_get(p, "rels");
    bool has_rels = rels_v && yyjson_is_arr(rels_v) && yyjson_arr_size(rels_v) > 0;
    KStr rel_filter = "";
    Params params = {SqlVal::text(start_id), SqlVal::integer(depth)};
    if (has_rels) {
        rel_filter = " AND l.rel IN (";
        size_t i = 0, m = 0; yyjson_val *it = nullptr; bool first = true;
        yyjson_arr_foreach(rels_v, i, m, it) {
            if (!first) rel_filter.push_back(',');
            first = false;
            rel_filter.push_back('?');
            params.push_back(SqlVal::text(val_str(it)));
        }
        rel_filter.push_back(')');
    }
    params.push_back(SqlVal::text(start_id));
    KStr sql = "WITH RECURSIVE walk(id, depth) AS (SELECT ?, 0 UNION SELECT CASE WHEN l.src_id = w.id THEN l.dst_id ELSE l.src_id END, w.depth + 1 FROM walk w JOIN memory_links l ON (l.src_id = w.id OR l.dst_id = w.id) WHERE w.depth < ?" +
               rel_filter + ") SELECT DISTINCT id FROM walk WHERE id != ?";
    auto qr = db_exec(db.raw, sql, params);
    kimix::vector<KStr> node_ids;
    if (qr.ok) for (const auto &r : qr.rows) node_ids.push_back(cell_str(r, 0));
    std::sort(node_ids.begin(), node_ids.end());

    yyjson_mut_val *nodes = mut_arr(doc);
    for (const auto &nid : node_ids) {
        Row r;
        if (db.get_memory_row(nid, r)) arr_push(doc, nodes, mem_row_to_mut(doc, r, true));
    }
    // Edges among start_id + node_ids sorted by (src_id, dst_id, rel).
    kimix::vector<KStr> all_ids = {start_id};
    for (const auto &nid : node_ids) all_ids.push_back(nid);
    yyjson_mut_val *edges = mut_arr(doc);
    if (!all_ids.empty()) {
        KStr ph1, ph2;
        Params ep;
        for (size_t i = 0; i < all_ids.size(); ++i) {
            if (i) { ph1.push_back(','); ph2.push_back(','); }
            ph1.push_back('?'); ph2.push_back('?');
        }
        for (const auto &id : all_ids) ep.push_back(SqlVal::text(id));
        for (const auto &id : all_ids) ep.push_back(SqlVal::text(id));
        auto eqr = db_exec(db.raw, "SELECT src_id, dst_id, rel, weight, created_at FROM memory_links WHERE src_id IN (" + ph1 + ") AND dst_id IN (" + ph2 + ") ORDER BY src_id, dst_id, rel", ep);
        if (eqr.ok) {
            for (const auto &r : eqr.rows) {
                yyjson_mut_val *o = mut_obj(doc);
                obj_put(doc, o, "src_id", mut_str(doc, cell_str(r, 0)));
                obj_put(doc, o, "dst_id", mut_str(doc, cell_str(r, 1)));
                obj_put(doc, o, "rel", mut_str(doc, cell_str(r, 2)));
                obj_put(doc, o, "weight", mut_real(doc, cell_real(r, 3)));
                obj_put(doc, o, "created_at", mut_str(doc, cell_str(r, 4)));
                arr_push(doc, edges, o);
            }
        }
    }
    yyjson_mut_val *out = mut_obj(doc);
    obj_put(doc, out, "id", mut_str(doc, start_id));
    obj_put(doc, out, "nodes", nodes);
    obj_put(doc, out, "edges", edges);
    return ok_val<yyjson_mut_val *>(out);
}

Res<yyjson_mut_val *> MemoryService::m_history(yyjson_mut_doc *doc, const yyjson_val *p) {
    KStr id = obj_str(p, "id", "");
    auto rr = require_mem_row(id);
    if (!rr.ok) return err_val<yyjson_mut_val *>(rr.err.code, rr.err.message, rr.err.details_json);
    auto qr = db_exec(db.raw,
        "SELECT seq, version, op, actor, reason, patch_json, idempotency_key, created_at FROM memory_events WHERE memory_id = ? ORDER BY seq ASC",
        {SqlVal::text(id)});
    yyjson_mut_val *out = mut_arr(doc);
    if (qr.ok) {
        for (const auto &r : qr.rows) {
            yyjson_mut_val *o = mut_obj(doc);
            obj_put(doc, o, "seq", mut_int(doc, cell_int(r, 0)));
            obj_put(doc, o, "memory_id", mut_str(doc, id));
            obj_put(doc, o, "version", mut_int(doc, cell_int(r, 1)));
            obj_put(doc, o, "op", mut_str(doc, cell_str(r, 2)));
            obj_put(doc, o, "actor", mut_str(doc, cell_str(r, 3)));
            obj_put(doc, o, "reason", cell_is_null(r, 4) ? yyjson_mut_null(doc) : mut_str(doc, cell_str(r, 4)));
            yyjson_doc *pd = json_parse(cell_str(r, 5));
            obj_put(doc, o, "patch", pd ? clone_to_mut(doc, yyjson_doc_get_root(pd)) : mut_obj(doc));
            if (pd) yyjson_doc_free(pd);
            obj_put(doc, o, "idempotency_key", cell_is_null(r, 6) ? yyjson_mut_null(doc) : mut_str(doc, cell_str(r, 6)));
            obj_put(doc, o, "created_at", mut_str(doc, cell_str(r, 7)));
            arr_push(doc, out, o);
        }
    }
    return ok_val<yyjson_mut_val *>(out);
}

Res<yyjson_mut_val *> MemoryService::m_diff(yyjson_mut_doc *doc, const yyjson_val *p) {
    KStr id = obj_str(p, "id", "");
    int64_t fv = obj_int(p, "from_version", 0);
    int64_t tv = obj_int(p, "to_version", 0);
    yyjson_mut_val *a = db.state_at_version(doc, id, fv);
    yyjson_mut_val *b = db.state_at_version(doc, id, tv);
    if (!a || !b) return err_val<yyjson_mut_val *>("not_found", "No auditable state for requested version");

    yyjson_mut_val *changes = mut_obj(doc);
    yyjson_mut_obj_iter it = yyjson_mut_obj_iter_with(a);
    yyjson_mut_val *k = nullptr;
    kimix::vector<KStr> keys;
    while ((k = yyjson_mut_obj_iter_next(&it)) != nullptr) keys.push_back(KStr(yyjson_mut_get_str(k), yyjson_mut_get_len(k)));
    it = yyjson_mut_obj_iter_with(b);
    while ((k = yyjson_mut_obj_iter_next(&it)) != nullptr) {
        KStr key(yyjson_mut_get_str(k), yyjson_mut_get_len(k));
        bool has = false; for (const auto &x : keys) if (x == key) { has = true; break; }
        if (!has) keys.push_back(key);
    }
    std::sort(keys.begin(), keys.end());
    for (const auto &key : keys) {
        yyjson_mut_val *va = yyjson_mut_obj_getn(a, key.data(), key.size());
        yyjson_mut_val *vb = yyjson_mut_obj_getn(b, key.data(), key.size());
        KStr sa = va ? json_stringify(va) : "null";
        KStr sb = vb ? json_stringify(vb) : "null";
        if (sa != sb) {
            yyjson_mut_val *entry = mut_obj(doc);
            obj_put(doc, entry, "before", mut_or_null_ext2(doc, va));
            obj_put(doc, entry, "after", mut_or_null_ext2(doc, vb));
            obj_put(doc, changes, key, entry);
        }
    }
    yyjson_mut_val *out = mut_obj(doc);
    obj_put(doc, out, "id", mut_str(doc, id));
    obj_put(doc, out, "from_version", mut_int(doc, fv));
    obj_put(doc, out, "to_version", mut_int(doc, tv));
    obj_put(doc, out, "changes", changes);
    return ok_val<yyjson_mut_val *>(out);
}

Res<yyjson_mut_val *> MemoryService::m_rollback(yyjson_mut_doc *doc, const yyjson_val *p) {
    KStr id = obj_str(p, "id", "");
    int64_t bv = obj_int(p, "base_version", 0);
    int64_t tv = obj_int(p, "target_version", 0);
    yyjson_mut_val *ts = db.state_at_version(doc, id, tv);
    auto rr = require_mem_row(id);
    if (!rr.ok) return err_val<yyjson_mut_val *>(rr.err.code, rr.err.message, rr.err.details_json);
    Row cur = rr.value;
    if (!ts) return err_val<yyjson_mut_val *>("not_found", "No auditable state at target version");

    yyjson_mut_doc *cd = new_doc();
    yyjson_mut_val *changes = mut_obj(cd);
    // Map columns to patch keys
    struct M { const char *col; const char *pkey; bool is_json; };
    const M maps[] = {
        {"title", "title", false}, {"trigger_text", "trigger_text", false}, {"body_json", "body", true},
        {"keywords_json", "keywords", true}, {"scope_json", "scope", true}, {"lifecycle", "lifecycle", false},
        {"trust_level", "trust_level", false}, {"importance", "importance", false}, {"branch_scope", "branch_scope", false},
    };
    // Column indices in row: title=4, trigger=5, body_json=6, kw=7, scope=8, lc=9, trust=11, imp=13, bscope=2
    const int col_idx[] = {4, 5, 6, 7, 8, 9, 11, 13, 2};
    for (int i = 0; i < 9; ++i) {
        yyjson_mut_val *tvv = yyjson_mut_obj_getn(ts, maps[i].col, std::strlen(maps[i].col));
        if (!tvv || yyjson_mut_is_null(tvv)) continue;
        KStr t_str;
        yyjson_mut_val *t_mut_val = nullptr;
        if (maps[i].is_json) {
            yyjson_doc *jd = json_parse(m_str_f_ext_ext2(ts, maps[i].col));
            t_mut_val = jd ? clone_to_mut(cd, yyjson_doc_get_root(jd)) : yyjson_mut_null(cd);
            if (jd) yyjson_doc_free(jd);
        } else if (yyjson_mut_is_str(tvv)) {
            t_str = m_str_f_ext_ext2(ts, maps[i].col);
            t_mut_val = mut_str(cd, t_str);
        } else {
            t_mut_val = mut_real(cd, m_real_f_ext_ext2(ts, maps[i].col));
        }
        // Simpler exact comparison via Python-equivalent normalized strings:
        KStr target_cmp = m_str_f_ext_ext2(ts, maps[i].col);
        KStr cur_cmp;
        if (maps[i].is_json) {
            yyjson_doc *jd1 = json_parse(cell_str(cur, col_idx[i]));
            yyjson_doc *jd2 = json_parse(target_cmp);
            KStr a1, a2;
            if (jd1) { yyjson_mut_doc *m1 = new_doc(); yyjson_mut_val *mm1 = clone_to_mut(m1, yyjson_doc_get_root(jd1)); a1 = json_stringify_sorted(mm1); free_doc(m1); yyjson_doc_free(jd1); }
            if (jd2) { yyjson_mut_doc *m2 = new_doc(); yyjson_mut_val *mm2 = clone_to_mut(m2, yyjson_doc_get_root(jd2)); a2 = json_stringify_sorted(mm2); free_doc(m2); yyjson_doc_free(jd2); }
            if (a1 != a2) obj_put(cd, changes, maps[i].pkey, t_mut_val);
        } else if (std::strcmp(maps[i].pkey, "importance") == 0) {
            double t_d = m_real_f_ext_ext2(ts, maps[i].col);
            if (t_d != cell_real(cur, col_idx[i])) obj_put(cd, changes, maps[i].pkey, mut_real(cd, t_d));
        } else {
            KStr cur_s = cell_str(cur, col_idx[i]);
            if (target_cmp != cur_s) obj_put(cd, changes, maps[i].pkey, mut_str(cd, target_cmp));
        }
    }
KStr ch_ser = json_stringify_sorted(changes);
free_doc(cd);
yyjson_mut_doc *pd = new_doc();
yyjson_mut_val *pobj = mut_obj(pd);
obj_put(pd, pobj, "id", mut_str(pd, id));
obj_put(pd, pobj, "base_version", mut_int(pd, bv));
yyjson_doc *chd = json_parse(ch_ser);
if (!chd) { free_doc(pd); return err_val<yyjson_mut_val *>("repomem_error", "rollback param build failed"); }
yyjson_mut_val *dst_obj = mut_obj(pd);
yyjson_val *ck = nullptr;
yyjson_val *cv = nullptr;
size_t ci = 0, cmax = 0;
yyjson_obj_foreach(yyjson_doc_get_root(chd), ci, cmax, ck, cv) {
    KStr key = val_str(ck);
    obj_put(pd, dst_obj, key, clone_to_mut(pd, cv));
}
obj_put(pd, pobj, "changes", dst_obj);
KStr ea = eff_actor(obj_str(p, "actor", ""));
KStr er = eff_role(obj_str(p, "actor_role", ""));
obj_put(pd, pobj, "actor", mut_str(pd, ea));
obj_put(pd, pobj, "actor_role", mut_str(pd, er));
KStr reason = obj_str(p, "reason", "");
obj_put(pd, pobj, "reason", mut_str(pd, reason.empty() ? ("rollback to version " + int_to_kstr(tv)) : reason));
KStr pser = json_stringify(pobj);
free_doc(pd);
yyjson_doc *pd2 = json_parse(pser);
yyjson_doc_free(chd);
if (!pd2) return err_val<yyjson_mut_val *>("repomem_error", "rollback param build failed");
Res<yyjson_mut_val *> r = m_patch(doc, yyjson_doc_get_root(pd2));
yyjson_doc_free(pd2);
return r;
}

Res<yyjson_mut_val *> MemoryService::m_rebuild_fts(yyjson_mut_doc *doc, const yyjson_val *p) {
    (void)p;
    Tx tx(db.raw);
    db_exec(db.raw, "DELETE FROM memories_fts_word");
    db_exec(db.raw, "DELETE FROM memories_fts_ngram");
    auto qr = db_exec(db.raw, "SELECT id FROM memories");
    int64_t n = 0;
    if (qr.ok) {
        for (const auto &r : qr.rows) { db.sync_fts(cell_str(r, 0)); ++n; }
    }
    if (!tx.commit()) return err_val<yyjson_mut_val *>("repomem_error", "rebuild_fts commit failed");
    yyjson_mut_val *out = mut_obj(doc);
    obj_put(doc, out, "reindexed", mut_int(doc, n));
    return ok_val<yyjson_mut_val *>(out);
}

Res<yyjson_mut_val *> MemoryService::m_gc_obs(yyjson_mut_doc *doc, const yyjson_val *p) {
    int64_t max_s = obj_int(p, "max_snapshots", 32);
    auto kr = db_exec(db.raw, "SELECT DISTINCT snapshot_id FROM anchor_observations ORDER BY observed_at DESC LIMIT ?", {SqlVal::integer(max_s)});
    kimix::map<KStr, bool> keep;
    if (kr.ok) for (const auto &r : kr.rows) keep[cell_str(r, 0)] = true;
    kimix::map<KStr, bool> protected_ids;
    auto pr = db_exec(db.raw, "SELECT DISTINCT verified_rev_id FROM anchors");
    if (pr.ok) for (const auto &r : pr.rows) protected_ids[cell_str(r, 0)] = true;
    auto all_s = db_exec(db.raw, "SELECT DISTINCT snapshot_id FROM anchor_observations ORDER BY observed_at ASC");
    kimix::vector<KStr> to_del;
    if (all_s.ok) {
        for (const auto &r : all_s.rows) {
            KStr s = cell_str(r, 0);
            if (!keep.count(s) && !protected_ids.count(s)) to_del.push_back(s);
        }
    }
    {
        Tx tx(db.raw);
        for (const auto &s : to_del) db_exec(db.raw, "DELETE FROM anchor_observations WHERE snapshot_id = ?", {SqlVal::text(s)});
        tx.commit();
    }
    yyjson_mut_val *out = mut_obj(doc);
    obj_put(doc, out, "pruned_snapshots", mut_int(doc, static_cast<int64_t>(to_del.size())));
    return ok_val<yyjson_mut_val *>(out);
}

Res<yyjson_mut_val *> MemoryService::m_record_task_run(yyjson_mut_doc *doc, const yyjson_val *p) {
    KStr outcome = obj_str(p, "outcome", "");
    if (outcome != "success" && outcome != "partial" && outcome != "failed" && outcome != "aborted") {
        return err_val<yyjson_mut_val *>("validation_error", "Invalid task outcome: " + outcome);
    }
    KStr task_id = obj_str(p, "task_id", "");
    KStr ver_json = "{}";
    const yyjson_val *ver = obj_get(p, "verification");
    if (ver && !yyjson_is_null(ver)) {
        yyjson_mut_doc *vd = new_doc();
        yyjson_mut_val *vm = clone_to_mut(vd, ver);
        ver_json = json_stringify_sorted(vm);
        free_doc(vd);
    }
    KStr diff_ex = obj_str(p, "diff_excerpt", "");
    if (diff_ex.size() > 65536) diff_ex = ksub(diff_ex, 0, 65536);
    db_exec(db.raw,
        "INSERT OR REPLACE INTO task_runs (task_id, repo_id, base_rev_id, result_rev_id, worktree_id, intent, outcome, verification_json, diff_excerpt, trajectory_uri, created_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
        {SqlVal::text(task_id), SqlVal::text(repo_id_s), SqlVal::text(obj_str(p, "base_rev_id", "")),
         obj_get(p, "result_rev_id") && yyjson_is_str(obj_get(p, "result_rev_id")) ? SqlVal::text(obj_str(p, "result_rev_id")) : SqlVal::null(),
         SqlVal::text(worktree_id_s), SqlVal::text(obj_str(p, "intent", "")), SqlVal::text(outcome),
         SqlVal::text(ver_json), SqlVal::text(diff_ex),
         obj_get(p, "trajectory_uri") && yyjson_is_str(obj_get(p, "trajectory_uri")) ? SqlVal::text(obj_str(p, "trajectory_uri")) : SqlVal::null(),
         SqlVal::text(now_iso())});
    yyjson_mut_val *out = mut_obj(doc);
    obj_put(doc, out, "task_id", mut_str(doc, task_id));
    obj_put(doc, out, "outcome", mut_str(doc, outcome));
    return ok_val<yyjson_mut_val *>(out);
}

Res<yyjson_mut_val *> MemoryService::m_get_task_run(yyjson_mut_doc *doc, const yyjson_val *p) {
    KStr task_id = obj_str(p, "task_id", "");
    auto qr = db_exec(db.raw,
        "SELECT task_id, repo_id, base_rev_id, result_rev_id, worktree_id, intent, outcome, verification_json, diff_excerpt, trajectory_uri, created_at FROM task_runs WHERE task_id = ?",
        {SqlVal::text(task_id)});
    if (!qr.ok || qr.rows.empty()) return err_val<yyjson_mut_val *>("not_found", "Task run not found: " + task_id);
    const char *cols[11] = {"task_id", "repo_id", "base_rev_id", "result_rev_id", "worktree_id", "intent", "outcome", "verification_json", "diff_excerpt", "trajectory_uri", "created_at"};
    const Row &r = qr.rows[0];
    yyjson_mut_val *o = mut_obj(doc);
    for (int i = 0; i < 11; ++i) obj_put(doc, o, cols[i], cell_is_null(r, i) ? yyjson_mut_null(doc) : mut_str(doc, cell_str(r, i)));
    return ok_val<yyjson_mut_val *>(o);
}

Res<yyjson_mut_val *> MemoryService::m_export_jsonl(yyjson_mut_doc *doc, const yyjson_val *p) {
    return export_generic_f_ext_ext2(*this, doc, p, false);
}

Res<yyjson_mut_val *> MemoryService::m_export_markdown(yyjson_mut_doc *doc, const yyjson_val *p) {
    return export_generic_f_ext_ext2(*this, doc, p, true);
}

Res<yyjson_mut_val *> MemoryService::m_import_records(yyjson_mut_doc *doc, const yyjson_val *p) {
    const yyjson_val *recs_v = obj_get(p, "records");
    bool dry_run = obj_bool(p, "dry_run", false);
    bool allow_update = obj_bool(p, "allow_update", false);
    KStr actor = obj_str(p, "actor", "importer");
    if (!recs_v || !yyjson_is_arr(recs_v)) {
        return err_val<yyjson_mut_val *>("validation_error", "import_records requires records array");
    }

    const auto default_trust = obj_str(p, "default_trust_level", "untrusted_import");
    kimix::vector<ImportRecord> items;
    kimix::map<KStr, bool> seen;
    auto *conflicts = mut_arr(doc);
    auto invalid = [](KStrView msg) { return err_val<yyjson_mut_val *>("validation_error", KStr(msg)); };
    auto valid = [](const auto &choices, KStrView value) {
        for (auto *choice : choices) if (value == choice) return true;
        return false;
    };
    Tx tx(db.raw);
    if (sqlite3_get_autocommit(db.raw)) return err_val<yyjson_mut_val *>("repomem_error", "Cannot start import transaction");
    size_t idx, max;
    yyjson_val *rec;
    yyjson_arr_foreach(recs_v, idx, max, rec) {
        if (!yyjson_is_obj(rec) || obj_int(rec, "schema_version", 1) != 1) return invalid("Unsupported import record");
        auto *m = obj_get(rec, "memory");
        if (!m) m = rec;
        KStr mid = obj_str(m, "id", ""), kind = obj_str(m, "kind", "");
        KStr title = redact_secrets(obj_str(m, "title", ""));
        if (mid.find_first_not_of(" \t\r\n") == KStr::npos || seen[mid]) return invalid("Missing or duplicate memory ID");
        seen[mid] = true;
        if (title.find_first_not_of(" \t\r\n") == KStr::npos) return invalid("Empty import title");
        KStr lifecycle = obj_str(m, "lifecycle", "draft"), trust = obj_str(m, "trust_level", default_trust);
        if (trust == "human_verified" && default_trust == "untrusted_import") trust = default_trust;
        if (!valid(kLifecycles, lifecycle) || !valid(kTrust, trust)) return invalid("Invalid lifecycle or trust level");

        auto *fields = mut_obj(doc);
        auto *body = obj_get(m, "body");
        auto *parsed = body ? nullptr : json_parse(obj_str(m, "body_json", "{}"));
        auto nb = normalize_body(doc, kind, parsed ? yyjson_doc_get_root(parsed) : body);
        if (parsed) yyjson_doc_free(parsed);
        if (!nb.ok) return invalid(nb.err.message);
        obj_put(doc, fields, "body", nb.value);
        obj_put(doc, fields, "title", mut_str(doc, title));
        obj_put(doc, fields, "trigger_text", mut_str(doc, redact_secrets(obj_str(m, "trigger_text", ""))));
        obj_put(doc, fields, "lifecycle", mut_str(doc, lifecycle));
        obj_put(doc, fields, "trust_level", mut_str(doc, trust));
        obj_put(doc, fields, "branch_scope", mut_str(doc, obj_str(m, "branch_scope", "*")));
        obj_put(doc, fields, "importance", mut_real(doc, obj_real(m, "importance", 0.5)));
        for (const char *name : {"keywords", "scope"}) {
            auto *v = obj_get(m, name);
            bool keywords = KStrView(name) == "keywords";
            auto *d = v ? nullptr : json_parse(obj_str(m, KStr(name) + "_json", keywords ? "[]" : "{}"));
            if (d) v = yyjson_doc_get_root(d);
            bool ok = keywords ? yyjson_is_arr(v) : yyjson_is_obj(v);
            if (ok) obj_put(doc, fields, name, clone_to_mut(doc, v));
            if (d) yyjson_doc_free(d);
            if (!ok) return invalid("Invalid imported keywords or scope");
        }

        for (const char *name : {"anchors", "links"}) {
            auto *arr = obj_get(rec, name);
            if (!arr) continue;
            if (!yyjson_is_arr(arr)) return invalid("Expected array of anchor or memory links");
            size_t j, n;
            yyjson_val *link;
            yyjson_arr_foreach(arr, j, n, link) {
                if (KStrView(name) == "links") {
                    auto src = obj_str(link, "src_id", ""), dst = obj_str(link, "dst_id", "");
                    if (src.empty() || dst.empty() || src == dst || (mid != src && mid != dst) ||
                        !valid(kLinkRels, obj_str(link, "rel", ""))) return invalid("Invalid imported memory link");
                } else {
                    auto *a = obj_get(link, "anchor");
                    auto ak = obj_str(a, "kind", "");
                    if (obj_str(a, "id", "").empty() || obj_str(a, "verified_rev_id", "").empty() ||
                        !normalize_repo_path(obj_str(a, "path", ""), ak == "path_glob").ok ||
                        !valid(kAnchorKinds, ak) || !valid(kWatchScopes, obj_str(a, "watch_scope", "")) ||
                        !valid(kAncRels, obj_str(link, "rel", "applies_to")) ||
                        !valid(kAncRoles, obj_str(link, "role", "primary")) ||
                        !valid(kAncStrs, obj_str(link, "strength", "explicit"))) return invalid("Invalid imported anchor");
                }
            }
        }
        Row existing;
        bool exists = db.get_memory_row(mid, existing);
        if (exists && !allow_update) {
            auto *c = mut_obj(doc);
            obj_put(doc, c, "id", mut_str(doc, mid));
            obj_put(doc, c, "existing_version", mut_int(doc, cell_int(existing, 14)));
            obj_put(doc, c, "incoming_version", mut_int(doc, obj_int(m, "version", 1)));
            arr_push(doc, conflicts, c);
            continue;
        }
        if (exists && (kind != cell_str(existing, 3) || !check_access(existing, actor_role).ok))
            return invalid("Cannot update locked memory or change its kind");
        items.push_back({mid, kind, rec, fields, exists ? cell_int(existing, 14) : 0});
    }

    auto *out = mut_obj(doc);
    obj_put(doc, out, "dry_run", mut_bool(doc, dry_run));
    obj_put(doc, out, "conflicts", conflicts);
    obj_put(doc, out, "count", mut_int(doc, static_cast<int64_t>(items.size())));
    if (dry_run) {
        auto *would = mut_arr(doc);
        for (const auto &item : items) arr_push(doc, would, mut_str(doc, item.id));
        obj_put(doc, out, "would_import", would);
    } else {
        // Tx joins an existing batch. A savepoint also isolates failures when
        // a caller elects to continue the outer batch after a rejected import.
        if (!db_exec(db.raw, "SAVEPOINT repomem_import").ok)
            return err_val<yyjson_mut_val *>("repomem_error", "Cannot start import savepoint");
        auto result = apply_import(*this, doc, items, actor);
        if (!result.ok) db_exec(db.raw, "ROLLBACK TO repomem_import");
        if (!db_exec(db.raw, "RELEASE repomem_import").ok)
            return err_val<yyjson_mut_val *>("repomem_error", "Cannot release import savepoint");
        if (!result.ok) return result;
        obj_put(doc, out, "imported", result.value);
    }
    if (!tx.commit()) return err_val<yyjson_mut_val *>("repomem_error", "Import commit failed");
    return ok_val(out);
}

} // namespace kimix::runtime::memory
