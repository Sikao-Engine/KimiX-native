// mem_ops_search_impact.cpp — Hybrid search and anti-rot impact evaluation/resolution.

#include <runtime/memory/mem_service.h>
#include <runtime/memory/mem_hash.h>
#include <runtime/memory/mem_paths.h>
#include <runtime/memory/mem_tokenize.h>
#include <runtime/memory/mem_redact.h>
#include <runtime/memory/mem_diff.h>

#include <cmath>
#include <cstring>

namespace src_runtime_memory_mem_ops_search_impact {
using namespace kimix::runtime::memory;

static KStr m_str_f_sch_sch2(yyjson_mut_val *o, KStrView key, KStrView def = "") {
    if (!o) return KStr(def.data(), def.size());
    yyjson_mut_val *v = yyjson_mut_obj_getn(o, key.data(), key.size());
    if (!v || yyjson_mut_is_null(v) || !yyjson_mut_is_str(v)) return KStr(def.data(), def.size());
    const char *s = yyjson_mut_get_str(v);
    return KStr(s ? s : "", yyjson_mut_get_len(v));
}
static int64_t m_int_f_sch_sch2(yyjson_mut_val *o, KStrView key, int64_t def = 0) {
    if (!o) return def;
    yyjson_mut_val *v = yyjson_mut_obj_getn(o, key.data(), key.size());
    if (!v || yyjson_mut_is_null(v)) return def;
    return yyjson_mut_get_sint(v);
}
static double m_real_f_sch_sch2(yyjson_mut_val *o, KStrView key, double def = 0.0) {
    if (!o) return def;
    yyjson_mut_val *v = yyjson_mut_obj_getn(o, key.data(), key.size());
    if (!v || yyjson_mut_is_null(v)) return def;
    return yyjson_mut_get_real(v);
}
static bool m_bool_f_sch_sch2(yyjson_mut_val *o, KStrView key, bool def = false) {
    if (!o) return def;
    yyjson_mut_val *v = yyjson_mut_obj_getn(o, key.data(), key.size());
    if (!v || yyjson_mut_is_null(v)) return def;
    if (yyjson_mut_is_bool(v)) return yyjson_mut_get_bool(v);
    return false;
}

static KStr lower_ascii_f_sch_sch2(KStrView s) {
    KStr out(s.data(), s.size());
    for (size_t i = 0; i < out.size(); ++i) if (out[i] >= 'A' && out[i] <= 'Z') out[i] = static_cast<char>(out[i] - 'A' + 'a');
    return out;
}

static void json_str_array_f_sch_sch2(const yyjson_val *v, kimix::vector<KStr> &out) {
    if (v && yyjson_is_arr(v)) {
        size_t i = 0, m = 0; yyjson_val *it = nullptr;
        yyjson_arr_foreach(v, i, m, it) out.push_back(py_scalar_str(it));
    }
}

static KStr join_sql_in_f_sch_sch2(const kimix::vector<KStr> &vals, Params &ps, int col_placeholder_offset_ignored = 0) {
    (void)col_placeholder_offset_ignored;
    KStr s;
    for (size_t i = 0; i < vals.size(); ++i) {
        if (i) s.push_back(',');
        s.push_back('?');
        ps.push_back(SqlVal::text(vals[i]));
    }
    return s;
}

static KStr mem_select_sql_f_sch_sch2() {
    KStr cols;
    for (int i = 0; i < 21; ++i) { if (i) cols.push_back(','); cols.append(kMemCols[i]); }
    return "SELECT " + cols + " FROM memories ORDER BY id";
}

static KStr anchor_select_sql_f_sch_sch2() {
    KStr cols;
    for (int i = 0; i < 17; ++i) { if (i) cols.push_back(','); cols.append(kAncCols[i]); }
    return "SELECT " + cols + " FROM anchors WHERE id = ?";
}

static bool get_anchor_row_by_id_f_sch_sch2(sqlite3 *raw, KStrView aid, Row &out_row) {
    auto qr = db_exec(raw, anchor_select_sql_f_sch_sch2(), {SqlVal::text(KStr(aid.data(), aid.size()))});
    if (!qr.ok || qr.rows.empty()) return false;
    out_row = qr.rows[0];
    return true;
}

static KStr hunk_lines_text_f_sch_sch2(const kimix::vector<DiffHunk> &hunks, KStrView path, size_t cap_chars = 3000) {
    KStr parts = "--- " + KStr(path.data(), path.size()) + "\n+++ " + KStr(path.data(), path.size());
    size_t limit = hunks.size() < 20 ? hunks.size() : 20;
    for (size_t i = 0; i < limit; ++i) {
        const auto &h = hunks[i];
        parts.append("\n@@ -");
        parts.append(int_to_kstr(h.old_start));
        parts.push_back(',');
        parts.append(int_to_kstr(h.old_len));
        parts.append(" +");
        parts.append(int_to_kstr(h.new_start));
        parts.push_back(',');
        parts.append(int_to_kstr(h.new_len));
        parts.append(" @@");
    }
    return parts.size() > cap_chars ? ksub(parts, 0, cap_chars) : parts;
}

static yyjson_mut_val *mut_or_null_sch2(yyjson_mut_doc *dst, yyjson_mut_val *src) {
    if (!src || yyjson_mut_is_null(src)) return yyjson_mut_null(dst);
    KStr s = json_stringify(src);
    yyjson_doc *d = json_parse(s);
    yyjson_mut_val *out = d ? clone_to_mut(dst, yyjson_doc_get_root(d)) : yyjson_mut_null(dst);
    if (d) yyjson_doc_free(d);
    return out;
}
static KStr canonical_imm_json_f_sch_sch2(const yyjson_val *v) {
    yyjson_mut_doc *d = new_doc();
    yyjson_mut_val *m = clone_to_mut(d, v);
    KStr s = json_stringify_sorted(m);
    free_doc(d);
    return s;
}

static double freshness_factor_f_sch_sch2(KStrView f) {
    if (f == "fresh") return 1.0;
    if (f == "unknown") return 0.8;
    if (f == "drifted") return 0.45;
    return 0.0;
}

struct CardWrap {
 yyjson_mut_val *why_arr;
 yyjson_mut_val *obs_map;
 KStr dedup_text;
 KStr id;
 KStr freshness;
 double score;
 double importance;
};

} // namespace src_runtime_memory_mem_ops_search_impact

using namespace src_runtime_memory_mem_ops_search_impact;

