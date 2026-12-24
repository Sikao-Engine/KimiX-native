// mem_redact.cpp — Deterministic linear-time secret redaction and body normalization.

#include <runtime/memory/mem_redact.h>

namespace src_runtime_memory_mem_redact {
using namespace kimix::runtime::memory;

static bool is_word_char_f_red_red2(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c >= 0x80;
}
static bool is_key_char_f_red_red2(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}
static bool is_ws_char_f_red_red2(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}
static bool at_boundary_f_red_red2(KStrView s, size_t pos) {
    return pos == 0 || !is_word_char_f_red_red2(static_cast<unsigned char>(s[pos - 1]));
}
static bool match_lit_f_red_red2(KStrView s, size_t pos, KStrView lit) {
    return pos + lit.size() <= s.size() && s.compare(pos, lit.size(), lit.data(), lit.size()) == 0;
}
static KStr lower_ascii_f_red_red2(KStrView s) {
    KStr out(s.data(), s.size());
    for (size_t i = 0; i < out.size(); ++i) if (out[i] >= 'A' && out[i] <= 'Z') out[i] = static_cast<char>(out[i] - 'A' + 'a');
    return out;
}
static bool str_contains_f_red_red2(KStrView hay, KStrView needle) {
    return hay.find(needle) != KStrView::npos;
}

using Matcher = bool (*)(KStrView, size_t, size_t &, size_t &, KStr &); // returns match_end, repl_start_off? Simplify below.

struct SimpleMatch {
    bool hit = false;
    size_t end = 0;
    size_t rep_start = 0; // inclusive replacement span start (relative to text)
    size_t rep_end = 0;   // exclusive replacement span end (replaces text[rep_start..rep_end])
    KStr replacement;
};

static SimpleMatch m_pem_f_red_red2(KStrView s, size_t pos) {
    SimpleMatch r;
    const char *begin_lit = "-----BEGIN ";
    if (!match_lit_f_red_red2(s, pos, "-----BEGIN ")) return r;
    size_t p = pos + 11;
    // Greedy [A-Z0-9 ]* backtracking to a position where PRIVATE KEY----- follows:
    // Find candidate q such that s[q..q+16] == "PRIVATE KEY-----", q >= p, all chars s[p..q) in [A-Z0-9 ].
    size_t hdr_end = 0;
    for (size_t q = p; q + 16 <= s.size(); ++q) {
        if (match_lit_f_red_red2(s, q, "PRIVATE KEY-----")) {
            bool ok_chars = true;
            for (size_t k = p; k < q; ++k) {
                char c = s[k];
                if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ')) { ok_chars = false; break; }
            }
            if (!ok_chars) break; // non-class char encountered -> stop extending
            hdr_end = q + 16; // greedy backtrack picks last valid q before non-class break
        }
        char c = s[q];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ')) break;
    }
    if (hdr_end == 0) return r;
    // Non-greedy .*? -> earliest valid END marker after hdr_end.
    size_t end_lit_len = 0;
    for (size_t e = hdr_end; e + 15 <= s.size(); ++e) {
        if (match_lit_f_red_red2(s, e, "-----END ")) {
            size_t q2 = e + 9;
            size_t run_end = q2;
            while (run_end < s.size() && ((s[run_end] >= 'A' && s[run_end] <= 'Z') || (s[run_end] >= '0' && s[run_end] <= '9') || s[run_end] == ' ')) ++run_end;
            for (size_t q = q2; q + 16 <= run_end + 5; ++q) {
                if (match_lit_f_red_red2(s, q, "PRIVATE KEY-----")) {
                    size_t cand_end = q + 16;
                    if (cand_end <= run_end + 5) {
                        // Ensure all chars q2..q are in class (true by run_end bound when q <= run_end)
                        if (q <= run_end && cand_end <= run_end + 5) {
                            // Pick first END marker with greedy header backtrack -> largest q <= run_end.
                            size_t best_q = 0;
                            for (size_t qq = q2; qq + 16 <= run_end + 5 && qq <= run_end; ++qq) {
                                if (match_lit_f_red_red2(s, qq, "PRIVATE KEY-----") && qq + 16 <= run_end + 5) best_q = qq;
                            }
                            if (best_q) {
                                end_lit_len = best_q + 16 - e;
                                r.hit = true;
                                r.end = e + end_lit_len;
                                r.rep_start = pos;
                                r.rep_end = r.end;
                                r.replacement = "[REDACTED:private_key]";
                                return r;
                            }
                        }
                    }
                }
            }
        }
    }
    return r;
}

static SimpleMatch m_bearer_f_red_red2(KStrView s, size_t pos) {
    SimpleMatch r;
    if (!at_boundary_f_red_red2(s, pos) || !match_lit_f_red_red2(s, pos, "Bearer")) return r;
    size_t p = pos + 6;
    size_t sp = 0;
    while (p + sp < s.size() && (s[p + sp] == ' ' || s[p + sp] == '\t')) ++sp;
    if (sp == 0) return r;
    p += sp;
    size_t ts = p;
    while (p < s.size()) {
        char c = s[p];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '.' || c == '_' || c == '~' || c == '+' || c == '/' || c == '=';
        if (!ok) break;
        ++p;
    }
    if (p - ts < 12) return r;
    r.hit = true; r.end = p; r.rep_start = pos; r.rep_end = p;
    r.replacement = "Bearer [REDACTED:bearer]";
    return r;
}

static SimpleMatch m_sk_f_red_red2(KStrView s, size_t pos) {
    SimpleMatch r;
    if (!at_boundary_f_red_red2(s, pos) || !match_lit_f_red_red2(s, pos, "sk-")) return r;
    size_t p = pos + 3;
    size_t ts = p;
    while (p < s.size()) {
        char c = s[p];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) break;
        ++p;
    }
    if (p - ts < 16) return r;
    r.hit = true; r.end = p; r.rep_start = pos; r.rep_end = p;
    r.replacement = "[REDACTED:api_key]";
    return r;
}

