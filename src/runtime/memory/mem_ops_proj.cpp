// mem_ops_proj.cpp — Anchor projection, freshness, and reverse_lookup for MemoryService.

#include <runtime/memory/mem_service.h>
#include <runtime/memory/mem_hash.h>
#include <runtime/memory/mem_paths.h>
#include <runtime/memory/mem_diff.h>

#include <cmath>
#include <cstring>

namespace src_runtime_memory_mem_ops_proj {
using namespace kimix::runtime::memory;

static KStr m_str_f_prj_prj2(yyjson_mut_val *o, KStrView key, KStrView def = "") {
    if (!o) return KStr(def.data(), def.size());
    yyjson_mut_val *v = yyjson_mut_obj_getn(o, key.data(), key.size());
    if (!v || yyjson_mut_is_null(v) || !yyjson_mut_is_str(v)) return KStr(def.data(), def.size());
    const char *s = yyjson_mut_get_str(v);
    return KStr(s ? s : "", yyjson_mut_get_len(v));
}
static int64_t m_int_f_prj_prj2(yyjson_mut_val *o, KStrView key, int64_t def = 0) {
    if (!o) return def;
    yyjson_mut_val *v = yyjson_mut_obj_getn(o, key.data(), key.size());
    if (!v || yyjson_mut_is_null(v)) return def;
    return yyjson_mut_get_sint(v);
}
static double m_real_f_prj_prj2(yyjson_mut_val *o, KStrView key, double def = 0.0) {
    if (!o) return def;
    yyjson_mut_val *v = yyjson_mut_obj_getn(o, key.data(), key.size());
    if (!v || yyjson_mut_is_null(v)) return def;
    return yyjson_mut_get_real(v);
}
static bool m_is_null_f_prj_prj2(yyjson_mut_val *o, KStrView key) {
    yyjson_mut_val *v = o ? yyjson_mut_obj_getn(o, key.data(), key.size()) : nullptr;
    return !v || yyjson_mut_is_null(v);
}


// Helper struct for observation fields to build uniform 13-key dicts.
struct ObsSpec {
    KStr path;
    bool has_path = false;
    int64_t s = 0, e = 0;
    bool has_s = false, has_e = false;
    KStr match_state{"deleted"};
    KStr norm_hash;
    bool has_nh = false;
    KStr sig_hash;
    bool has_sh = false;
    KStr cand_path;
    bool has_cand_path = false;
    int64_t cs = 0, ce = 0;
    bool has_cs = false, has_ce = false;
    double confidence = 1.0;
};

static yyjson_mut_val *make_obs_prj2(yyjson_mut_doc *doc, KStrView aid, KStrView sid, const ObsSpec &f) {
    yyjson_mut_val *o = mut_obj(doc);
    obj_put(doc, o, "anchor_id", mut_str(doc, aid));
    obj_put(doc, o, "snapshot_id", mut_str(doc, sid));
    obj_put(doc, o, "path", f.has_path ? mut_str(doc, f.path) : yyjson_mut_null(doc));
    obj_put(doc, o, "start_line", f.has_s ? mut_int(doc, f.s) : yyjson_mut_null(doc));
    obj_put(doc, o, "end_line", f.has_e ? mut_int(doc, f.e) : yyjson_mut_null(doc));
    obj_put(doc, o, "match_state", mut_str(doc, f.match_state));
    obj_put(doc, o, "norm_hash", f.has_nh ? mut_str(doc, f.norm_hash) : yyjson_mut_null(doc));
    obj_put(doc, o, "sig_hash", f.has_sh ? mut_str(doc, f.sig_hash) : yyjson_mut_null(doc));
    obj_put(doc, o, "candidate_path", f.has_cand_path ? mut_str(doc, f.cand_path) : yyjson_mut_null(doc));
    obj_put(doc, o, "candidate_start_line", f.has_cs ? mut_int(doc, f.cs) : yyjson_mut_null(doc));
    obj_put(doc, o, "candidate_end_line", f.has_ce ? mut_int(doc, f.ce) : yyjson_mut_null(doc));
    obj_put(doc, o, "confidence", mut_real(doc, f.confidence));
    obj_put(doc, o, "observed_at", mut_str(doc, now_iso()));
    return o;
}

static KStr find_rename_path_f_prj_prj2(MemoryService &s, KStrView base_vid, KStrView target_vid, KStrView old_path) {
    if (base_vid.size() < 7 || target_vid.size() < 7) return "";
    if (base_vid.substr(0, 7) != "commit:" || target_vid.substr(0, 7) != "commit:") return "";
    KStr bsha = ksub_all(base_vid, 7);
    KStr tsha = ksub_all(target_vid, 7);
    GitRunResult r = run_git(s.repo.root, {"diff", "-M", "--name-status", "-z", bsha, tsha});
    if (r.code != 0) return "";
    kimix::vector<KStr> toks;
    size_t st = 0;
    for (size_t i = 0; i <= r.out.size(); ++i) {
        if (i == r.out.size() || r.out[i] == '\0') {
            if (i > st) toks.push_back(r.out.substr(st, i - st));
            st = i + 1;
        }
    }
    size_t i = 0;
    while (i < toks.size()) {
        KStr st_tok = toks[i];
        if (!st_tok.empty() && st_tok[0] == 'R' && i + 2 < toks.size()) {
            KStr old_p = toks[i + 1], new_p = toks[i + 2];
            for (size_t k = 0; k < old_p.size(); ++k) if (old_p[k] == '\\') old_p[k] = '/';
            for (size_t k = 0; k < new_p.size(); ++k) if (new_p[k] == '\\') new_p[k] = '/';
            if (old_p == old_path) return new_p;
            i += 3;
        } else i += 2;
    }
    return "";
}

static double dice_bigrams_f_prj_prj2(KStrView a, KStrView b) {
    if (a == b) return 1.0;
    // Split into codepoint strings to slice 2-codepoint bigrams like Python Counter.
    auto split_cps = [](KStrView s) -> kimix::vector<KStr> {
        kimix::vector<KStr> v;
        size_t i = 0;
        while (i < s.size()) {
            size_t nx = utf8_next(s, i);
            v.push_back(KStr(s.data() + i, nx - i));
            i = nx;
        }
        return v;
    };
    auto ca = split_cps(a), cb = split_cps(b);
    if (ca.size() < 2 || cb.size() < 2) return 0.0;
    kimix::map<KStr, int> count_a, count_b;
    for (size_t i = 0; i + 1 < ca.size(); ++i) count_a[ca[i] + ca[i + 1]] += 1;
    for (size_t i = 0; i + 1 < cb.size(); ++i) count_b[cb[i] + cb[i + 1]] += 1;
    int64_t inter = 0;
    for (const auto &kv : count_a) {
        auto it = count_b.find(kv.first);
        if (it != count_b.end()) inter += kv.second < it->second ? kv.second : it->second;
    }
    int64_t total = static_cast<int64_t>(ca.size() - 1 + cb.size() - 1);
    return total ? (2.0 * static_cast<double>(inter) / static_cast<double>(total)) : 0.0;
}

static bool find_moved_block_f_prj_prj2(MemoryService &s, const yyjson_val *anchor, const SnapshotData &target_snap,
                             KStr &out_path, int64_t &out_s, int64_t &out_e, double &out_conf) {
    KStr bound_nh = obj_str(anchor, "bound_norm_hash", "");
    const yyjson_val *slv = obj_get(anchor, "start_line");
    const yyjson_val *elv = obj_get(anchor, "end_line");
    if (bound_nh.empty() || !slv || !elv || yyjson_is_null(slv) || yyjson_is_null(elv)) return false;
    int64_t s_l = yyjson_get_sint(slv), e_l = yyjson_get_sint(elv);
    int64_t span_len = (e_l - s_l + 1) > 1 ? (e_l - s_l + 1) : 1;
    KStr vid = obj_str(anchor, "verified_rev_id", "");
    KStr base_spec = (vid.size() > 7 && vid.substr(0, 7) == "commit:") ? ksub_all(vid, 7) : vid;
    KStr target_spec = (target_snap.kind == "worktree") ? KStr("worktree") : ksub_all(target_snap.snapshot_id, 7);
    if (target_spec.empty()) target_spec = target_snap.snapshot_id;
    auto changes = changed_files_between(s.repo, base_spec, target_spec);
    kimix::map<KStr, bool> cset;
    for (const auto &c : changes) {
        KStr ap = obj_str(anchor, "path", "");
        if (c.status != "D" && c.path != ap) cset[c.path] = true;
    }
    kimix::vector<KStr> cand_paths;
    for (const auto &kv : cset) cand_paths.push_back(kv.first);

    int64_t budget = 0;
    bool has_best = false;
    double best_dice = 0;
    KStr best_p;
    int64_t best_s = 0, best_e = 0;
    size_t cap_n = cand_paths.size() < 40 ? cand_paths.size() : 40;
    for (size_t i = 0; i < cap_n; ++i) {
        const KStr &cp = cand_paths[i];
        bool found = false;
        KStr text = s.file_text_at(target_snap, cp, found);
        if (!found) continue;
        auto lines = split_lines(text);
        int64_t n_lines = static_cast<int64_t>(lines.size());
        int64_t max_s = (n_lines - span_len + 1) < 1200 ? (n_lines - span_len + 1) : 1200;
        for (int64_t s_pos = 1; s_pos <= ((max_s > 1) ? max_s : 1); ++s_pos) {
            int64_t e_pos = s_pos + span_len - 1;
            if (e_pos > n_lines) break;
            budget += 1;
            if (budget > 30000) break;
            auto nh = norm_hash(text, s_pos, e_pos);
            if (nh.ok && nh.value == bound_nh) {
                out_path = cp; out_s = s_pos; out_e = e_pos; out_conf = 1.0;
                return true;
            }
            if (span_len <= 40) {
                KStr block_norm;
                for (int64_t k = s_pos; k <= e_pos; ++k) {
                    if (k > s_pos) block_norm.push_back('\n');
                    block_norm.append(lines[static_cast<size_t>(k - 1)]);
                }
                KStr ex_norm = obj_str(anchor, "code_excerpt_at_verified", "");
                // Trim whitespace both ends.
                auto trimk = [](KStrView x) {
                    size_t a = 0, b = x.size();
                    while (a < b && (x[a] == ' ' || x[a] == '\n' || x[a] == '\r' || x[a] == '\t')) ++a;
                    while (b > a && (x[b-1] == ' ' || x[b-1] == '\n' || x[b-1] == '\r' || x[b-1] == '\t')) --b;
                    return ksub(x, a, b - a);
                };
                block_norm = trimk(block_norm);
                ex_norm = trimk(ex_norm);
                if (!ex_norm.empty() && !block_norm.empty()) {
                    double d = dice_bigrams_f_prj_prj2(block_norm, ex_norm);
                    if (d >= 0.85 && (!has_best || d > best_dice)) {
                        has_best = true; best_dice = d; best_p = cp; best_s = s_pos; best_e = e_pos;
                    }
                }
            }
        }
    }
    if (has_best) {
        out_path = best_p; out_s = best_s; out_e = best_e;
        out_conf = std::round(best_dice * 10000.0) / 10000.0;
        return true;
    }
    return false;
}

static bool get_anchor_by_id_f_prj_prj2(sqlite3 *raw, KStrView aid, Row &out_row) {
    KStr cols;
    for (int i = 0; i < 17; ++i) { if (i) cols.push_back(','); cols.append(kAncCols[i]); }
    auto qr = db_exec(raw, "SELECT " + cols + " FROM anchors WHERE id = ?", {SqlVal::text(KStr(aid.data(), aid.size()))});
    if (!qr.ok || qr.rows.empty()) return false;
    out_row = qr.rows[0];
    return true;
}

static yyjson_mut_val *anchor_row_with_link_prj2(yyjson_mut_doc *doc, const Row &ar, const char *rel, const char *role, const char *strength, double weight) {
    yyjson_mut_val *o = anchor_row_to_mut(doc, ar);
    obj_put(doc, o, "rel", mut_str(doc, rel));
    obj_put(doc, o, "role", mut_str(doc, role));
    obj_put(doc, o, "strength", mut_str(doc, strength));
    obj_put(doc, o, "weight", mut_real(doc, weight));
    return o;
}

static yyjson_mut_val *enrich_hit_item_prj2(yyjson_mut_doc *doc, const Row &mem_row, yyjson_mut_val *anchor_with_link, yyjson_mut_val *obs) {
    // anchor_with_link and obs are in doc (obs may be null).
    yyjson_mut_val *o = mut_obj(doc);
    KStr mid = cell_str(mem_row, 0);
    obj_put(doc, o, "memory_id", mut_str(doc, mid));
    obj_put(doc, o, "id", mut_str(doc, mid));
    obj_put(doc, o, "kind", mut_str(doc, cell_str(mem_row, 3)));
    obj_put(doc, o, "title", mut_str(doc, cell_str(mem_row, 4)));
    obj_put(doc, o, "version", mut_int(doc, cell_int(mem_row, 14)));
    obj_put(doc, o, "lifecycle", mut_str(doc, cell_str(mem_row, 9)));
    obj_put(doc, o, "trust_level", mut_str(doc, cell_str(mem_row, 11)));
    obj_put(doc, o, "importance", mut_real(doc, cell_real(mem_row, 13)));
    KStr aid = m_str_f_prj_prj2(anchor_with_link, "id");
    obj_put(doc, o, "anchor_id", mut_str(doc, aid));

    // obs_start / obs_end from obs or anchor.
    yyjson_mut_val *as_v = yyjson_mut_obj_getn(anchor_with_link, "start_line", 10);
    yyjson_mut_val *ae_v = yyjson_mut_obj_getn(anchor_with_link, "end_line", 8);
    bool has_a_s = as_v && !yyjson_mut_is_null(as_v);
    bool has_a_e = ae_v && !yyjson_mut_is_null(ae_v);
    int64_t a_s = has_a_s ? yyjson_mut_get_sint(as_v) : 0;
    int64_t a_e = has_a_e ? yyjson_mut_get_sint(ae_v) : 0;

    yyjson_mut_val *os_v = obs ? yyjson_mut_obj_getn(obs, "start_line", 10) : nullptr;
    yyjson_mut_val *oe_v = obs ? yyjson_mut_obj_getn(obs, "end_line", 8) : nullptr;
    bool has_os = os_v && !yyjson_mut_is_null(os_v);
    bool has_oe = oe_v && !yyjson_mut_is_null(oe_v);
    int64_t o_s = has_os ? yyjson_mut_get_sint(os_v) : a_s;
    int64_t o_e = has_oe ? yyjson_mut_get_sint(oe_v) : a_e;
    bool has_o_s_out = obs ? has_os : has_a_s;
    bool has_o_e_out = obs ? has_oe : has_a_e;

    for (const char *lk : {"rel", "role", "strength"}) {
        obj_put(doc, o, lk, mut_str(doc, m_str_f_prj_prj2(anchor_with_link, lk)));
    }
    obj_put(doc, o, "weight", mut_real(doc, m_real_f_prj_prj2(anchor_with_link, "weight", 1.0)));

    KStr op = obs ? m_str_f_prj_prj2(obs, "path") : KStr();
    KStr ap = m_str_f_prj_prj2(anchor_with_link, "path");
    obj_put(doc, o, "path", !op.empty() ? mut_str(doc, op) : (ap.empty() ? yyjson_mut_null(doc) : mut_str(doc, ap)));
    obj_put(doc, o, "bound_path", ap.empty() ? yyjson_mut_null(doc) : mut_str(doc, ap));
    obj_put(doc, o, "obs_start", has_o_s_out ? mut_int(doc, o_s) : yyjson_mut_null(doc));
    obj_put(doc, o, "obs_end", has_o_e_out ? mut_int(doc, o_e) : yyjson_mut_null(doc));

    yyjson_mut_val *cl = mut_arr(doc);
    if (has_o_s_out && has_o_e_out) { arr_push(doc, cl, mut_int(doc, o_s)); arr_push(doc, cl, mut_int(doc, o_e)); obj_put(doc, o, "current_lines", cl); }
    else obj_put(doc, o, "current_lines", yyjson_mut_null(doc));
    yyjson_mut_val *vl = mut_arr(doc);
    arr_push(doc, vl, has_a_s ? mut_int(doc, a_s) : yyjson_mut_null(doc));
    arr_push(doc, vl, has_a_e ? mut_int(doc, a_e) : yyjson_mut_null(doc));
    obj_put(doc, o, "verified_lines", vl);

    KStr ms = obs ? m_str_f_prj_prj2(obs, "match_state") : KStr("unchanged");
    obj_put(doc, o, "match_state", mut_str(doc, ms));
    obj_put(doc, o, "observation", mut_str(doc, ms));
    obj_put(doc, o, "anchor_start", has_a_s ? mut_int(doc, a_s) : yyjson_mut_null(doc));
    obj_put(doc, o, "anchor_end", has_a_e ? mut_int(doc, a_e) : yyjson_mut_null(doc));
    return o;
}

static int strength_rank_f_prj_prj2(KStrView s) {
    if (s == "explicit") return 0;
    if (s == "symbol") return 1;
    if (s == "inferred") return 2;
    return 3;
}
static int fresh_rank_f_prj_prj2(KStrView f) {
    if (f == "fresh") return 0;
    if (f == "drifted") return 1;
    if (f == "unknown") return 2;
    if (f == "broken") return 3;
    return 4;
}

static KStr watched_freshness_m(yyjson_mut_val *a, yyjson_mut_val *obs) {
    if (!obs) return KStr("broken");
    KStr st = m_str_f_prj_prj2(obs, "match_state");
    if (st == "deleted" || st == "moved_candidate" || st == "ambiguous") return KStr("broken");
    if (st == "modified" || st == "partial") return KStr("drifted");
    yyjson_mut_val *bv = a ? yyjson_mut_obj_getn(a, "bound_norm_hash", 15) : nullptr;
    yyjson_mut_val *ov = yyjson_mut_obj_getn(obs, "norm_hash", 9);
    if (bv && ov && yyjson_mut_is_str(bv) && yyjson_mut_is_str(ov) &&
        m_str_f_prj_prj2(a, "bound_norm_hash") != m_str_f_prj_prj2(obs, "norm_hash")) return KStr("drifted");
    return KStr("fresh");
}

static KStr tri_key_f_prj_prj2(yyjson_mut_val *it) {
    return m_str_f_prj_prj2(it, "memory_id") + "\x1f" + m_str_f_prj_prj2(it, "anchor_id") + "\x1f" + m_str_f_prj_prj2(it, "rel");
}

} // namespace src_runtime_memory_mem_ops_proj