namespace kimix::runtime::memory {

Res<yyjson_mut_val *> MemoryService::m_search(yyjson_mut_doc *doc, const yyjson_val *p) {
    KStr query = obj_str(p, "query", "");
    kimix::vector<KStr> keywords, symbols, paths, task_types, kinds_v, trust_v, life_v;
    json_str_array_f_sch_sch2(obj_get(p, "keywords"), keywords);
    json_str_array_f_sch_sch2(obj_get(p, "symbols"), symbols);
    json_str_array_f_sch_sch2(obj_get(p, "paths"), paths);
    json_str_array_f_sch_sch2(obj_get(p, "task_types"), task_types);
    json_str_array_f_sch_sch2(obj_get(p, "kinds"), kinds_v);
    json_str_array_f_sch_sch2(obj_get(p, "trust_levels"), trust_v);
    bool kinds_null = obj_get(p, "kinds") == nullptr || yyjson_is_null(obj_get(p, "kinds"));
    bool trust_null = obj_get(p, "trust_levels") == nullptr || yyjson_is_null(obj_get(p, "trust_levels"));
    if (obj_get(p, "lifecycles") == nullptr || yyjson_is_null(obj_get(p, "lifecycles"))) life_v = {"active"};
    else json_str_array_f_sch_sch2(obj_get(p, "lifecycles"), life_v);

    KStr path_param = obj_str(p, "path", "");
    const yyjson_val *slv = obj_get(p, "start_line");
    const yyjson_val *elv = obj_get(p, "end_line");
    bool has_span = slv && elv && yyjson_is_int(slv) && yyjson_is_int(elv);
    int64_t start_line = has_span ? yyjson_get_sint(slv) : 0;
    int64_t end_line = has_span ? yyjson_get_sint(elv) : 0;

    KStr rev = obj_str(p, "rev", "worktree");
    if (rev.empty()) rev = "worktree";
    KStr eff_branch = obj_str(p, "branch", "");
    bool has_branch = !eff_branch.empty();
    if (obj_get(p, "branch") && yyjson_is_str(obj_get(p, "branch"))) has_branch = true;
    else if (this->has_branch) { eff_branch = branch_s; has_branch = true; }
    int64_t top_k = obj_int(p, "top_k", 10);
    int64_t token_budget = obj_int(p, "token_budget", 2000);
    KStr mode = obj_str(p, "mode", "experience");
    bool include_graph = obj_bool(p, "include_graph", false);
    bool include_superseded = obj_bool(p, "include_superseded", false);

    kimix::map<KStr, bool> life_set, kind_set, trust_set;
    for (const auto &x : life_v) life_set[x] = true;
    for (const auto &x : kinds_v) kind_set[x] = true;
    for (const auto &x : trust_v) trust_set[x] = true;

    kimix::map<KStr, Row> base_rows;
    auto bq = db_exec(db.raw, mem_select_sql_f_sch_sch2());
    if (bq.ok) {
        for (const auto &r : bq.rows) {
            KStr rs = cell_str(r, 1), bs = cell_str(r, 2), lc = cell_str(r, 9), kind = cell_str(r, 3), tl = cell_str(r, 11);
            if (rs != repo_id_s && rs != "*") continue;
            if (bs != "*") { if (!has_branch || bs != eff_branch) continue; }
            if (!life_set.count(lc)) continue;
            if (!kinds_null && !kind_set.count(kind)) continue;
            if (!trust_null && !trust_set.count(tl)) continue;
            if (!include_superseded && !cell_is_null(r, 10)) continue;
            base_rows[cell_str(r, 0)] = r;
        }
    }

    const char *ch_names[6] = {"bm25_word", "bm25_ngram", "symbol_path", "vector", "reverse_lookup", "graph"};
    double ch_weights[6] = {1.0, 1.0, 1.5, 1.0, 2.0, 0.5};
    kimix::map<KStr, kimix::vector<KStr>> ch_hits;

    // 1. bm25_word
    KStr word_match = build_word_match_query(query, keywords);
    if (!word_match.empty()) {
        auto wr = db_exec(db.raw,
            "SELECT memory_id FROM memories_fts_word WHERE memories_fts_word MATCH ? ORDER BY bm25(memories_fts_word, 0.0, 8.0, 3.0, 1.0, 6.0, 5.0, 4.0) ASC, memory_id ASC LIMIT 400",
            {SqlVal::text(word_match)});
        if (wr.ok) {
            for (const auto &r : wr.rows) {
                KStr mid = cell_str(r, 0);
                auto &vec = ch_hits["bm25_word"];
                bool dup = false;
                for (const auto &x : vec) if (x == mid) { dup = true; break; }
                if (!dup && base_rows.count(mid)) {
                    vec.push_back(mid);
                    if (vec.size() >= 50) break;
                }
            }
        }
    }

    // 2. bm25_ngram / LIKE fallback
    auto [ng_match, like_q] = build_ngram_match_query(query);
    if (!ng_match.empty()) {
        auto nr = db_exec(db.raw,
            "SELECT memory_id FROM memories_fts_ngram WHERE memories_fts_ngram MATCH ? ORDER BY bm25(memories_fts_ngram) ASC, memory_id ASC LIMIT 400",
            {SqlVal::text(ng_match)});
        if (nr.ok) {
            for (const auto &r : nr.rows) {
                KStr mid = cell_str(r, 0);
                auto &vec = ch_hits["bm25_ngram"];
                bool dup = false;
                for (const auto &x : vec) if (x == mid) { dup = true; break; }
                if (!dup && base_rows.count(mid)) {
                    vec.push_back(mid);
                    if (vec.size() >= 50) break;
                }
            }
        }
    } else if (!like_q.empty()) {
        KStr pat = like_pattern(like_q);
        for (const auto &kv : base_rows) {
            auto hit = db_exec(db.raw,
                "SELECT 1 FROM memories WHERE id = ? AND (title LIKE ? ESCAPE char(92) OR trigger_text LIKE ? ESCAPE char(92) OR body_json LIKE ? ESCAPE char(92))",
                {SqlVal::text(kv.first), SqlVal::text(pat), SqlVal::text(pat), SqlVal::text(pat)});
            if (hit.ok && !hit.rows.empty()) {
                ch_hits["bm25_ngram"].push_back(kv.first);
                if (ch_hits["bm25_ngram"].size() >= 50) break;
            }
        }
    }

    // 3. symbol_path
    if (!symbols.empty() || !paths.empty() || !path_param.empty() || !keywords.empty()) {
        kimix::map<KStr, bool> kw_set;
        for (const auto &k : keywords) kw_set[lower_ascii_f_sch_sch2(k)] = true;
        kimix::map<KStr, bool> path_set;
        for (const auto &pth : paths) path_set[pth] = true;
        if (!path_param.empty()) path_set[path_param] = true;

        struct SPScore { int score; KStr mid; };
        kimix::vector<SPScore> scored;
        for (const auto &kv : base_rows) {
            const KStr &mid = kv.first;
            const Row &mr = kv.second;
            int score = 0;
            if (!symbols.empty()) {
                Params ps = {SqlVal::text(mid)};
                KStr inlist = join_sql_in_f_sch_sch2(symbols, ps);
                auto cr = db_exec(db.raw,
                    "SELECT COUNT(*) FROM memory_anchors l JOIN anchors a ON a.id = l.anchor_id WHERE l.memory_id = ? AND a.symbol_key IN (" + inlist + ")", ps);
                int64_t cnt = (cr.ok && !cr.rows.empty()) ? cell_int(cr.rows[0], 0) : 0;
                if (cnt) score += static_cast<int>(100 + cnt);
            }
            if (!path_set.empty()) {
                auto aps = db_exec(db.raw, "SELECT DISTINCT a.path FROM memory_anchors l JOIN anchors a ON a.id = l.anchor_id WHERE l.memory_id = ?", {SqlVal::text(mid)});
                bool p_hit = false;
                if (aps.ok) {
                    for (const auto &r : aps.rows) {
                        KStr ap = cell_str(r, 0);
                        if (ap.empty()) continue;
                        for (const auto &pt_kv : path_set) {
                            const KStr &pt = pt_kv.first;
                            if (ap == pt || (pt.find('*') != KStr::npos && path_glob_match(pt, ap))) { p_hit = true; break; }
                        }
                        if (p_hit) break;
                    }
                }
                if (p_hit) score += 40;
            }
            if (!kw_set.empty()) {
                yyjson_doc *kd = json_parse(cell_str(mr, 7));
                kimix::map<KStr, bool> m_kws;
                if (kd && yyjson_is_arr(yyjson_doc_get_root(kd))) {
                    size_t i = 0, m = 0; yyjson_val *it = nullptr;
                    yyjson_arr_foreach(yyjson_doc_get_root(kd), i, m, it) m_kws[lower_ascii_f_sch_sch2(val_str(it))] = true;
                }
                if (kd) yyjson_doc_free(kd);
                int inter = 0;
                for (const auto &k : m_kws) if (kw_set.count(k.first)) ++inter;
                if (inter) score += 20 + inter;
            }
            if (score > 0) scored.push_back(SPScore{score, mid});
        }
        std::sort(scored.begin(), scored.end(), [](const SPScore &a, const SPScore &b) {
            if (a.score != b.score) return a.score > b.score;
            return a.mid < b.mid;
        });
        size_t n = scored.size() < 50 ? scored.size() : 50;
        for (size_t i = 0; i < n; ++i) ch_hits["symbol_path"].push_back(scored[i].mid);
    }

    // 4. vector channel skipped (Python VectorIndex SPI not used in native engine).
    // 5. reverse_lookup direct hits when path + span supplied
    if (!path_param.empty() && has_span) {
        yyjson_mut_doc *spd = new_doc();
        yyjson_mut_val *sp = mut_obj(spd);
        obj_put(spd, sp, "path", mut_str(spd, path_param));
        obj_put(spd, sp, "start_line", mut_int(spd, start_line));
        obj_put(spd, sp, "end_line", mut_int(spd, end_line));
        obj_put(spd, sp, "rev", mut_str(spd, rev));
        obj_put(spd, sp, "top_k", mut_int(spd, 50));
        yyjson_mut_val *ls = mut_arr(spd);
        for (const auto &lc : life_v) arr_push(spd, ls, mut_str(spd, lc));
        obj_put(spd, sp, "lifecycles", ls);
        yyjson_doc *spd_imm = json_parse(json_stringify(sp));
        free_doc(spd);
        Res<yyjson_mut_val *> rl;
        if (spd_imm) rl = m_reverse_lookup(doc, yyjson_doc_get_root(spd_imm));
        if (spd_imm) yyjson_doc_free(spd_imm);
        if (rl.ok) {
            yyjson_mut_val *dir_arr = yyjson_mut_obj_getn(rl.value, "direct", 6);
            size_t dn = dir_arr && yyjson_mut_is_arr(dir_arr) ? yyjson_mut_arr_size(dir_arr) : 0;
            for (size_t i = 0; i < dn; ++i) {
                KStr mid = m_str_f_sch_sch2(yyjson_mut_arr_get(dir_arr, i), "memory_id");
                if (!base_rows.count(mid)) continue;
                auto &vec = ch_hits["reverse_lookup"];
                bool dup = false;
                for (const auto &x : vec) if (x == mid) { dup = true; break; }
                if (!dup) vec.push_back(mid);
            }
        }
    }

    // 6. graph channel
    if (include_graph) {
        kimix::vector<KStr> seeds;
        for (size_t i = 0; i < ch_hits["bm25_word"].size() && i < 5; ++i) seeds.push_back(ch_hits["bm25_word"][i]);
        for (size_t i = 0; i < ch_hits["symbol_path"].size() && i < 5; ++i) seeds.push_back(ch_hits["symbol_path"][i]);
        kimix::map<KStr, bool> seen_nb;
        for (const auto &sid : seeds) {
            auto qr = db_exec(db.raw,
                "SELECT src_id, dst_id FROM memory_links WHERE (src_id = ? OR dst_id = ?) AND rel IN ('related', 'supports') ORDER BY src_id, dst_id LIMIT 20",
                {SqlVal::text(sid), SqlVal::text(sid)});
            if (qr.ok) {
                for (const auto &r : qr.rows) {
                    KStr other = cell_str(r, 0) == sid ? cell_str(r, 1) : cell_str(r, 0);
                    if (base_rows.count(other) && other != sid && !seen_nb.count(other)) {
                        seen_nb[other] = true;
                        ch_hits["graph"].push_back(other);
                        if (ch_hits["graph"].size() >= 30) break;
                    }
                }
            }
        }
    }

    // RRF fusion in fixed channel order.
    kimix::map<KStr, double> rrf;
    kimix::map<KStr, int64_t> ranks[6];
    for (int c = 0; c < 6; ++c) {
        double w = ch_weights[c];
        const auto &vec = ch_hits[ch_names[c]];
        for (size_t idx = 0; idx < vec.size(); ++idx) {
            int64_t rank = static_cast<int64_t>(idx) + 1;
            const KStr &mid = vec[idx];
            ranks[c][mid] = rank;
            double contrib = w / (60.0 + static_cast<double>(rank));
            auto it = rrf.find(mid);
            if (it == rrf.end()) rrf[mid] = contrib;
            else it->second = it->second + contrib;
        }
    }

    if (rrf.empty()) {
        yyjson_mut_val *out = mut_obj(doc);
        obj_put(doc, out, "cards", mut_arr(doc));
        obj_put(doc, out, "count", mut_int(doc, 0));
        obj_put(doc, out, "token_estimate", mut_int(doc, 0));
        obj_put(doc, out, "token_budget", mut_int(doc, token_budget));
        obj_put(doc, out, "mode", mut_str(doc, mode));
        return ok_val<yyjson_mut_val *>(out);
    }

    auto ts_r = resolve_snapshot(rev);
    if (!ts_r.ok) return err_val<yyjson_mut_val *>(ts_r.err.code, ts_r.err.message, ts_r.err.details_json);
    SnapshotData target_snap = ts_r.value;

    kimix::map<KStr, bool> fresh_allowed;
    const yyjson_val *fa_v = obj_get(p, "freshness");
    if (fa_v && yyjson_is_arr(fa_v)) {
        size_t i = 0, m = 0; yyjson_val *it = nullptr;
        yyjson_arr_foreach(fa_v, i, m, it) fresh_allowed[val_str(it)] = true;
    } else {
        if (mode == "history") { fresh_allowed["fresh"] = fresh_allowed["unknown"] = fresh_allowed["drifted"] = fresh_allowed["broken"] = true; }
        else { fresh_allowed["fresh"] = fresh_allowed["unknown"] = fresh_allowed["drifted"] = true; }
    }

    kimix::vector<CardWrap> scored_items;
Tx fresh_tx(db.raw);
    for (const auto &kv : rrf) {
        const KStr &mid = kv.first;
        const Row &mr = base_rows[mid];
        KStr kind = cell_str(mr, 3);
        yyjson_mut_val *mem_m = mem_row_to_mut(doc, mr, false);
        yyjson_doc *mmd = json_parse(json_stringify(mem_m));
        FreshInfo fi;
        if (mmd) {
            compute_freshness(doc, yyjson_doc_get_root(mmd), target_snap, fi);
            yyjson_doc_free(mmd);
        }
        double fresh_val = (mode == "history" && kind == "task_summary") ? 1.0 : freshness_factor_f_sch_sch2(fi.freshness);
        if (!fresh_allowed.count(fi.freshness) && !(mode == "history" && kind == "task_summary")) continue;

        yyjson_mut_val *why_arr = mut_arr(doc);
        for (int c = 0; c < 6; ++c) if (ranks[c].count(mid)) arr_push(doc, why_arr, mut_str(doc, ch_names[c]));

        double mult = 1.0;
        auto sp_it = ranks[2].find(mid);
        if (sp_it != ranks[2].end() && sp_it->second <= 3 && !symbols.empty()) {
            mult = mult * 1.25;
            arr_push(doc, why_arr, mut_str(doc, "symbol_match"));
        }
        if (ranks[4].count(mid)) {
            mult = mult * 1.25;
            arr_push(doc, why_arr, mut_str(doc, "anchor_overlap"));
        }

        double scope_mult = 1.0;
        yyjson_doc *scd = json_parse(cell_str(mr, 8));
        if (scd) {
            const yyjson_val *sc_root = yyjson_doc_get_root(scd);
            const yyjson_val *globs = obj_get(sc_root, "path_globs");
            kimix::vector<KStr> qpaths;
            if (!path_param.empty()) qpaths.push_back(path_param);
            for (const auto &pt : paths) qpaths.push_back(pt);
            if (globs && yyjson_is_arr(globs) && yyjson_arr_size(globs) > 0 && !qpaths.empty()) {
                bool ghit = false;
                size_t gi = 0, gm = 0; yyjson_val *gv = nullptr;
                yyjson_arr_foreach(globs, gi, gm, gv) {
                    KStr g = val_str(gv);
                    for (const auto &qp : qpaths) if (path_glob_match(g, qp)) { ghit = true; break; }
                    if (ghit) break;
                }
                if (ghit) { scope_mult = scope_mult * 1.2; arr_push(doc, why_arr, mut_str(doc, "path_scope")); }
            }
            const yyjson_val *stt = obj_get(sc_root, "task_types");
            if (stt && yyjson_is_arr(stt) && !task_types.empty()) {
                bool thit = false;
                size_t ti = 0, tm = 0; yyjson_val *tv = nullptr;
                yyjson_arr_foreach(stt, ti, tm, tv) {
                    KStr s = val_str(tv);
                    for (const auto &tt : task_types) if (s == tt) { thit = true; break; }
                    if (thit) break;
                }
                if (thit) { scope_mult = scope_mult * 1.2; arr_push(doc, why_arr, mut_str(doc, "task_type_scope")); }
            }
            yyjson_doc_free(scd);
        }

        yyjson_doc *bd0 = json_parse(cell_str(mr, 6));
        KStr preview400 = bd0 ? rule_preview(kind, yyjson_doc_get_root(bd0), 400) : KStr();
        if (bd0) yyjson_doc_free(bd0);
        double final_score = kv.second * mult * scope_mult * fresh_val;
        double imp = cell_real(mr, 13);
        KStr tl = cell_str(mr, 11);
        if (tl == "untrusted_import") arr_push(doc, why_arr, mut_str(doc, "reference_data_only"));
        scored_items.push_back(CardWrap{why_arr, fi.obs_map, cell_str(mr, 4) + " " + preview400, mid, fi.freshness, final_score, imp});
    }

    fresh_tx.commit();
    std::sort(scored_items.begin(), scored_items.end(), [](const CardWrap &a, const CardWrap &b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.importance != b.importance) return a.importance > b.importance;
        return a.id < b.id;
    });