static SimpleMatch m_gh_f_red_red2(KStrView s, size_t pos) {
    SimpleMatch r;
    if (!at_boundary_f_red_red2(s, pos)) return r;
    if (pos + 4 < s.size() && s[pos] == 'g' && s[pos + 1] == 'h') {
        char ch = s[pos + 2];
        bool okp = ch == 'p' || ch == 'o' || ch == 'u' || ch == 's' || ch == 'r';
        if (okp && s[pos + 3] == '_') {
            size_t p = pos + 4;
            size_t ts = p;
            while (p < s.size() && ((s[p] >= 'A' && s[p] <= 'Z') || (s[p] >= 'a' && s[p] <= 'z') || (s[p] >= '0' && s[p] <= '9'))) ++p;
            if (p - ts >= 20) {
                r.hit = true; r.end = p; r.rep_start = pos; r.rep_end = p;
                r.replacement = "[REDACTED:github_token]";
                return r;
            }
        }
    }
    if (match_lit_f_red_red2(s, pos, "github_pat_")) {
        size_t p = pos + 11;
        size_t ts = p;
        while (p < s.size() && ((s[p] >= 'A' && s[p] <= 'Z') || (s[p] >= 'a' && s[p] <= 'z') || (s[p] >= '0' && s[p] <= '9') || s[p] == '_')) ++p;
        if (p - ts >= 20) {
            r.hit = true; r.end = p; r.rep_start = pos; r.rep_end = p;
            r.replacement = "[REDACTED:github_token]";
            return r;
        }
    }
    return r;
}

static SimpleMatch m_aws_f_red_red2(KStrView s, size_t pos) {
    SimpleMatch r;
    if (!at_boundary_f_red_red2(s, pos) || !match_lit_f_red_red2(s, pos, "AKIA")) return r;
    size_t p = pos + 4;
    size_t ts = p;
    while (p < s.size() && ((s[p] >= '0' && s[p] <= '9') || (s[p] >= 'A' && s[p] <= 'Z'))) ++p;
    if (p - ts != 16) return r;
    if (p < s.size() && is_word_char_f_red_red2(static_cast<unsigned char>(s[p]))) return r; // trailing \b fails
    r.hit = true; r.end = p; r.rep_start = pos; r.rep_end = p;
    r.replacement = "[REDACTED:aws_key]";
    return r;
}