using namespace src_runtime_memory_mem_ops_proj;

namespace kimix::runtime::memory {

Res<yyjson_mut_val *> MemoryService::project_anchor(yyjson_mut_doc *doc, const yyjson_val *anchor_obj, const SnapshotData &target_snap, bool use_cache, bool persist) {
    KStr aid = obj_str(anchor_obj, "id", "");
    KStr sid = target_snap.snapshot_id;
    KStr mem_key = aid + "\n" + sid;
    if (use_cache) {
        auto it = obs_json_cache_.find(mem_key);
        if (it != obs_json_cache_.end()) {
            yyjson_doc *cd = json_parse(it->second);
            if (cd) {
                yyjson_mut_val *cp = clone_to_mut(doc, yyjson_doc_get_root(cd));
                yyjson_doc_free(cd);
                return ok_val<yyjson_mut_val *>(cp);
            }
        }
        yyjson_mut_val *cached = db.get_obs(doc, aid, sid);
        if (cached) {
            if (obs_json_cache_.size() < 50000) obs_json_cache_[mem_key] = json_stringify(cached);
            return ok_val<yyjson_mut_val *>(cached);
        }
    }

    ObsSpec f;
    KStr path = obj_str(anchor_obj, "path", "");
    KStr kind = obj_str(anchor_obj, "kind", "range");
    KStr wscope = obj_str(anchor_obj, "watch_scope", "range");
    bool has_apath = obj_get(anchor_obj, "path") && yyjson_is_str(obj_get(anchor_obj, "path")) && !path.empty();

    if (kind == "path_glob" || !has_apath) {
        f.has_path = true; f.path = path;
        f.match_state = has_apath ? "unchanged" : "deleted";
    } else {
        bool tfound = false;
        KStr target_text = file_text_at(target_snap, path, tfound);
        SnapshotData base_snap = base_snapshot_for(obj_str(anchor_obj, "verified_rev_id"));
        bool ofound = false;
        KStr old_text = file_text_at(base_snap, path, ofound);

        KStr eff_path = path;
        if (!tfound) {
            KStr renamed = find_rename_path_f_prj_prj2(*this, obj_str(anchor_obj, "verified_rev_id"), sid, path);
            if (!renamed.empty()) {
                eff_path = renamed;
                target_text = file_text_at(target_snap, renamed, tfound);
            }
        }
        if (!tfound) {
            KStr cp; int64_t cs = 0, ce = 0; double conf = 1.0;
            if (find_moved_block_f_prj_prj2(*this, anchor_obj, target_snap, cp, cs, ce, conf)) {
                f.path = path; f.has_path = true;
                f.match_state = "moved_candidate";
                f.cand_path = cp; f.has_cand_path = true;
                f.cs = cs; f.ce = ce; f.has_cs = true; f.has_ce = true;
                f.confidence = conf;
            } else {
                f.path = path; f.has_path = true;
                f.match_state = "deleted";
                const yyjson_val *sl = obj_get(anchor_obj, "start_line");
                const yyjson_val *el = obj_get(anchor_obj, "end_line");
                if (sl && yyjson_is_int(sl)) { f.s = yyjson_get_sint(sl); f.has_s = true; }
                if (el && yyjson_is_int(el)) { f.e = yyjson_get_sint(el); f.has_e = true; }
            }
        } else {
            bool path_changed = eff_path != path;
            if (kind == "file" || wscope == "file") {
                KStr bb = obj_str(anchor_obj, "bound_blob_hash", "");
                KStr tb = blob_hash(target_text);
                const yyjson_val *sl = obj_get(anchor_obj, "start_line");
                const yyjson_val *el = obj_get(anchor_obj, "end_line");
                f.path = eff_path; f.has_path = true;
                if (sl && yyjson_is_int(sl)) { f.s = yyjson_get_sint(sl); f.has_s = true; }
                if (el && yyjson_is_int(el)) { f.e = yyjson_get_sint(el); f.has_e = true; }
                if (!bb.empty() && tb == bb && !path_changed) {
                    f.match_state = "unchanged";
                    KStr bnh = obj_str(anchor_obj, "bound_norm_hash", "");
                    if (!bnh.empty()) { f.norm_hash = bnh; f.has_nh = true; }
                } else {
                    auto lines = split_lines(target_text);
                    int64_t n_lines = lines.empty() ? 1 : static_cast<int64_t>(lines.size());
                    auto nh = norm_hash(target_text, 1, n_lines);
                    f.norm_hash = nh.ok ? nh.value : ""; f.has_nh = nh.ok;
                    KStr bnh = obj_str(anchor_obj, "bound_norm_hash", "");
                    f.match_state = (nh.ok && bnh == nh.value && !path_changed) ? "unchanged" : "modified";
                }
            } else {
                const yyjson_val *slv = obj_get(anchor_obj, "start_line");
                const yyjson_val *elv = obj_get(anchor_obj, "end_line");
                int64_t s_l = (slv && yyjson_is_int(slv)) ? yyjson_get_sint(slv) : 1;
                int64_t e_l = (elv && yyjson_is_int(elv)) ? yyjson_get_sint(elv) : s_l;
                f.path = eff_path; f.has_path = true;
                if (!ofound) {
                    // Old text unavailable (GC'd commit / uncached): window scan for bound_norm_hash.
                    KStr bound_nh = obj_str(anchor_obj, "bound_norm_hash", "");
                    auto lines = split_lines(target_text);
                    int64_t n_lines = static_cast<int64_t>(lines.size());
                    int64_t span_len = (e_l - s_l + 1) > 1 ? (e_l - s_l + 1) : 1;
                    kimix::vector<int64_t> found_s;
                    for (int64_t s_pos = 1; s_pos <= ((n_lines - span_len + 2) > 1 ? (n_lines - span_len + 2) : 1); ++s_pos) {
                        if (s_pos + span_len - 1 > n_lines) break;
                        auto nh = norm_hash(target_text, s_pos, s_pos + span_len - 1);
                        if (nh.ok && nh.value == bound_nh) {
                            found_s.push_back(s_pos);
                            if (found_s.size() > 1) break;
                        }
                    }
                    if (found_s.size() == 1) {
                        int64_t s0 = found_s[0];
                        f.s = s0; f.e = s0 + span_len - 1; f.has_s = true; f.has_e = true;
                        f.match_state = (s0 == s_l && !path_changed) ? "unchanged" : "shifted";
                        f.norm_hash = bound_nh; f.has_nh = true;
                        f.confidence = 0.8;
                    } else {
                        f.s = !found_s.empty() ? found_s[0] : s_l;
                        f.e = !found_s.empty() ? (found_s[0] + span_len - 1) : (e_l < n_lines ? e_l : n_lines);
                        f.has_s = true; f.has_e = true;
                        f.match_state = found_s.size() > 1 ? "ambiguous" : "modified";
                        f.confidence = 0.5;
                    }
                } else {
                    KStr bound_nh = obj_str(anchor_obj, "bound_norm_hash", "");
                    KStr bound_sh = obj_str(anchor_obj, "bound_sig_hash", "");
                    auto m = map_span_lines(old_text, target_text, s_l, e_l, bound_nh, bound_sh, wscope);
                    f.match_state = m.match_state;
                    if (path_changed && f.match_state == "unchanged") f.match_state = "shifted";
                    f.has_s = m.has_lines; f.has_e = m.has_lines;
                    f.s = m.start_line; f.e = m.end_line;
                    f.has_nh = m.has_norm_hash; f.norm_hash = m.norm_hash;
                    f.has_sh = !bound_sh.empty() && m.has_norm_hash; f.sig_hash = m.norm_hash;
                }
            }
        }
    }

    yyjson_mut_val *obs = make_obs_prj2(doc, aid, sid, f);
if (persist) {
    Tx tx(db.raw);
    SnapshotData ex_s;
    if (!db.get_snapshot_row(sid, ex_s)) db.upsert_snapshot(target_snap, repo_id_s);
    db.put_obs(obs);
        tx.commit();
    }
    if (obs_json_cache_.size() >= 50000) obs_json_cache_.clear();
    obs_json_cache_[mem_key] = json_stringify(obs);
    return ok_val<yyjson_mut_val *>(obs);
}

KStr MemoryService::watched_freshness(const yyjson_val *anchor_obj, const yyjson_val *obs_obj) {
    KStr st = obj_str(obs_obj, "match_state", "");
    if (st == "deleted" || st == "moved_candidate" || st == "ambiguous") return "broken";
    if (st == "modified" || st == "partial") return "drifted";
    const yyjson_val *bv = obj_get(anchor_obj, "bound_norm_hash");
    const yyjson_val *ov = obj_get(obs_obj, "norm_hash");
    if (bv && ov && yyjson_is_str(bv) && yyjson_is_str(ov) && val_str(bv) != val_str(ov)) return "drifted";
    return "fresh";
}

bool MemoryService::has_negative_signal(KStrView mid, KStrView since_ts) {
    KStr nkey = KStr(mid.data(), mid.size()) + "\n" + KStr(since_ts.data(), since_ts.size());
    auto nit = neg_sig_cache_.find(nkey);
    if (nit != neg_sig_cache_.end()) return nit->second;
    KStr sql = "SELECT 1 FROM memory_feedback WHERE memory_id = ? AND signal IN ('misleading', 'test_failed') AND (? IS NULL OR created_at >= ?) LIMIT 1";
    Params ps = {SqlVal::text(KStr(mid.data(), mid.size())),
                 since_ts.empty() ? SqlVal::null() : SqlVal::text(KStr(since_ts.data(), since_ts.size())),
                 since_ts.empty() ? SqlVal::null() : SqlVal::text(KStr(since_ts.data(), since_ts.size()))};
    auto r1 = db_exec(db.raw, sql, ps);
    bool hit = (r1.ok && !r1.rows.empty());
    if (!hit) {
        auto r2 = db_exec(db.raw, "SELECT 1 FROM memory_links WHERE (src_id = ? OR dst_id = ?) AND rel = 'contradicts' LIMIT 1",
                          {SqlVal::text(KStr(mid.data(), mid.size())), SqlVal::text(KStr(mid.data(), mid.size()))});
        hit = (r2.ok && !r2.rows.empty());
    }
    neg_sig_cache_[nkey] = hit;
    return hit;
}

void MemoryService::compute_freshness(yyjson_mut_doc *doc, const yyjson_val *mem_obj, const SnapshotData &target_snap, FreshInfo &out) {
    KStr mid = obj_str(mem_obj, "id", "");
    KStr kind = obj_str(mem_obj, "kind", "");
    out.obs_map = mut_obj(doc);
    yyjson_mut_val *anchors = nullptr;
    auto am_it = anchor_arr_memo_.find(mid);
    if (am_it != anchor_arr_memo_.end()) anchors = am_it->second;
    else { anchors = db.memory_anchors_arr(doc, mid, true); anchor_arr_memo_[mid] = anchors; }
    size_t n = anchors ? yyjson_mut_arr_size(anchors) : 0;
    kimix::vector<yyjson_mut_val *> watched;
    for (size_t i = 0; i < n; ++i) {
        yyjson_mut_val *a = yyjson_mut_arr_get(anchors, i);
        KStr rel = m_str_f_prj_prj2(a, "rel");
        bool w = (kind == "task_summary")
            ? (rel == "applies_to" || rel == "tested_by" || rel == "demonstrated_by" || rel == "evidence_at")
            : (rel == "applies_to" || rel == "tested_by" || rel == "demonstrated_by");
        if (w) watched.push_back(a);
    }
    if (watched.empty()) { out.freshness = "unknown"; return; }

    kimix::vector<KStr> states;
for (auto *a : watched) {
    yyjson_doc *ad = json_parse(json_stringify(a));
    yyjson_mut_val *obs = nullptr;
    if (ad) {
        auto orr = project_anchor(doc, yyjson_doc_get_root(ad), target_snap, true, true);
        if (orr.ok) obs = orr.value;
    }
    KStr aid = m_str_f_prj_prj2(a, "id");
        if (obs && ad) {
            obj_put(doc, out.obs_map, aid, obs);
            states.push_back(watched_freshness_m(a, obs));
    } else {
        states.push_back("broken");
    }
    if (ad) yyjson_doc_free(ad);
}
    if (kind != "task_summary") {
        KStr since = obj_str(mem_obj, "last_verified_at", "");
        if (since.empty()) since = obj_str(mem_obj, "created_at", "");
        if (has_negative_signal(mid, since)) { out.freshness = "broken"; return; }
    }
    bool has_broken = false, has_drifted = false;
    for (const auto &s : states) {
        if (s == "broken") has_broken = true;
        else if (s == "drifted") has_drifted = true;
    }
    out.freshness = has_broken ? KStr("broken") : (has_drifted ? KStr("drifted") : KStr("fresh"));
}

Res<yyjson_mut_val *> MemoryService::m_reverse_lookup(yyjson_mut_doc *doc, const yyjson_val *p) {
    KStr raw_path = obj_str(p, "path", "");
    auto nr = normalize_repo_path(raw_path, false);
    if (!nr.ok) return err_val<yyjson_mut_val *>(nr.err.code, nr.err.message, nr.err.details_json);
    KStr norm_path = nr.value;
    int64_t s_q = obj_int(p, "start_line", 0);
    int64_t e_q = obj_int(p, "end_line", 0);
    if (s_q < 1 || e_q < s_q) return err_val<yyjson_mut_val *>("validation_error", "Invalid query range");

    KStr rev = obj_str(p, "rev", "worktree");
    if (rev.empty()) rev = "worktree";
    SnapshotData target_snap;
    if (rev == "worktree" || rev == "WORKTREE") {
        target_snap = single_file_worktree_snapshot(repo, norm_path);
        db.upsert_snapshot(target_snap, repo_id_s);
        auto rb = read_worktree_file_bytes(repo.root, norm_path);
        if (rb.ok) {
            db_exec(db.raw, "INSERT OR REPLACE INTO snapshot_files (snapshot_id, path, content) VALUES (?, ?, ?)",
                    {SqlVal::text(target_snap.snapshot_id), SqlVal::text(norm_path), SqlVal::blob(rb.value)});
        }
    } else {
        auto ts = resolve_snapshot(rev);
        if (!ts.ok) return err_val<yyjson_mut_val *>(ts.err.code, ts.err.message, ts.err.details_json);
        target_snap = ts.value;
    }
    KStr sid = target_snap.snapshot_id;

    bool inc_ctx = obj_bool(p, "include_context", true);
    int64_t ctx_lines = obj_int(p, "context_lines", 20);
    bool inc_ind = obj_bool(p, "include_indirect", false);
    int64_t top_k = obj_int(p, "top_k", 10);

    // Freshness set (default fresh, drifted).
    kimix::map<KStr, bool> fresh_set;
    const yyjson_val *fresh_v = obj_get(p, "freshness");
    if (fresh_v && yyjson_is_arr(fresh_v)) {
        size_t i = 0, m = 0; yyjson_val *it = nullptr;
        yyjson_arr_foreach(fresh_v, i, m, it) fresh_set[val_str(it)] = true;
    } else {
        fresh_set["fresh"] = true; fresh_set["drifted"] = true;
    }
    kimix::map<KStr, bool> life_set;
    const yyjson_val *life_v = obj_get(p, "lifecycles");
    if (life_v && yyjson_is_arr(life_v)) {
        size_t i = 0, m = 0; yyjson_val *it = nullptr;
        yyjson_arr_foreach(life_v, i, m, it) life_set[val_str(it)] = true;
    } else life_set["active"] = true;

// Candidate anchor ids (bulk set-based loads instead of N+1 queries).
auto all_a = db_exec(db.raw, "SELECT id, kind, path FROM anchors WHERE repo_id = ?", {SqlVal::text(repo_id_s)});
kimix::map<KStr, bool> cand_set;
kimix::map<KStr, bool> all_anc_ids;
if (all_a.ok) {
    for (const auto &r : all_a.rows) {
        KStr aid = cell_str(r, 0), akind = cell_str(r, 1), apath = cell_str(r, 2);
        all_anc_ids[aid] = true;
        if (apath == norm_path || (akind == "path_glob" && !apath.empty() && path_glob_match(apath, norm_path))) {
            cand_set[aid] = true;
        }
    }
}
auto obs_paths = db_exec(db.raw, "SELECT DISTINCT anchor_id FROM anchor_observations WHERE path = ?", {SqlVal::text(norm_path)});
if (obs_paths.ok) {
    for (const auto &r : obs_paths.rows) {
        KStr aid = cell_str(r, 0);
        if (all_anc_ids.count(aid)) cand_set[aid] = true;
    }
}

struct LinkRow { KStr mid, rel, role, strength; double weight; };
kimix::map<KStr, Row> anchor_map;
kimix::map<KStr, kimix::vector<LinkRow>> links_map;
kimix::map<KStr, bool> mem_ids_needed;
if (!cand_set.empty()) {
    KStr acols;
    for (int i = 0; i < 17; ++i) { if (i) acols.push_back(','); acols.append(kAncCols[i]); }
    auto arows = db_exec(db.raw, "SELECT " + acols + " FROM anchors WHERE repo_id = ?", {SqlVal::text(repo_id_s)});
    if (arows.ok) {
        for (const auto &r : arows.rows) {
            KStr aid = cell_str(r, 0);
            if (cand_set.count(aid)) anchor_map[aid] = r;
        }
    }
    auto lrows = db_exec(db.raw, "SELECT memory_id, anchor_id, rel, role, strength, weight FROM memory_anchors ORDER BY anchor_id, memory_id, rel, role");
    if (lrows.ok) {
        for (const auto &r : lrows.rows) {
            KStr aid = cell_str(r, 1);
            if (!cand_set.count(aid)) continue;
            LinkRow l{cell_str(r, 0), cell_str(r, 2), cell_str(r, 3), cell_str(r, 4), cell_real(r, 5)};
            links_map[aid].push_back(l);
            mem_ids_needed[l.mid] = true;
        }
    }
}
kimix::map<KStr, Row> mem_map;
if (!mem_ids_needed.empty()) {
    KStr mcols = "id, repo_scope, branch_scope, kind, title, trigger_text, body_json, keywords_json, scope_json, lifecycle, superseded_by, trust_level, locked_by_human, importance, version, embed_model_id, embed_source_hash, created_by, created_at, updated_at, last_verified_at";
    auto mrows = db_exec(db.raw, "SELECT " + mcols + " FROM memories");
    if (mrows.ok) {
        for (const auto &r : mrows.rows) {
            KStr mid = cell_str(r, 0);
            if (mem_ids_needed.count(mid) && life_set.count(cell_str(r, 9)) && cell_is_null(r, 10)) mem_map[mid] = r;
        }
    }
}

    kimix::vector<yyjson_mut_val *> direct_v, file_v, ctx_v;
    kimix::map<KStr, bool> neg_cache;
    auto is_neg = [&](const KStr &mid, const Row &mr) -> bool {
        if (!neg_cache.count(mid)) {
            KStr since = cell_is_null(mr, 20) ? cell_str(mr, 18) : cell_str(mr, 20);
            neg_cache[mid] = has_negative_signal(mid, since);
        }
        return neg_cache[mid];
    };

Tx rl_tx(db.raw);
    for (const auto &kv : cand_set) {
        const KStr &aid = kv.first;
        if (!anchor_map.count(aid) || links_map[aid].empty()) continue;
        const Row &ar = anchor_map[aid];
        KStr akind = cell_str(ar, 2);
        yyjson_mut_val *obs = nullptr;
        yyjson_mut_val *tmp_obs_obj = nullptr;
yyjson_mut_val *amut = anchor_row_to_mut(doc, ar);
        if (akind == "path_glob") {
            ObsSpec pf;
            pf.has_path = true; pf.path = cell_str(ar, 3); pf.match_state = "unchanged";
            tmp_obs_obj = make_obs_prj2(doc, aid, sid, pf);
            obs = tmp_obs_obj;
        } else {
            yyjson_doc *adoc = json_parse(json_stringify(amut));
            if (adoc) {
                auto orr = project_anchor(doc, yyjson_doc_get_root(adoc), target_snap, true, true);
                if (orr.ok) obs = orr.value;
                yyjson_doc_free(adoc);
            }
        }
        KStr obs_p = obs ? m_str_f_prj_prj2(obs, "path") : cell_str(ar, 3);
        if (obs_p.empty()) obs_p = cell_str(ar, 3);
        yyjson_mut_val *os_m = obs ? yyjson_mut_obj_getn(obs, "start_line", 10) : nullptr;
        yyjson_mut_val *oe_m = obs ? yyjson_mut_obj_getn(obs, "end_line", 8) : nullptr;
        bool has_obs_lines = os_m && !yyjson_mut_is_null(os_m) && oe_m && !yyjson_mut_is_null(oe_m);
        int64_t os_i = has_obs_lines ? yyjson_mut_get_sint(os_m) : 0;
        int64_t oe_i = has_obs_lines ? yyjson_mut_get_sint(oe_m) : 0;
        KStr mstate = obs ? m_str_f_prj_prj2(obs, "match_state") : KStr("unchanged");

        for (const auto &l : links_map[aid]) {
            if (!mem_map.count(l.mid)) continue;
            const Row &mrow = mem_map[l.mid];
            yyjson_mut_val *a_full = anchor_row_with_link_prj2(doc, ar, l.rel.c_str(), l.role.c_str(), l.strength.c_str(), l.weight);

            if (akind == "path_glob" || akind == "file") {
                bool matched = (akind == "path_glob") ? (!cell_str(ar, 3).empty() && path_glob_match(cell_str(ar, 3), norm_path))
                                                       : (cell_str(ar, 3) == norm_path || obs_p == norm_path);
                if (!matched) continue;
                KStr f = "fresh";
                if (is_neg(l.mid, mrow) && cell_str(mrow, 3) != "task_summary") f = "broken";
                else if (akind == "file") {
                    f = watched_freshness_m(amut, obs);
                }
                if (!fresh_set.count(f)) continue;
                yyjson_mut_val *it = enrich_hit_item_prj2(doc, mrow, a_full, obs);
                obj_put(doc, it, "freshness", mut_str(doc, f));
                obj_put(doc, it, "overlap_lines", mut_int(doc, 0));
                obj_put(doc, it, "overlap_ratio", mut_real(doc, 0.0));
                file_v.push_back(it);
                continue;
            }

            if (!has_obs_lines || mstate == "deleted") continue;
            int64_t ov = (oe_i < e_q ? oe_i : e_q) - (os_i > s_q ? os_i : s_q) + 1;
            KStr f = watched_freshness_m(amut, obs);
            if (is_neg(l.mid, mrow) && cell_str(mrow, 3) != "task_summary") f = "broken";
            if (!fresh_set.count(f)) continue;
            yyjson_mut_val *it = enrich_hit_item_prj2(doc, mrow, a_full, obs);
            obj_put(doc, it, "freshness", mut_str(doc, f));
            int64_t ov_pos = ov > 0 ? ov : 0;
            obj_put(doc, it, "overlap_lines", mut_int(doc, ov_pos));
            double ratio = ov > 0 ? (static_cast<double>(ov) / static_cast<double>(e_q - s_q + 1)) : 0.0;
            obj_put(doc, it, "overlap_ratio", mut_real(doc, ratio));
            if (ov > 0) direct_v.push_back(it);
            else if (inc_ctx) {
                int64_t cs = s_q - ctx_lines < 1 ? 1 : s_q - ctx_lines;
                int64_t ce = e_q + ctx_lines;
                if (os_i <= ce && oe_i >= cs) ctx_v.push_back(it);
            }
        }
    }

    std::sort(direct_v.begin(), direct_v.end(), [](yyjson_mut_val *a, yyjson_mut_val *b) {
        double ra = m_real_f_prj_prj2(a, "overlap_ratio"), rb = m_real_f_prj_prj2(b, "overlap_ratio");
        if (ra != rb) return ra > rb;
        int sa = strength_rank_f_prj_prj2(m_str_f_prj_prj2(a, "strength")), sb = strength_rank_f_prj_prj2(m_str_f_prj_prj2(b, "strength"));
        if (sa != sb) return sa < sb;
        int fa = fresh_rank_f_prj_prj2(m_str_f_prj_prj2(a, "freshness")), fb = fresh_rank_f_prj_prj2(m_str_f_prj_prj2(b, "freshness"));
        if (fa != fb) return fa < fb;
        double wa = m_real_f_prj_prj2(a, "weight"), wb = m_real_f_prj_prj2(b, "weight");
        if (wa != wb) return wa > wb;
        if (m_str_f_prj_prj2(a, "memory_id") != m_str_f_prj_prj2(b, "memory_id")) return m_str_f_prj_prj2(a, "memory_id") < m_str_f_prj_prj2(b, "memory_id");
        if (m_str_f_prj_prj2(a, "anchor_id") != m_str_f_prj_prj2(b, "anchor_id")) return m_str_f_prj_prj2(a, "anchor_id") < m_str_f_prj_prj2(b, "anchor_id");
        return m_str_f_prj_prj2(a, "rel") < m_str_f_prj_prj2(b, "rel");
    });
    std::sort(ctx_v.begin(), ctx_v.end(), [&](yyjson_mut_val *a, yyjson_mut_val *b) {
        int64_t da = m_int_f_prj_prj2(a, "obs_start") > s_q ? m_int_f_prj_prj2(a, "obs_start") - s_q : s_q - m_int_f_prj_prj2(a, "obs_start");
        int64_t db = m_int_f_prj_prj2(b, "obs_start") > s_q ? m_int_f_prj_prj2(b, "obs_start") - s_q : s_q - m_int_f_prj_prj2(b, "obs_start");
        if (da != db) return da < db;
        int fa = fresh_rank_f_prj_prj2(m_str_f_prj_prj2(a, "freshness")), fb = fresh_rank_f_prj_prj2(m_str_f_prj_prj2(b, "freshness"));
        if (fa != fb) return fa < fb;
        if (m_str_f_prj_prj2(a, "memory_id") != m_str_f_prj_prj2(b, "memory_id")) return m_str_f_prj_prj2(a, "memory_id") < m_str_f_prj_prj2(b, "memory_id");
        return m_str_f_prj_prj2(a, "anchor_id") < m_str_f_prj_prj2(b, "anchor_id");
    });
    std::sort(file_v.begin(), file_v.end(), [](yyjson_mut_val *a, yyjson_mut_val *b) {
        int ma = m_str_f_prj_prj2(a, "match_state") != "deleted" ? 0 : 1;
        int mb = m_str_f_prj_prj2(b, "match_state") != "deleted" ? 0 : 1;
        if (ma != mb) return ma < mb;
        int fa = fresh_rank_f_prj_prj2(m_str_f_prj_prj2(a, "freshness")), fb = fresh_rank_f_prj_prj2(m_str_f_prj_prj2(b, "freshness"));
        if (fa != fb) return fa < fb;
        double wa = m_real_f_prj_prj2(a, "weight"), wb = m_real_f_prj_prj2(b, "weight");
        if (wa != wb) return wa > wb;
        if (m_str_f_prj_prj2(a, "memory_id") != m_str_f_prj_prj2(b, "memory_id")) return m_str_f_prj_prj2(a, "memory_id") < m_str_f_prj_prj2(b, "memory_id");
        return m_str_f_prj_prj2(a, "anchor_id") < m_str_f_prj_prj2(b, "anchor_id");
    });

    auto finish_bucket = [&](const kimix::vector<yyjson_mut_val *> &vec) -> yyjson_mut_val * {
        yyjson_mut_val *arr = mut_arr(doc);
        kimix::map<KStr, bool> seen;
        int64_t cnt = 0;
        for (auto *it : vec) {
            if (cnt >= top_k) break;
            KStr k = tri_key_f_prj_prj2(it);
            if (seen.count(k)) continue;
            seen[k] = true;
            obj_put(doc, it, "indirect", mut_bool(doc, false));
            arr_push(doc, arr, it);
            ++cnt;
        }
        return arr;
    };

    yyjson_mut_val *direct_arr = finish_bucket(direct_v);
    yyjson_mut_val *file_arr = finish_bucket(file_v);
    yyjson_mut_val *ctx_arr = finish_bucket(ctx_v);

    yyjson_mut_val *ind_arr = mut_arr(doc);
    if (inc_ind && yyjson_mut_arr_size(direct_arr) > 0) {
        kimix::map<KStr, bool> present, nb_set;
        for (size_t i = 0; i < yyjson_mut_arr_size(direct_arr) + yyjson_mut_arr_size(file_arr) + yyjson_mut_arr_size(ctx_arr); ++i) {
            yyjson_mut_val *arrs[3] = {direct_arr, file_arr, ctx_arr};
            (void)arrs;
        }
        yyjson_mut_val *all_b[3] = {direct_arr, file_arr, ctx_arr};
        for (int b = 0; b < 3; ++b) {
            size_t sz = yyjson_mut_arr_size(all_b[b]);
            for (size_t i = 0; i < sz; ++i) present[m_str_f_prj_prj2(yyjson_mut_arr_get(all_b[b], i), "memory_id")] = true;
        }
        for (size_t i = 0; i < yyjson_mut_arr_size(direct_arr); ++i) {
            KStr mid = m_str_f_prj_prj2(yyjson_mut_arr_get(direct_arr, i), "memory_id");
            auto qr = db_exec(db.raw, "SELECT src_id, dst_id, rel FROM memory_links WHERE src_id = ? AND rel IN ('related', 'supports', 'derived_from')",
                              {SqlVal::text(mid)});
            if (qr.ok) {
                for (const auto &r : qr.rows) {
                    KStr other = cell_str(r, 0) == mid ? cell_str(r, 1) : cell_str(r, 0);
                    if (!present.count(other)) nb_set[other] = true;
                }
            }
        }
        int64_t cnt = 0;
        for (const auto &kv : nb_set) {
            if (cnt >= top_k) break;
            Row mr;
            if (!db.get_memory_row(kv.first, mr) || !life_set.count(cell_str(mr, 9))) continue;
            yyjson_mut_val *o = mut_obj(doc);
            obj_put(doc, o, "memory_id", mut_str(doc, kv.first));
            obj_put(doc, o, "id", mut_str(doc, kv.first));
            obj_put(doc, o, "kind", mut_str(doc, cell_str(mr, 3)));
            obj_put(doc, o, "title", mut_str(doc, cell_str(mr, 4)));
            obj_put(doc, o, "version", mut_int(doc, cell_int(mr, 14)));
            obj_put(doc, o, "lifecycle", mut_str(doc, cell_str(mr, 9)));
            obj_put(doc, o, "trust_level", mut_str(doc, cell_str(mr, 11)));
            obj_put(doc, o, "indirect", mut_bool(doc, true));
            obj_put(doc, o, "freshness", mut_str(doc, "unknown"));
            obj_put(doc, o, "observation", mut_str(doc, "indirect"));
            arr_push(doc, ind_arr, o);
            ++cnt;
        }
    }

    yyjson_mut_val *out = mut_obj(doc);
    obj_put(doc, out, "snapshot_id", mut_str(doc, sid));
    obj_put(doc, out, "path", mut_str(doc, norm_path));
    obj_put(doc, out, "start_line", mut_int(doc, s_q));
    obj_put(doc, out, "end_line", mut_int(doc, e_q));
    obj_put(doc, out, "direct", direct_arr);
    obj_put(doc, out, "file_or_glob", file_arr);
    obj_put(doc, out, "context", ctx_arr);
    obj_put(doc, out, "indirect", ind_arr);
rl_tx.commit();
    return ok_val<yyjson_mut_val *>(out);
}

} // namespace kimix::runtime::memory