    size_t scan_n = static_cast<size_t>(top_k * 4) > size_t(50) ? static_cast<size_t>(top_k * 4) : size_t(50);
    if (scan_n > scored_items.size()) scan_n = scored_items.size();
    kimix::vector<const CardWrap *> selected_items;
    kimix::vector<kimix::map<KStr, bool>> selected_sets;
    for (size_t i = 0; i < scan_n; ++i) {
        auto toks_v = identifier_tokens(scored_items[i].dedup_text);
        kimix::map<KStr, bool> toks;
        for (const auto &t : toks_v) toks[t] = true;
        bool dup = false;
        for (const auto &prev : selected_sets) {
            size_t inter = 0, uni = 0;
            for (const auto &k : toks) { if (prev.count(k.first)) ++inter; }
            uni = toks.size() + prev.size() - inter;
            double sim = uni ? (static_cast<double>(inter) / static_cast<double>(uni)) : (toks.empty() && prev.empty() ? 1.0 : 0.0);
            if (sim >= 0.85) { dup = true; break; }
        }
        if (dup) continue;
        selected_items.push_back(&scored_items[i]);
        selected_sets.push_back(std::move(toks));
        if (static_cast<int64_t>(selected_items.size()) >= top_k) break;
    }

    yyjson_mut_val *packed = mut_arr(doc);
    int64_t used_tokens = 0;
    int64_t budget = token_budget > 1 ? token_budget : 1;
    for (const CardWrap *sel : selected_items) {
        const Row &mr = base_rows[sel->id];
        const KStr &mid = sel->id;
        KStr kind = cell_str(mr, 3);
        KStr tl = cell_str(mr, 11);
        yyjson_mut_val *warnings = mut_arr(doc);
        if (sel->freshness == "drifted") arr_push(doc, warnings, mut_str(doc, "Anchored code changed since the last verified revision and has not been re-verified."));
        else if (sel->freshness == "broken") arr_push(doc, warnings, mut_str(doc, "Memory anchors are broken or contradicted; verify before relying on this guidance."));
        yyjson_mut_val *anc_links = db.memory_anchors_arr(doc, mid, true);
        size_t anc_cnt = anc_links ? yyjson_mut_arr_size(anc_links) : 0;
        if ((kind == "lesson" || kind == "experience" || kind == "pitfall") && anc_cnt == 0) {
            arr_push(doc, warnings, mut_str(doc, "Unanchored guidance (no verifiable code anchor bound)."));
        }
        yyjson_mut_val *a_cards = mut_arr(doc);
        for (size_t i = 0; i < anc_cnt && i < 4; ++i) {
            yyjson_mut_val *a = yyjson_mut_arr_get(anc_links, i);
            KStr aid = m_str_f_sch_sch2(a, "id");
            yyjson_mut_val *obs = sel->obs_map ? yyjson_mut_obj_getn(sel->obs_map, aid.data(), aid.size()) : nullptr;
            yyjson_mut_val *ac = mut_obj(doc);
            KStr op = obs ? m_str_f_sch_sch2(obs, "path") : KStr();
            KStr ap = m_str_f_sch_sch2(a, "path");
            obj_put(doc, ac, "path", !op.empty() ? mut_str(doc, op) : (ap.empty() ? yyjson_mut_null(doc) : mut_str(doc, ap)));
            yyjson_mut_val *cur_l = mut_arr(doc);
            yyjson_mut_val *osl = obs ? yyjson_mut_obj_getn(obs, "start_line", 10) : nullptr;
            if (obs && osl && !yyjson_mut_is_null(osl)) {
                arr_push(doc, cur_l, mut_or_null_sch2(doc, osl));
                arr_push(doc, cur_l, mut_or_null_sch2(doc, yyjson_mut_obj_getn(obs, "end_line", 8)));
            } else {
                arr_push(doc, cur_l, mut_or_null_sch2(doc, yyjson_mut_obj_getn(a, "start_line", 10)));
                arr_push(doc, cur_l, mut_or_null_sch2(doc, yyjson_mut_obj_getn(a, "end_line", 8)));
            }
            obj_put(doc, ac, "current_lines", cur_l);
            yyjson_mut_val *vl = mut_arr(doc);
            arr_push(doc, vl, mut_or_null_sch2(doc, yyjson_mut_obj_getn(a, "start_line", 10)));
            arr_push(doc, vl, mut_or_null_sch2(doc, yyjson_mut_obj_getn(a, "end_line", 8)));
            obj_put(doc, ac, "verified_lines", vl);
            obj_put(doc, ac, "observation", mut_str(doc, obs ? m_str_f_sch_sch2(obs, "match_state") : KStr("unprojected")));
            arr_push(doc, a_cards, ac);
        }
        yyjson_mut_val *v_rev_val = nullptr;
        if (anc_cnt > 0) {
            yyjson_mut_val *first_a = yyjson_mut_arr_get(anc_links, 0);
            KStr vr = m_str_f_sch_sch2(first_a, "verified_rev_id");
            if (vr.size() > 16 && vr.substr(0, 7) == "commit:") vr = ksub(vr, 0, 23);
            v_rev_val = mut_str(doc, vr);
        } else v_rev_val = yyjson_mut_null(doc);
        yyjson_doc *bd = json_parse(cell_str(mr, 6));
        KStr preview = bd ? rule_preview(kind, yyjson_doc_get_root(bd), 200) : KStr();
        if (bd) yyjson_doc_free(bd);

        yyjson_mut_val *card = mut_obj(doc);
        obj_put(doc, card, "id", mut_str(doc, mid));
        obj_put(doc, card, "kind", mut_str(doc, kind));
        obj_put(doc, card, "title", mut_str(doc, cell_str(mr, 4)));
        obj_put(doc, card, "rule_preview", mut_str(doc, preview));
        obj_put(doc, card, "version", mut_int(doc, cell_int(mr, 14)));
        obj_put(doc, card, "lifecycle", mut_str(doc, cell_str(mr, 9)));
        obj_put(doc, card, "freshness", mut_str(doc, sel->freshness));
        obj_put(doc, card, "verified_rev", v_rev_val);
        obj_put(doc, card, "trust_level", mut_str(doc, tl));
        obj_put(doc, card, "why_matched", sel->why_arr);
        obj_put(doc, card, "anchors", a_cards);
        obj_put(doc, card, "warnings", warnings);
        obj_put(doc, card, "importance", mut_real(doc, sel->importance));
        obj_put(doc, card, "updated_at", mut_str(doc, cell_str(mr, 19)));
        obj_put(doc, card, "score", mut_real(doc, sel->score));

        KStr cs = json_stringify_sorted(card);
        int64_t est = static_cast<int64_t>(cs.size() / 4);
        if (est < 1) est = 1;
        if (yyjson_mut_arr_size(packed) > 0 && used_tokens + est > budget) continue;
        if (yyjson_mut_arr_size(packed) == 0 && est > budget && budget < est / 2) break;
        arr_push(doc, packed, card);
        used_tokens += est;
    }