static SimpleMatch m_slack_f_red_red2(KStrView s, size_t pos) {
    SimpleMatch r;
    if (!at_boundary_f_red_red2(s, pos) || !match_lit_f_red_red2(s, pos, "xox")) return r;
    if (pos + 4 >= s.size()) return r;
    char k = s[pos + 3];
    if (!(k == 'b' || k == 'a' || k == 'p' || k == 'r' || k == 's') || s[pos + 4] != '-') return r;
    size_t p = pos + 5;
    size_t ts = p;
    while (p < s.size()) {
        char c = s[p];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
        if (!ok) break;
        ++p;
    }
    if (p - ts < 10) return r;
    r.hit = true; r.end = p; r.rep_start = pos; r.rep_end = p;
    r.replacement = "[REDACTED:slack_token]";
    return r;
}

static SimpleMatch m_urlcred_f_red_red2(KStrView s, size_t pos) {
    SimpleMatch r;
    char c0 = s[pos];
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z'))) return r;
    size_t p = pos + 1;
    while (p < s.size()) {
        char c = s[p];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '.' || c == '-';
        if (!ok) break;
        ++p;
    }
    if (!match_lit_f_red_red2(s, p, "://")) return r;
    size_t scheme_end = p + 3; // after '://'
    size_t u = scheme_end;
    while (u < s.size() && !is_ws_char_f_red_red2(s[u]) && s[u] != '/' && s[u] != '@' && s[u] != ':') ++u;
    if (u == scheme_end || u >= s.size() || s[u] != ':') return r;
    size_t pw = u + 1;
    size_t v = pw;
    while (v < s.size() && !is_ws_char_f_red_red2(s[v]) && s[v] != '/' && s[v] != '@') ++v;
    if (v == pw || v >= s.size() || s[v] != '@') return r;
    // Match group1 + user:pass + '@' — replacement inserts group1 + placeholder + '@'.
    r.hit = true;
    r.rep_start = pos;
    r.rep_end = v + 1;
    r.end = v + 1;
    r.replacement = KStr(s.data() + pos, scheme_end - pos) + "[REDACTED:url_credentials]@";
    return r;
}

static SimpleMatch m_env_f_red_red2(KStrView s, size_t pos) {
    SimpleMatch r;
    if (!is_key_char_f_red_red2(static_cast<unsigned char>(s[pos]))) return r;
    size_t p = pos;
    while (p < s.size() && is_key_char_f_red_red2(static_cast<unsigned char>(s[p]))) ++p;
    KStr key_low = lower_ascii_f_red_red2(s.substr(pos, p - pos));
    bool is_secret = str_contains_f_red_red2(key_low, "secret") || str_contains_f_red_red2(key_low, "token") ||
                     str_contains_f_red_red2(key_low, "password") || str_contains_f_red_red2(key_low, "api_key") ||
                     str_contains_f_red_red2(key_low, "private_key");
    if (!is_secret) return r;
    size_t q = p;
    while (q < s.size() && (s[q] == ' ' || s[q] == '\t')) ++q;
    if (q >= s.size() || s[q] != '=') return r;
    ++q;
    while (q < s.size() && (s[q] == ' ' || s[q] == '\t')) ++q;
    size_t vpos = q;
    size_t vend = 0;
    if (vpos < s.size() && (s[vpos] == '"' || s[vpos] == '\'')) {
        char quote = s[vpos];
        size_t close_q = vpos + 1;
        while (close_q < s.size() && s[close_q] != quote && s[close_q] != '\n') ++close_q;
        if (close_q < s.size() && s[close_q] == quote) vend = close_q + 1;
    }
    if (vend == 0) {
        size_t u = vpos;
        while (u < s.size() && !is_ws_char_f_red_red2(s[u]) && s[u] != '#') ++u;
        if (u > vpos) vend = u;
    }
    if (vend == 0 || vend <= vpos) return r;
    r.hit = true;
    r.rep_start = pos;
    r.rep_end = vend;
    r.end = vend;
    r.replacement = KStr(s.data() + pos, vpos - pos) + "[REDACTED:env_secret]";
    return r;
}