    yyjson_mut_val *out = mut_obj(doc);
    obj_put(doc, out, "cards", packed);
    obj_put(doc, out, "count", mut_int(doc, static_cast<int64_t>(yyjson_mut_arr_size(packed))));
    obj_put(doc, out, "token_estimate", mut_int(doc, used_tokens));
    obj_put(doc, out, "token_budget", mut_int(doc, budget));
    obj_put(doc, out, "mode", mut_str(doc, mode));
    return ok_val<yyjson_mut_val *>(out);
}

Res<yyjson_mut_val *> MemoryService::m_evaluate_change(yyjson_mut_doc *doc, const yyjson_val *p) {
    KStr base = obj_str(p, "base", "");
    KStr target = obj_str(p, "target", "worktree");
    if (target.empty()) target = "worktree";
    const yyjson_val *pol = obj_get(p, "policy");

    kimix::vector<KStr> relations = {"applies_to", "tested_by"}, strengths = {"explicit", "symbol"}, lifecycles = {"active"};
    if (pol && yyjson_is_obj(pol)) {
        if (obj_get(pol, "relations") && !yyjson_is_null(obj_get(pol, "relations"))) { relations.clear(); json_str_array_f_sch_sch2(obj_get(pol, "relations"), relations); }
        if (obj_get(pol, "strengths") && !yyjson_is_null(obj_get(pol, "strengths"))) { strengths.clear(); json_str_array_f_sch_sch2(obj_get(pol, "strengths"), strengths); }
        if (obj_get(pol, "lifecycles") && !yyjson_is_null(obj_get(pol, "lifecycles"))) { lifecycles.clear(); json_str_array_f_sch_sch2(obj_get(pol, "lifecycles"), lifecycles); }
    }
    bool inc_ind = pol && obj_bool(pol, "include_indirect", false);
    if (inc_ind) {
        bool has_ce = false; for (const auto &r : relations) if (r == "counterexample") has_ce = true;
        if (!has_ce) relations.push_back("counterexample");
    }

    auto bs_r = resolve_snapshot(base);
    if (!bs_r.ok) return err_val<yyjson_mut_val *>(bs_r.err.code, bs_r.err.message, bs_r.err.details_json);
    auto ts_r = resolve_snapshot(target);
    if (!ts_r.ok) return err_val<yyjson_mut_val *>(ts_r.err.code, ts_r.err.message, ts_r.err.details_json);
    SnapshotData base_snap = bs_r.value, target_snap = ts_r.value;
    kimix::vector<ChangedFile> files;
    if (base_snap.kind == "worktree" || target.substr(0, 3) == "ws:") {
        auto changes = changed_files_at(base_snap, target_snap);
        if (!changes.ok) return Res<yyjson_mut_val *>{false, nullptr, changes.err};
        files = std::move(changes.value);
    } else {
        files = changed_files_between(repo, base_snap.commit_sha, target_snap.has_commit_sha ? target_snap.commit_sha : KStr("worktree"));
    }

    yyjson_mut_val *files_json = mut_arr(doc);
    kimix::map<KStr, bool> changed_paths;
    kimix::map<KStr, KStr> status_by_path;
    for (const auto &f : files) {
        yyjson_mut_val *fo = mut_obj(doc);
        obj_put(doc, fo, "path", mut_str(doc, f.path));
        obj_put(doc, fo, "status", mut_str(doc, f.status));
        if (f.has_old_path) { obj_put(doc, fo, "old_path", mut_str(doc, f.old_path)); changed_paths[f.old_path] = true; }
        changed_paths[f.path] = true;
        status_by_path[f.path] = f.status;
        arr_push(doc, files_json, fo);
    }

    kimix::map<KStr, bool> obs_extra_ids;
    for (const auto &kv : changed_paths) {
        auto qr = db_exec(db.raw, "SELECT DISTINCT anchor_id FROM anchor_observations WHERE path = ?", {SqlVal::text(kv.first)});
        if (qr.ok) for (const auto &r : qr.rows) obs_extra_ids[cell_str(r, 0)] = true;
    }

    // Candidate SQL rows (m 8 cols, a 17 cols, tail 4 -> 29 cols).
    KStr a_cols;
    for (int i = 0; i < 17; ++i) { if (i) a_cols.push_back(','); a_cols.append("a."); a_cols.append(kAncCols[i]); }
    Params qparams;
    KStr life_in = join_sql_in_f_sch_sch2(lifecycles, qparams);
    KStr rel_in = join_sql_in_f_sch_sch2(relations, qparams);
    KStr str_in = join_sql_in_f_sch_sch2(strengths, qparams);
    // Placeholders order in SQL must match bind order: lifecycles, relations, strengths.
    KStr sql = "SELECT m.id, m.kind, m.title, m.version, m.lifecycle, m.body_json, m.created_at, m.last_verified_at, " + a_cols +
               ", l.rel, l.role, l.strength, l.weight FROM memory_anchors l JOIN memories m ON m.id = l.memory_id JOIN anchors a ON a.id = l.anchor_id WHERE m.lifecycle IN (" +
               life_in + ") AND l.rel IN (" + rel_in + ") AND l.strength IN (" + str_in + ") ORDER BY m.id, a.id, l.rel";
    auto qr = db_exec(db.raw, sql, qparams);

    kimix::vector<yyjson_mut_val *> cands;
    kimix::map<KStr, int64_t> hint_counts = {{"H0_RELOCATED", 0}, {"H1_CONTEXT", 0}, {"H2_MODIFIED", 0}, {"H3_MISSING", 0}, {"H4_CONTRADICTED", 0}};
    kimix::map<KStr, bool> neg_cache;
    kimix::map<KStr, std::pair<KStr, KStr>> text_cache; // found flag encoded by map presence? use separate maps
    kimix::map<KStr, bool> text_old_found, text_new_found;
    kimix::map<KStr, kimix::vector<DiffHunk>> hunks_cache;

    auto get_texts = [&](const KStr &lookup_p) {
        if (!text_cache.count(lookup_p)) {
            bool of = false, nf = false;
            KStr ot = file_text_at(base_snap, lookup_p, of);
            KStr nt = file_text_at(target_snap, lookup_p, nf);
            text_cache[lookup_p] = {ot, nt};
            text_old_found[lookup_p] = of;
            text_new_found[lookup_p] = nf;
        }
    };

    const char *hint_order_arr[5] = {"H4_CONTRADICTED", "H3_MISSING", "H2_MODIFIED", "H0_RELOCATED", "H1_CONTEXT"};

    if (qr.ok) {
        for (const auto &r : qr.rows) {
            Row arow(r.begin() + 8, r.begin() + 25);
            KStr apath = cell_str(arow, 3);
            bool has_apath = !cell_is_null(arow, 3) && !apath.empty();
            KStr aid = cell_str(arow, 0), akind = cell_str(arow, 2);
            bool relevant = (has_apath && changed_paths.count(apath)) || obs_extra_ids.count(aid);
            if (!relevant && akind == "path_glob" && has_apath) {
                for (const auto &cp : changed_paths) if (path_glob_match(apath, cp.first)) { relevant = true; break; }
            }
            if (!relevant) continue;

            yyjson_mut_val *amut = anchor_row_to_mut(doc, arow);
            yyjson_doc *amd = json_parse(json_stringify(amut));
            yyjson_mut_val *obs = nullptr;
            if (amd) {
                auto pr = project_anchor(doc, yyjson_doc_get_root(amd), target_snap, true, true);
                if (pr.ok) obs = pr.value;
                yyjson_doc_free(amd);
            }
            if (!obs) continue;
            KStr mstate = m_str_f_sch_sch2(obs, "match_state");

            bool has_s = !cell_is_null(arow, 4), has_e = !cell_is_null(arow, 5);
            int64_t s_l = cell_int(arow, 4), e_l = cell_int(arow, 5);
            int64_t overlap_lines = 0;
            double overlap_ratio = 0.0;
            bool old_found_ap = false, new_found_ap = false;
            KStr lookup_p = obs ? m_str_f_sch_sch2(obs, "path") : KStr();
            if (lookup_p.empty()) lookup_p = apath;
            if (has_apath) {
                get_texts(lookup_p);
                old_found_ap = text_old_found[lookup_p];
                new_found_ap = text_new_found[lookup_p];
                if (old_found_ap && new_found_ap && has_s && has_e && akind != "file") {
                    if (!hunks_cache.count(lookup_p)) hunks_cache[lookup_p] = diff_hunks_from_texts(text_cache[lookup_p].first, text_cache[lookup_p].second);
                    const auto &hunks = hunks_cache[lookup_p];
                    for (const auto &h : hunks) {
                        if (h.old_len <= 0) continue;
                        int64_t lo = h.old_start > s_l ? h.old_start : s_l;
                        int64_t hi_o = h.old_start + h.old_len - 1;
                        int64_t hi = hi_o < e_l ? hi_o : e_l;
                        if (hi >= lo) overlap_lines += hi - lo + 1;
                    }
                }
            }
            int64_t span_len = (has_s && has_e) ? (e_l - s_l + 1) : 0;
            overlap_ratio = span_len > 0 ? (static_cast<double>(overlap_lines) / static_cast<double>(span_len)) : 0.0;

            KStr bound_nh = cell_str(arow, 13); // a.norm hash index? Verify indices below:
            // arow cols: id=0, repo=1, kind=2, path=3, start=4, end=5, byte_s=6, byte_e=7, sym=8, watch=9, vid=10, blob=11, range=12, norm=13, sig=14, excerpt=15, ver=16.
            KStr obs_nh = m_str_f_sch_sch2(obs, "norm_hash");
            bool norm_hash_changed = (!bound_nh.empty() && !obs_nh.empty() && bound_nh != obs_nh) || mstate == "modified" || mstate == "partial";
            KStr bound_sh = cell_str(arow, 14);
            bool sig_hash_changed = !cell_is_null(arow, 14) && (bound_sh != m_str_f_sch_sch2(obs, "sig_hash"));

            bool symbol_missing = false;
            KStr cur_status = status_by_path.count(apath) ? status_by_path[apath] : KStr();
            bool file_deleted = (has_apath && cur_status == "D") || (mstate == "deleted" && (!has_apath || !new_found_ap));
            // Python new_t variable from _anchor_texts_for_hunks (None when lookup not run or file absent).
            if (!has_apath) new_found_ap = false;

            yyjson_mut_val *moved_obj = nullptr;
            if (mstate == "moved_candidate" && !m_str_f_sch_sch2(obs, "candidate_path").empty()) {
                moved_obj = mut_obj(doc);
                obj_put(doc, moved_obj, "path", mut_str(doc, m_str_f_sch_sch2(obs, "candidate_path")));
                obj_put(doc, moved_obj, "start_line", mut_or_null_sch2(doc, yyjson_mut_obj_getn(obs, "candidate_start_line", 20)));
                obj_put(doc, moved_obj, "end_line", mut_or_null_sch2(doc, yyjson_mut_obj_getn(obs, "candidate_end_line", 18)));
            }

            KStr mid = cell_str(r, 0);
            if (!neg_cache.count(mid)) {
                KStr lv = cell_is_null(r, 7) ? cell_str(r, 6) : cell_str(r, 7);
                neg_cache[mid] = has_negative_signal(mid, lv);
            }
            bool feedback_signals = neg_cache[mid];
            bool watched_changed = (cell_str(arow, 9) == "signature" && !bound_sh.empty()) ? sig_hash_changed : norm_hash_changed;

            KStr hint;
            if (feedback_signals) hint = "H4_CONTRADICTED";
            else if (file_deleted || mstate == "deleted" || mstate == "moved_candidate" || mstate == "ambiguous" || symbol_missing) hint = "H3_MISSING";
            else if (watched_changed) hint = "H2_MODIFIED";
            else if (mstate == "shifted" || (!m_str_f_sch_sch2(obs, "path").empty() && m_str_f_sch_sch2(obs, "path") != apath)) hint = "H0_RELOCATED";
            else hint = "H1_CONTEXT";

            KStr fresh = (file_deleted || symbol_missing || mstate == "deleted" || mstate == "moved_candidate" || mstate == "ambiguous") ? "broken" : ((mstate == "modified" || mstate == "partial" || watched_changed || feedback_signals) ? "drifted" : "fresh");
            KStr excerpt = cell_str(arow, 15);
            if (excerpt.size() > 2000) excerpt = ksub(excerpt, 0, 2000);
            KStr diff_p = m_str_f_sch_sch2(obs, "path");
            if (diff_p.empty()) diff_p = apath;
            KStr diff_ex;
            if (has_apath && (old_found_ap || new_found_ap)) {
                auto hit = hunks_cache.find(diff_p);
                diff_ex = hunk_lines_text_f_sch_sch2(hit != hunks_cache.end() ? hit->second : kimix::vector<DiffHunk>{}, diff_p);
            }

            yyjson_mut_val *cand = mut_obj(doc);
            obj_put(doc, cand, "memory_id", mut_str(doc, mid));
            obj_put(doc, cand, "memory_version", mut_int(doc, cell_int(r, 3)));
            obj_put(doc, cand, "title", mut_str(doc, cell_str(r, 2)));
            obj_put(doc, cand, "kind", mut_str(doc, cell_str(r, 1)));
            obj_put(doc, cand, "lifecycle", mut_str(doc, cell_str(r, 4)));
            obj_put(doc, cand, "anchor_id", mut_str(doc, aid));
            obj_put(doc, cand, "rel", mut_str(doc, cell_str(r, 25)));
            obj_put(doc, cand, "role", mut_str(doc, cell_str(r, 26)));
            obj_put(doc, cand, "strength", mut_str(doc, cell_str(r, 27)));
            obj_put(doc, cand, "weight", mut_real(doc, cell_real(r, 28)));
            obj_put(doc, cand, "watch_scope", mut_str(doc, cell_str(arow, 9)));
            obj_put(doc, cand, "freshness", mut_str(doc, fresh));
            obj_put(doc, cand, "hint_level", mut_str(doc, hint));
            obj_put(doc, cand, "overlap_lines", mut_int(doc, overlap_lines));
            obj_put(doc, cand, "overlap_ratio", mut_real(doc, overlap_ratio));
            obj_put(doc, cand, "match_state", mut_str(doc, mstate));
            obj_put(doc, cand, "norm_hash_changed", mut_bool(doc, norm_hash_changed));
            obj_put(doc, cand, "sig_hash_changed", mut_bool(doc, sig_hash_changed));
            obj_put(doc, cand, "file_deleted", mut_bool(doc, file_deleted));
            obj_put(doc, cand, "symbol_missing", mut_bool(doc, symbol_missing));
            obj_put(doc, cand, "moved_candidate", moved_obj ? moved_obj : yyjson_mut_null(doc));
            obj_put(doc, cand, "feedback_signals", mut_bool(doc, feedback_signals));
            obj_put(doc, cand, "current_path", mut_str(doc, m_str_f_sch_sch2(obs, "path").empty() ? apath : m_str_f_sch_sch2(obs, "path")));
            yyjson_mut_val *cl = mut_arr(doc);
            arr_push(doc, cl, mut_or_null_sch2(doc, yyjson_mut_obj_getn(obs, "start_line", 10)));
            arr_push(doc, cl, mut_or_null_sch2(doc, yyjson_mut_obj_getn(obs, "end_line", 8)));
            obj_put(doc, cand, "current_lines", cl);
            yyjson_mut_val *vl = mut_arr(doc);
            arr_push(doc, vl, has_s ? mut_int(doc, s_l) : yyjson_mut_null(doc));
            arr_push(doc, vl, has_e ? mut_int(doc, e_l) : yyjson_mut_null(doc));
            obj_put(doc, cand, "verified_lines", vl);
            obj_put(doc, cand, "verified_rev_id", mut_str(doc, cell_str(arow, 10)));
            obj_put(doc, cand, "target_rev_id", mut_str(doc, target_snap.snapshot_id));
            obj_put(doc, cand, "before_excerpt", mut_str(doc, excerpt));
            obj_put(doc, cand, "diff_excerpt", mut_str(doc, diff_ex));
            cands.push_back(cand);
            hint_counts[hint] += 1;
        }
    }

    auto hint_rank = [](KStrView h) -> int {
        if (h == "H4_CONTRADICTED") return 0;
        if (h == "H3_MISSING") return 1;
        if (h == "H2_MODIFIED") return 2;
        if (h == "H0_RELOCATED") return 3;
        if (h == "H1_CONTEXT") return 4;
        return 9;
    };
    std::sort(cands.begin(), cands.end(), [&](yyjson_mut_val *a, yyjson_mut_val *b) {
        int ra = hint_rank(m_str_f_sch_sch2(a, "hint_level")), rb = hint_rank(m_str_f_sch_sch2(b, "hint_level"));
        if (ra != rb) return ra < rb;
        if (m_str_f_sch_sch2(a, "memory_id") != m_str_f_sch_sch2(b, "memory_id")) return m_str_f_sch_sch2(a, "memory_id") < m_str_f_sch_sch2(b, "memory_id");
        if (m_str_f_sch_sch2(a, "anchor_id") != m_str_f_sch_sch2(b, "anchor_id")) return m_str_f_sch_sch2(a, "anchor_id") < m_str_f_sch_sch2(b, "anchor_id");
        return m_str_f_sch_sch2(a, "rel") < m_str_f_sch_sch2(b, "rel");
    });

    bool persist_inbox = obj_bool(p, "persist_inbox", false);
    yyjson_mut_val *batch_id_val = yyjson_mut_null(doc);
    yyjson_mut_val *cand_arr = mut_arr(doc);
    for (auto *c : cands) arr_push(doc, cand_arr, c);

    KStr policy_json = pol ? canonical_imm_json_f_sch_sch2(pol) : "{}";
    if (persist_inbox) {
        KStr bid = new_hex_id("ib");
        Tx tx(db.raw);
        db_exec(db.raw,
            "INSERT INTO impact_batches (batch_id, repo_id, base_rev_id, target_rev_id, policy_json, status, created_at) VALUES (?, ?, ?, ?, ?, 'open', ?)",
            {SqlVal::text(bid), SqlVal::text(repo_id_s), SqlVal::text(base), SqlVal::text(target_snap.snapshot_id), SqlVal::text(policy_json), SqlVal::text(now_iso())});
        for (auto *c : cands) {
            db_exec(db.raw,
                "INSERT OR REPLACE INTO impact_items (batch_id, memory_id, anchor_id, hint_level, facts_json, status, resolution_json, updated_at) VALUES (?, ?, ?, ?, ?, 'pending', NULL, ?)",
                {SqlVal::text(bid), SqlVal::text(m_str_f_sch_sch2(c, "memory_id")), SqlVal::text(m_str_f_sch_sch2(c, "anchor_id")), SqlVal::text(m_str_f_sch_sch2(c, "hint_level")),
                 SqlVal::text(json_stringify_sorted(c)), SqlVal::text(now_iso())});
        }
        tx.commit();
        batch_id_val = mut_str(doc, bid);
    }

    yyjson_mut_val *hc_obj = mut_obj(doc);
    for (const char *h : {"H0_RELOCATED", "H1_CONTEXT", "H2_MODIFIED", "H3_MISSING", "H4_CONTRADICTED"}) {
        obj_put(doc, hc_obj, h, mut_int(doc, hint_counts[h]));
    }

    yyjson_mut_val *out = mut_obj(doc);
    obj_put(doc, out, "base", mut_str(doc, base));
    obj_put(doc, out, "target", mut_str(doc, target));
    obj_put(doc, out, "base_snapshot_id", mut_str(doc, base_snap.snapshot_id));
    obj_put(doc, out, "target_snapshot_id", mut_str(doc, target_snap.snapshot_id));
    obj_put(doc, out, "repo_id", mut_str(doc, repo_id_s));
    obj_put(doc, out, "files", files_json);
    obj_put(doc, out, "candidates", cand_arr);
    obj_put(doc, out, "candidate_count", mut_int(doc, static_cast<int64_t>(cands.size())));
    obj_put(doc, out, "hint_counts", hc_obj);
    obj_put(doc, out, "batch_id", batch_id_val);
    (void)hint_order_arr;
    return ok_val<yyjson_mut_val *>(out);
}

Res<yyjson_mut_val *> MemoryService::m_resolve_impacts(yyjson_mut_doc *doc, const yyjson_val *p) {
    const yyjson_val *decs = obj_get(p, "decisions");
    KStr ea = eff_actor(obj_str(p, "actor", ""));
    KStr er = eff_role(obj_str(p, "actor_role", ""));
    KStr batch_id = obj_str(p, "batch_id", "");

    yyjson_mut_val *results = mut_arr(doc);
    yyjson_mut_val *counts = mut_obj(doc);
    int64_t c_ok = 0, c_conflict = 0, c_nf = 0, c_denied = 0, c_err = 0, c_def = 0;

    kimix::map<KStr, int64_t> kept_versions;
    if (decs && yyjson_is_arr(decs)) {
        size_t di = 0, dm = 0;
        yyjson_val *d = nullptr;
        yyjson_arr_foreach(decs, di, dm, d) {
            KStr action = obj_str(d, "action", "");
            KStr mid = obj_str(d, "memory_id", "");
            KStr reason = obj_str(d, "reason", "");
            if (reason.empty()) reason = "resolve_impacts " + action;

            yyjson_mut_val *entry = mut_obj(doc);
            obj_put(doc, entry, "memory_id", mut_str(doc, mid));
            obj_put(doc, entry, "action", mut_str(doc, action));

            bool is_known = action == "keep" || action == "rebind" || action == "patch" || action == "supersede" || action == "archive" || action == "delete" || action == "defer";
            if (!is_known) {
                obj_put(doc, entry, "status", mut_str(doc, "error"));
                yyjson_mut_val *eo = mut_obj(doc);
                obj_put(doc, eo, "code", mut_str(doc, "validation_error"));
                obj_put(doc, eo, "message", mut_str(doc, "Unknown impact action: " + action));
                obj_put(doc, eo, "details", mut_obj(doc));
                obj_put(doc, entry, "error", eo);
                c_err += 1;
                arr_push(doc, results, entry);
                continue;
            }

            if (action == "defer") {
                obj_put(doc, entry, "result", mut_obj(doc));
                obj_put(doc, yyjson_mut_obj_getn(entry, "result", 6), "deferred", mut_bool(doc, true));
                obj_put(doc, yyjson_mut_obj_getn(entry, "result", 6), "memory_id", mut_str(doc, mid));
                obj_put(doc, entry, "status", mut_str(doc, "deferred"));
                c_def += 1;
            } else {
                // Build sub-params mut obj in local sub_doc then pass via immutable json into method writing to doc.
                yyjson_mut_doc *sd = new_doc();
                yyjson_mut_val *sp = mut_obj(sd);
                obj_put(sd, sp, "id", mut_str(sd, mid));
                if (obj_get(d, "base_version") && !yyjson_is_null(obj_get(d, "base_version"))) obj_put(sd, sp, "base_version", clone_to_mut(sd, obj_get(d, "base_version")));
                else obj_put(sd, sp, "base_version", yyjson_mut_null(sd));
                obj_put(sd, sp, "actor", mut_str(sd, ea));
                obj_put(sd, sp, "actor_role", mut_str(sd, er));
                obj_put(sd, sp, "reason", mut_str(sd, reason));

                KStr rev = obj_str(d, "rev", "");
                if (rev.empty()) rev = obj_str(d, "target_rev", "worktree");
                obj_put(sd, sp, "rev", mut_str(sd, rev));

                Res<yyjson_mut_val *> r;
                KStr keep_key;
                if (action == "keep") {
                    if (!obj_str(d, "anchor_id", "").empty() && yyjson_is_int(obj_get(d, "base_version"))) {
                        // Only advance through successful keeps of this same reviewed version and revision.
                        keep_key = int_to_kstr(mid.size()) + ":" + mid + ":" + int_to_kstr(obj_int(d, "base_version", 0)) + ":" + rev;
                        auto prev = kept_versions.find(keep_key);
                        if (prev != kept_versions.end()) obj_put(sd, sp, "base_version", mut_int(sd, prev->second));
                    }
                    if (obj_get(d, "anchor_id") && !yyjson_is_null(obj_get(d, "anchor_id"))) obj_put(sd, sp, "anchor_id", clone_to_mut(sd, obj_get(d, "anchor_id")));
                    yyjson_doc *ip = json_parse(json_stringify(sp)); free_doc(sd); sd = nullptr;
                    if (ip) { r = m_keep(doc, yyjson_doc_get_root(ip)); yyjson_doc_free(ip); }
                } else if (action == "rebind") {
                    if (obj_get(d, "updates")) obj_put(sd, sp, "updates", clone_to_mut(sd, obj_get(d, "updates")));
                    if (obj_get(d, "anchor_id") && !yyjson_is_null(obj_get(d, "anchor_id"))) obj_put(sd, sp, "anchor_id", clone_to_mut(sd, obj_get(d, "anchor_id")));
                    yyjson_doc *ip = json_parse(json_stringify(sp)); free_doc(sd); sd = nullptr;
                    if (ip) { r = m_rebind(doc, yyjson_doc_get_root(ip)); yyjson_doc_free(ip); }
                } else if (action == "patch") {
                    const yyjson_val *ch = obj_get(d, "changes");
                    if (ch && yyjson_is_obj(ch)) obj_put(sd, sp, "changes", clone_to_mut(sd, ch));
                    else obj_put(sd, sp, "changes", mut_obj(sd));
                    if (obj_get(d, "rebind_to_rev") && yyjson_is_str(obj_get(d, "rebind_to_rev"))) obj_put(sd, sp, "rebind_to_rev", clone_to_mut(sd, obj_get(d, "rebind_to_rev")));
                    yyjson_doc *ip = json_parse(json_stringify(sp)); free_doc(sd); sd = nullptr;
                    if (ip) { r = m_patch(doc, yyjson_doc_get_root(ip)); yyjson_doc_free(ip); }
                } else if (action == "supersede") {
                    const yyjson_val *nm = obj_get(d, "new_memory");
                    if (nm && yyjson_is_obj(nm)) obj_put(sd, sp, "new_memory", clone_to_mut(sd, nm));
                    else obj_put(sd, sp, "new_memory", mut_obj(sd));
                    yyjson_doc *ip = json_parse(json_stringify(sp)); free_doc(sd); sd = nullptr;
                    if (ip) { r = m_supersede(doc, yyjson_doc_get_root(ip)); yyjson_doc_free(ip); }
                } else if (action == "archive") {
                    yyjson_doc *ip = json_parse(json_stringify(sp)); free_doc(sd); sd = nullptr;
                    if (ip) { r = m_archive(doc, yyjson_doc_get_root(ip)); yyjson_doc_free(ip); }
                } else { // delete -> safe archive by default unless hard_delete flag true
                    if (obj_bool(d, "hard_delete", false)) {
                        yyjson_mut_val *ids = mut_arr(sd); arr_push(sd, ids, mut_str(sd, mid));
                        obj_put(sd, sp, "ids", ids);
                        obj_put(sd, sp, "confirmation_token", mut_str(sd, obj_str(d, "confirmation_token", "")));
                        yyjson_doc *ip = json_parse(json_stringify(sp)); free_doc(sd); sd = nullptr;
                        if (ip) { r = m_delete(doc, yyjson_doc_get_root(ip)); yyjson_doc_free(ip); }
                    } else {
                        yyjson_doc *ip = json_parse(json_stringify(sp)); free_doc(sd); sd = nullptr;
                        if (ip) { r = m_archive(doc, yyjson_doc_get_root(ip)); yyjson_doc_free(ip); }
                    }
                }
                if (sd) free_doc(sd);

                if (r.ok) {
                    if (!keep_key.empty()) kept_versions[keep_key] = m_int_f_sch_sch2(r.value, "version");
                    obj_put(doc, entry, "result", r.value);
                    obj_put(doc, entry, "status", mut_str(doc, "ok"));
                    c_ok += 1;
                } else {
                    KStr code = r.err.code;
                    KStr st = "error";
                    if (code == "conflict") { st = "conflict"; c_conflict += 1; }
                    else if (code == "not_found") { st = "not_found"; c_nf += 1; }
                    else if (code == "permission_denied" || code == "locked_memory") { st = "denied"; c_denied += 1; }
                    else { st = "error"; c_err += 1; }
                    obj_put(doc, entry, "status", mut_str(doc, st));
                    yyjson_mut_val *eo = mut_obj(doc);
                    obj_put(doc, eo, "code", mut_str(doc, code));
                    obj_put(doc, eo, "message", mut_str(doc, r.err.message));
                    yyjson_doc *dd = json_parse(r.err.details_json.empty() ? "{}" : r.err.details_json);
                    obj_put(doc, eo, "details", dd ? clone_to_mut(doc, yyjson_doc_get_root(dd)) : yyjson_mut_obj(doc));
                    if (dd) yyjson_doc_free(dd);
                    obj_put(doc, entry, "error", eo);
                }
            }

            if (!batch_id.empty() && !mid.empty()) {
                KStr est = m_str_f_sch_sch2(entry, "status");
                KStr ist = est == "deferred" ? "deferred" : (est == "ok" ? "resolved" : "pending");
                yyjson_mut_doc *rd = new_doc();
                yyjson_mut_val *ro = mut_obj(rd);
                obj_put(rd, ro, "action", mut_str(rd, action));
                obj_put(rd, ro, "status", mut_str(rd, est));
                KStr rj = json_stringify(ro);
                free_doc(rd);
                auto aid = obj_str(d, "anchor_id", "");
                db_exec(db.raw, "UPDATE impact_items SET status = ?, resolution_json = ?, updated_at = ? "
                                "WHERE batch_id = ? AND memory_id = ? AND (? = '' OR anchor_id = ?)",
                        {SqlVal::text(ist), SqlVal::text(rj), SqlVal::text(now_iso()), SqlVal::text(batch_id),
                         SqlVal::text(mid), SqlVal::text(aid), SqlVal::text(aid)});
            }
            arr_push(doc, results, entry);
        }
    }

    obj_put(doc, counts, "ok", mut_int(doc, c_ok));
    obj_put(doc, counts, "conflict", mut_int(doc, c_conflict));
    obj_put(doc, counts, "not_found", mut_int(doc, c_nf));
    obj_put(doc, counts, "denied", mut_int(doc, c_denied));
    obj_put(doc, counts, "error", mut_int(doc, c_err));
    obj_put(doc, counts, "deferred", mut_int(doc, c_def));

    yyjson_mut_val *out = mut_obj(doc);
    obj_put(doc, out, "batch_id", batch_id.empty() ? yyjson_mut_null(doc) : mut_str(doc, batch_id));
    obj_put(doc, out, "results", results);
    obj_put(doc, out, "counts", counts);
    return ok_val<yyjson_mut_val *>(out);
}

} // namespace kimix::runtime::memory