using RuleFn = SimpleMatch (*)(KStrView, size_t);

static KStr apply_rule_f_red_red2(KStrView text, RuleFn fn) {
    KStr out;
    out.reserve(text.size());
    size_t last = 0;
    size_t pos = 0;
    while (pos < text.size()) {
        SimpleMatch m = fn(text, pos);
        if (m.hit && m.end > pos) {
            out.append(text.data() + last, m.rep_start - last);
            out.append(m.replacement);
            last = m.rep_end;
            pos = m.end;
        } else {
            ++pos;
        }
    }
    if (last < text.size()) out.append(text.data() + last, text.size() - last);
    return out;
}

static yyjson_mut_val *redact_to_mut_red2(yyjson_mut_doc *doc, const yyjson_val *v) {
    if (!v) return yyjson_mut_null(doc);
    yyjson_type t = yyjson_get_type(v);
    if (t == YYJSON_TYPE_STR) {
        KStr rs = redact_secrets(val_str(v));
        return mut_str(doc, rs);
    }
    if (t == YYJSON_TYPE_ARR) {
        yyjson_mut_val *arr = mut_arr(doc);
        size_t idx = 0, max = 0;
        yyjson_val *item = nullptr;
        yyjson_arr_foreach(v, idx, max, item) arr_push(doc, arr, redact_to_mut_red2(doc, item));
        return arr;
    }
    if (t == YYJSON_TYPE_OBJ) {
        yyjson_mut_val *obj = mut_obj(doc);
        size_t idx = 0, max = 0;
        yyjson_val *k = nullptr;
        yyjson_val *val = nullptr;
        yyjson_obj_foreach(v, idx, max, k, val) {
            obj_put(doc, obj, val_str(k), redact_to_mut_red2(doc, val));
        }
        return obj;
    }
    return clone_to_mut(doc, v);
}

static KStr opt_str_body_f_red_red2(const yyjson_val *body, KStrView key) {
    const yyjson_val *v = obj_get(body, key);
    if (!v || yyjson_is_null(v) || yyjson_is_false(v)) return "";
    return py_scalar_str(v);
}

static bool non_blank_str_f_red_red2(const yyjson_val *v) {
    if (!v || !yyjson_is_str(v)) return false;
    KStr s = val_str(v);
    for (char c : s) if (!is_ws_char_f_red_red2(c)) return true;
    return false;
}

static yyjson_mut_val *str_list_cast_red2(yyjson_mut_doc *doc, const yyjson_val *arr) {
    yyjson_mut_val *out = mut_arr(doc);
    if (arr && yyjson_is_arr(arr)) {
        size_t idx = 0, max = 0;
        yyjson_val *item = nullptr;
        yyjson_arr_foreach(arr, idx, max, item) arr_push(doc, out, mut_str(doc, py_scalar_str(item)));
    }
    return out;
}

static KStr collapse_ws_preview_f_red_red2(KStrView text) {
    KStr out;
    bool in_ws = false;
    size_t i = 0;
    while (i < text.size()) {
        char c = text[i];
        if (is_ws_char_f_red_red2(c)) {
            if (!out.empty()) in_ws = true;
            ++i;
        } else {
            if (in_ws) out.push_back(' ');
            in_ws = false;
            out.push_back(c);
            ++i;
        }
    }
    return out;
}

} // namespace src_runtime_memory_mem_redact

using namespace src_runtime_memory_mem_redact;

namespace kimix::runtime::memory {

KStr redact_secrets(KStrView text) {
    if (text.empty()) return "";
    KStr s = text.empty() ? KStr() : KStr(text.data(), text.size());
    s = apply_rule_f_red_red2(s, m_pem_f_red_red2);
    s = apply_rule_f_red_red2(s, m_bearer_f_red_red2);
    s = apply_rule_f_red_red2(s, m_sk_f_red_red2);
    s = apply_rule_f_red_red2(s, m_gh_f_red_red2);
    s = apply_rule_f_red_red2(s, m_aws_f_red_red2);
    s = apply_rule_f_red_red2(s, m_slack_f_red_red2);
    s = apply_rule_f_red_red2(s, m_urlcred_f_red_red2);
    s = apply_rule_f_red_red2(s, m_env_f_red_red2);
    return s;
}

void redact_json_strings_inplace(yyjson_mut_val *val) {
    (void)val;
    // Kept as best-effort no-op helper; use redact_to_mut_red2/clone via normalize_body for full redaction.
}

Res<yyjson_mut_val *> normalize_body(yyjson_mut_doc *doc, KStrView kind, const yyjson_val *body) {
    if (!body || !yyjson_is_obj(body)) {
        return err_val<yyjson_mut_val *>("validation_error", "body must be a JSON object");
    }
    yyjson_mut_val *rb_mut = redact_to_mut_red2(doc, body);
    KStr rb_str = json_stringify(rb_mut);
    yyjson_doc *rb_doc = json_parse(rb_str);
    if (!rb_doc) return err_val<yyjson_mut_val *>("validation_error", "body redaction failed");
    const yyjson_val *b = yyjson_doc_get_root(rb_doc);
    KStr k(kind.data(), kind.size());
    yyjson_mut_val *out = mut_obj(doc);

    auto finish = [&](yyjson_mut_val *o) {
        yyjson_doc_free(rb_doc);
        return ok_val<yyjson_mut_val *>(o);
    };

    if (k == "task_summary") {
        if (!non_blank_str_f_red_red2(obj_get(b, "goal"))) {
            yyjson_doc_free(rb_doc);
            return err_val<yyjson_mut_val *>("validation_error", "task_summary requires non-empty string 'goal'");
        }
        const yyjson_val *fa = obj_get(b, "failed_attempts");
        const yyjson_val *vr = obj_get(b, "verification");
        const yyjson_val *ce = obj_get(b, "code_evidence");
        const yyjson_val *cs = obj_get(b, "constraints");
        auto is_list_or_null = [](const yyjson_val *v) { return !v || yyjson_is_null(v) || yyjson_is_arr(v); };
        if (!is_list_or_null(fa) || !is_list_or_null(vr) || !is_list_or_null(ce) || !is_list_or_null(cs)) {
            yyjson_doc_free(rb_doc);
            return err_val<yyjson_mut_val *>("validation_error", "failed_attempts, verification, code_evidence must be lists");
        }
        obj_put(doc, out, "goal", mut_str(doc, val_str(obj_get(b, "goal"))));
        obj_put(doc, out, "constraints", str_list_cast_red2(doc, cs));
        obj_put(doc, out, "root_cause", mut_str(doc, opt_str_body_f_red_red2(b, "root_cause")));
        obj_put(doc, out, "approach", mut_str(doc, opt_str_body_f_red_red2(b, "approach")));
        obj_put(doc, out, "final_change_summary", mut_str(doc, opt_str_body_f_red_red2(b, "final_change_summary")));
        obj_put(doc, out, "failed_attempts", fa && yyjson_is_arr(fa) ? clone_to_mut(doc, fa) : mut_arr(doc));
        obj_put(doc, out, "verification", vr && yyjson_is_arr(vr) ? clone_to_mut(doc, vr) : mut_arr(doc));
        obj_put(doc, out, "code_evidence", str_list_cast_red2(doc, ce));
        return finish(out);
    }
    if (k == "lesson" || k == "experience" || k == "pitfall") {
        if (!non_blank_str_f_red_red2(obj_get(b, "when"))) {
            yyjson_doc_free(rb_doc);
            return err_val<yyjson_mut_val *>("validation_error", k + " requires non-empty string 'when'");
        }
        const yyjson_val *rv = obj_get(b, "rule");
        bool rule_ok = rv && yyjson_is_str(rv) && non_blank_str_f_red_red2(rv);
        const yyjson_val *sv = obj_get(b, "steps");
        bool steps_ok = sv && yyjson_is_arr(sv) && yyjson_arr_size(sv) > 0;
        if (!rule_ok && !steps_ok) {
            yyjson_doc_free(rb_doc);
            return err_val<yyjson_mut_val *>("validation_error", k + " requires non-empty 'rule' or non-empty 'steps'");
        }
        if (sv && !yyjson_is_null(sv) && !yyjson_is_arr(sv)) {
            yyjson_doc_free(rb_doc);
            return err_val<yyjson_mut_val *>("validation_error", "steps must be a list of strings");
        }
        obj_put(doc, out, "when", mut_str(doc, val_str(obj_get(b, "when"))));
        obj_put(doc, out, "symptom", mut_str(doc, opt_str_body_f_red_red2(b, "symptom")));
        obj_put(doc, out, "rule", (rv && yyjson_is_str(rv)) ? mut_str(doc, val_str(rv)) : mut_str(doc, ""));
        obj_put(doc, out, "steps", str_list_cast_red2(doc, sv));
        obj_put(doc, out, "why", mut_str(doc, opt_str_body_f_red_red2(b, "why")));
        obj_put(doc, out, "dont", mut_str(doc, opt_str_body_f_red_red2(b, "dont")));
        obj_put(doc, out, "verify", mut_str(doc, opt_str_body_f_red_red2(b, "verify")));
        obj_put(doc, out, "not_applicable_when", mut_str(doc, opt_str_body_f_red_red2(b, "not_applicable_when")));
        return finish(out);
    }
    if (k == "decision" || k == "fact") {
        if (!non_blank_str_f_red_red2(obj_get(b, "statement"))) {
            yyjson_doc_free(rb_doc);
            return err_val<yyjson_mut_val *>("validation_error", k + " requires non-empty string 'statement'");
        }
        const yyjson_val *al = obj_get(b, "alternatives_rejected");
        if (al && !yyjson_is_null(al) && !yyjson_is_arr(al)) {
            yyjson_doc_free(rb_doc);
            return err_val<yyjson_mut_val *>("validation_error", "alternatives_rejected must be a list of strings");
        }
        obj_put(doc, out, "statement", mut_str(doc, val_str(obj_get(b, "statement"))));
        obj_put(doc, out, "rationale", mut_str(doc, opt_str_body_f_red_red2(b, "rationale")));
        obj_put(doc, out, "alternatives_rejected", str_list_cast_red2(doc, al));
        obj_put(doc, out, "not_applicable_when", mut_str(doc, opt_str_body_f_red_red2(b, "not_applicable_when")));
        return finish(out);
    }
    yyjson_doc_free(rb_doc);
    return err_val<yyjson_mut_val *>("validation_error", "Unknown memory kind: " + k);
}

KStr rule_preview(KStrView kind, const yyjson_val *body, size_t limit) {
    if (!body || !yyjson_is_obj(body)) return "";
    KStr text;
    if (kind == "task_summary") text = obj_str(body, "goal", "");
    else if (kind == "decision" || kind == "fact") text = obj_str(body, "statement", "");
    else {
        text = obj_str(body, "rule", "");
        if (text.empty()) {
            const yyjson_val *steps = obj_get(body, "steps");
            if (steps && yyjson_is_arr(steps) && yyjson_arr_size(steps) > 0) {
                const yyjson_val *first = yyjson_arr_get(steps, 0);
                if (first && yyjson_is_str(first)) text = val_str(first);
            }
        }
    }
    KStr collapsed = collapse_ws_preview_f_red_red2(text);
    // Count codepoints for character-based limit parity with Python len().
    size_t cps = 0;
    size_t pos = 0;
    size_t byte_at_limit_minus_3 = collapsed.size();
    while (pos < collapsed.size()) {
        if (cps == (limit >= 3 ? limit - 3 : 0)) byte_at_limit_minus_3 = pos;
        pos = utf8_next(collapsed, pos);
        ++cps;
    }
    if (cps <= limit) return collapsed;
    size_t cut = limit >= 3 ? byte_at_limit_minus_3 : 0;
    // Trim trailing space before '...' per Python .rstrip() on truncated slice.
    while (cut > 0 && (collapsed[cut - 1] == ' ' || collapsed[cut - 1] == '\t')) --cut;
    return ksub(collapsed, 0, cut) + "...";
}

} // namespace kimix::runtime::memory
