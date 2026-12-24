// mem_common.cpp — Implementations for shared JSON/SQLite/UTF-8 helpers.

#include <runtime/memory/mem_common.h>
#include <llm/yyjson_alc.h>
#include <charconv>

namespace src_runtime_memory_mem_common {
using namespace kimix::runtime::memory;

static const char kHex[] = "0123456789abcdef";

static void append_int_str_f_cmn_cmn2(KStr &out, int64_t v) {
    char buf[32];
    auto res = std::to_chars(buf, buf + sizeof(buf), v);
    out.append(buf, static_cast<size_t>(res.ptr - buf));
}

static void append_escaped_f_cmn_cmn2(KStr &out, KStrView raw) {
    out.push_back('"');
    for (size_t i = 0; i < raw.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        switch (c) {
        case '"': out.append("\\\"", 2); break;
        case '\\': out.append("\\\\", 2); break;
        case '\b': out.append("\\b", 2); break;
        case '\f': out.append("\\f", 2); break;
        case '\n': out.append("\\n", 2); break;
        case '\r': out.append("\\r", 2); break;
        case '\t': out.append("\\t", 2); break;
        default:
            if (c < 0x20) {
                char buf[6] = {'\\', 'u', '0', '0', kHex[(c >> 4) & 0xF], kHex[c & 0xF]};
                out.append(buf, 6);
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
}

static void write_sorted_val_f_cmn_cmn2(KStr &out, yyjson_mut_val *val);

static void write_sorted_obj_f_cmn_cmn2(KStr &out, yyjson_mut_val *val) {
    kimix::map<KStr, yyjson_mut_val *> sorted;
    yyjson_mut_obj_iter iter = yyjson_mut_obj_iter_with(val);
    yyjson_mut_val *k = nullptr;
    while ((k = yyjson_mut_obj_iter_next(&iter)) != nullptr) {
        yyjson_mut_val *v = yyjson_mut_obj_iter_get_val(k);
        const char *ks = yyjson_mut_get_str(k);
        size_t kl = yyjson_mut_get_len(k);
        sorted[KStr(ks ? ks : "", kl)] = v;
    }
    out.push_back('{');
    bool first = true;
    for (const auto &kv : sorted) {
        if (!first) out.push_back(',');
        first = false;
        append_escaped_f_cmn_cmn2(out, kv.first);
        out.push_back(':');
        write_sorted_val_f_cmn_cmn2(out, kv.second);
    }
    out.push_back('}');
}

static void write_sorted_arr_f_cmn_cmn2(KStr &out, yyjson_mut_val *val) {
    out.push_back('[');
    size_t n = yyjson_mut_arr_size(val);
    for (size_t i = 0; i < n; ++i) {
        if (i) out.push_back(',');
        write_sorted_val_f_cmn_cmn2(out, yyjson_mut_arr_get(val, i));
    }
    out.push_back(']');
}

static void write_sorted_val_f_cmn_cmn2(KStr &out, yyjson_mut_val *val) {
    if (val == nullptr) { out.append("null", 4); return; }
    yyjson_type t = yyjson_mut_get_type(val);
    yyjson_subtype st = yyjson_mut_get_subtype(val);
    if (t == YYJSON_TYPE_NULL) { out.append("null", 4); return; }
    if (t == YYJSON_TYPE_BOOL) {
        if (yyjson_mut_get_bool(val)) out.append("true", 4); else out.append("false", 5);
        return;
    }
    if (t == YYJSON_TYPE_NUM) {
        if (st == YYJSON_SUBTYPE_SINT) {
            append_int_str_f_cmn_cmn2(out, yyjson_mut_get_sint(val));
        } else if (st == YYJSON_SUBTYPE_UINT) {
            char buf[32];
            auto res = std::to_chars(buf, buf + sizeof(buf), yyjson_mut_get_uint(val));
            out.append(buf, static_cast<size_t>(res.ptr - buf));
        } else {
            KStr tmp = json_stringify(val);
            out.append(tmp);
        }
        return;
    }
    if (t == YYJSON_TYPE_STR) {
        append_escaped_f_cmn_cmn2(out, KStrView(yyjson_mut_get_str(val), yyjson_mut_get_len(val)));
        return;
    }
    if (t == YYJSON_TYPE_ARR) { write_sorted_arr_f_cmn_cmn2(out, val); return; }
    if (t == YYJSON_TYPE_OBJ) { write_sorted_obj_f_cmn_cmn2(out, val); return; }
    out.append("null", 4);
}

static bool bind_params_f_cmn_cmn2(sqlite3_stmt *stmt, const Params &params, KStr &err_msg) {
    for (size_t i = 0; i < params.size(); ++i) {
        int idx = static_cast<int>(i + 1);
        const SqlVal &p = params[i];
        int rc = SQLITE_OK;
        switch (p.kind) {
        case SqlVal::Null: rc = sqlite3_bind_null(stmt, idx); break;
        case SqlVal::Int: rc = sqlite3_bind_int64(stmt, idx, static_cast<sqlite3_int64>(p.i)); break;
        case SqlVal::Real: rc = sqlite3_bind_double(stmt, idx, p.d); break;
        case SqlVal::Text:
            rc = sqlite3_bind_text(stmt, idx, p.s.data(), static_cast<int>(p.s.size()), SQLITE_TRANSIENT);
            break;
        case SqlVal::Blob:
            rc = sqlite3_bind_blob(stmt, idx, p.s.data(), static_cast<int>(p.s.size()), SQLITE_TRANSIENT);
            break;
        }
        if (rc != SQLITE_OK) {
            const char *m = sqlite3_errstr(rc);
            if (m) err_msg.assign(m);
            return false;
        }
    }
    return true;
}

} // namespace src_runtime_memory_mem_common

using namespace src_runtime_memory_mem_common;

namespace kimix::runtime::memory {

yyjson_doc *json_parse(KStrView text) {
    return yyjson_read_opts(const_cast<char *>(text.data()), text.size(), 0, &kimix::llm::kYYJsonAlcMi, nullptr);
}

yyjson_doc *json_parse_or_null(KStrView text) {
    return json_parse(text);
}

yyjson_mut_doc *new_doc() {
    return yyjson_mut_doc_new(&kimix::llm::kYYJsonAlcMi);
}

void free_doc(yyjson_mut_doc *d) {
    if (d) yyjson_mut_doc_free(d);
}

KStr json_stringify(yyjson_mut_val *val) {
    size_t len = 0;
    char *s = yyjson_mut_val_write_opts(val, 0, &kimix::llm::kYYJsonAlcMi, &len, nullptr);
    if (!s) return "{}";
    KStr out(s, len);
    kimix::deallocate(s);
    return out;
}

KStr json_stringify_sorted(yyjson_mut_val *val) {
    KStr out;
    out.reserve(256);
    write_sorted_val_f_cmn_cmn2(out, val);
    return out;
}

KStr json_escape_string(KStrView raw) {
    KStr out;
    out.reserve(raw.size() + 2);
    append_escaped_f_cmn_cmn2(out, raw);
    return out;
}

KStr json_envelope_ok(KStrView data_json) {
    KStr out = "{\"ok\":true,\"data\":";
    out.append(data_json.data(), data_json.size());
    out.push_back('}');
    return out;
}

KStr json_envelope_err(const Err &err) {
    KStr out = "{\"ok\":false,\"error\":{\"code\":";
    out.append(json_escape_string(err.code));
    out.append(",\"message\":");
    out.append(json_escape_string(err.message));
    out.append(",\"details\":");
    out.append(err.details_json.empty() ? "{}" : err.details_json);
    out.append("}}");
    return out;
}

const yyjson_val *obj_get(const yyjson_val *obj, KStrView key) {
    if (!obj || yyjson_get_type(obj) != YYJSON_TYPE_OBJ) return nullptr;
    return yyjson_obj_getn(obj, key.data(), key.size());
}

KStr val_str(const yyjson_val *v, KStrView def) {
    if (!v || yyjson_get_type(v) != YYJSON_TYPE_STR) return KStr(def.data(), def.size());
    const char *s = yyjson_get_str(v);
    return KStr(s ? s : "", yyjson_get_len(v));
}

KStr obj_str(const yyjson_val *obj, KStrView key, KStrView def) {
    const yyjson_val *v = obj_get(obj, key);
    if (!v || yyjson_is_null(v)) return KStr(def.data(), def.size());
    return val_str(v, def);
}

int64_t obj_int(const yyjson_val *obj, KStrView key, int64_t def) {
    const yyjson_val *v = obj_get(obj, key);
    if (!v) return def;
    if (yyjson_is_int(v)) return yyjson_get_sint(v);
    if (yyjson_is_real(v)) return static_cast<int64_t>(yyjson_get_real(v));
    return def;
}

bool obj_bool(const yyjson_val *obj, KStrView key, bool def) {
    const yyjson_val *v = obj_get(obj, key);
    if (!v || yyjson_get_type(v) != YYJSON_TYPE_BOOL) return def;
    return yyjson_get_bool(v);
}

double obj_real(const yyjson_val *obj, KStrView key, double def) {
    const yyjson_val *v = obj_get(obj, key);
    if (!v) return def;
    if (yyjson_is_real(v) || yyjson_is_int(v)) return yyjson_get_num(v);
    return def;
}

bool obj_has(const yyjson_val *obj, KStrView key) {
    return obj_get(obj, key) != nullptr;
}

yyjson_mut_val *mut_str(yyjson_mut_doc *doc, KStrView s) {
    return yyjson_mut_strncpy(doc, s.data(), s.size());
}
yyjson_mut_val *mut_int(yyjson_mut_doc *doc, int64_t v) {
    return yyjson_mut_sint(doc, v);
}
yyjson_mut_val *mut_real(yyjson_mut_doc *doc, double v) {
    return yyjson_mut_real(doc, v);
}
yyjson_mut_val *mut_bool(yyjson_mut_doc *doc, bool v) {
    return yyjson_mut_bool(doc, v);
}
yyjson_mut_val *mut_arr(yyjson_mut_doc *doc) {
    return yyjson_mut_arr(doc);
}
yyjson_mut_val *mut_obj(yyjson_mut_doc *doc) {
    return yyjson_mut_obj(doc);
}
void obj_put(yyjson_mut_doc *doc, yyjson_mut_val *obj, KStrView key, yyjson_mut_val *val) {
    yyjson_mut_obj_put(obj, yyjson_mut_strncpy(doc, key.data(), key.size()), val);
}
void arr_push(yyjson_mut_doc *doc, yyjson_mut_val *arr, yyjson_mut_val *val) {
    yyjson_mut_arr_append(arr, val);
}

yyjson_mut_val *clone_to_mut(yyjson_mut_doc *dst, const yyjson_val *src) {
    if (!src) return yyjson_mut_null(dst);
    yyjson_type t = yyjson_get_type(src);
    yyjson_subtype st = yyjson_get_subtype(src);
    if (t == YYJSON_TYPE_NULL) return yyjson_mut_null(dst);
    if (t == YYJSON_TYPE_BOOL) return yyjson_mut_bool(dst, yyjson_get_bool(src));
    if (t == YYJSON_TYPE_NUM) {
        if (st == YYJSON_SUBTYPE_SINT) return yyjson_mut_sint(dst, yyjson_get_sint(src));
        if (st == YYJSON_SUBTYPE_UINT) return yyjson_mut_uint(dst, yyjson_get_uint(src));
        return yyjson_mut_real(dst, yyjson_get_real(src));
    }
    if (t == YYJSON_TYPE_STR) return yyjson_mut_strncpy(dst, yyjson_get_str(src), yyjson_get_len(src));
    if (t == YYJSON_TYPE_ARR) {
        yyjson_mut_val *arr = yyjson_mut_arr(dst);
        size_t idx = 0, max = 0;
        yyjson_val *v = nullptr;
        yyjson_arr_foreach(src, idx, max, v) {
            yyjson_mut_arr_append(arr, clone_to_mut(dst, v));
        }
        return arr;
    }
    if (t == YYJSON_TYPE_OBJ) {
        yyjson_mut_val *obj = yyjson_mut_obj(dst);
        size_t idx = 0, max = 0;
        yyjson_val *k = nullptr;
        yyjson_val *v = nullptr;
        yyjson_obj_foreach(src, idx, max, k, v) {
            yyjson_mut_obj_put(obj, yyjson_mut_strncpy(dst, yyjson_get_str(k), yyjson_get_len(k)), clone_to_mut(dst, v));
        }
        return obj;
    }
    return yyjson_mut_null(dst);
}

KStr py_scalar_str(const yyjson_val *v) {
    if (!v || yyjson_is_null(v)) return "None";
    if (yyjson_is_str(v)) return val_str(v);
    if (yyjson_is_true(v)) return "True";
    if (yyjson_is_false(v)) return "False";
    yyjson_mut_doc *d = yyjson_mut_doc_new(&kimix::llm::kYYJsonAlcMi);
    if (!d) return "";
    yyjson_mut_val *m = clone_to_mut(d, v);
    yyjson_mut_doc_set_root(d, m);
    KStr out = json_stringify(yyjson_mut_doc_get_root(d));
    yyjson_mut_doc_free(d);
    return out;
}

KStr int_to_kstr(int64_t v) {
    char buf[32];
    auto res = std::to_chars(buf, buf + sizeof(buf), v);
    return KStr(buf, static_cast<size_t>(res.ptr - buf));
}

QueryResult db_exec(sqlite3 *db, KStrView sql, const Params &params) {
    QueryResult qr;
    if (!db) { qr.err_msg = "database is closed"; return qr; }
    sqlite3_stmt *stmt = nullptr;
    int rc = sqlite3_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &stmt, nullptr);
    if (rc != SQLITE_OK) {
        const char *m = sqlite3_errmsg(db);
        if (m) qr.err_msg.assign(m);
        if (stmt) sqlite3_finalize(stmt);
        return qr;
    }
    if (!bind_params_f_cmn_cmn2(stmt, params, qr.err_msg)) {
        sqlite3_finalize(stmt);
        return qr;
    }
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        Row row;
        int ncol = sqlite3_column_count(stmt);
        row.reserve(static_cast<size_t>(ncol));
        for (int c = 0; c < ncol; ++c) {
            Cell cell;
            int ctype = sqlite3_column_type(stmt, c);
            if (ctype == SQLITE_NULL) {
                cell.kind = Cell::Null;
            } else if (ctype == SQLITE_INTEGER) {
                cell.kind = Cell::Int;
                cell.i = static_cast<int64_t>(sqlite3_column_int64(stmt, c));
            } else if (ctype == SQLITE_FLOAT) {
                cell.kind = Cell::Real;
                cell.d = sqlite3_column_double(stmt, c);
            } else {
                cell.kind = ctype == SQLITE_BLOB ? Cell::Blob : Cell::Text;
                const void *ptr = ctype == SQLITE_BLOB ? sqlite3_column_blob(stmt, c) : sqlite3_column_text(stmt, c);
                int n = sqlite3_column_bytes(stmt, c);
                if (ptr && n > 0) cell.s.assign(static_cast<const char *>(ptr), static_cast<size_t>(n));
            }
            row.push_back(std::move(cell));
        }
        qr.rows.push_back(std::move(row));
    }
    if (rc != SQLITE_DONE) {
        const char *m = sqlite3_errmsg(db);
        if (m) qr.err_msg.assign(m);
        sqlite3_finalize(stmt);
        return qr;
    }
    qr.changes = sqlite3_changes(db);
    qr.last_rowid = static_cast<int64_t>(sqlite3_last_insert_rowid(db));
    qr.ok = true;
    sqlite3_finalize(stmt);
    return qr;
}

bool db_exec_script(sqlite3 *db, KStrView sql, KStr &err_msg) {
    char *em = nullptr;
    KStr sql_copy(sql.data(), sql.size());
    int rc = sqlite3_exec(db, sql_copy.c_str(), nullptr, nullptr, &em);
    if (rc != SQLITE_OK) {
        if (em) { err_msg.assign(em); sqlite3_free(em); }
        else err_msg = "sqlite3_exec failed";
        return false;
    }
    return true;
}

bool db_in_transaction(sqlite3 *db) {
    return db && sqlite3_get_autocommit(db) == 0;
}

Tx::Tx(sqlite3 *db) : db_(db), active_(false) {
    if (db_ && sqlite3_get_autocommit(db_) != 0) {
        char *em = nullptr;
        if (sqlite3_exec(db_, "BEGIN IMMEDIATE", nullptr, nullptr, &em) == SQLITE_OK) {
            active_ = true;
        } else if (em) {
            sqlite3_free(em);
        }
    }
}

Tx::~Tx() {
    if (active_ && db_) {
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    }
}

bool Tx::commit() {
    if (!active_) return true;
    active_ = false;
    return sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK;
}

void Tx::rollback() {
    if (active_ && db_) {
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        active_ = false;
    }
}

const Cell &cell_at(const Row &r, size_t idx) {
    static const Cell kEmpty{};
    return idx < r.size() ? r[idx] : kEmpty;
}

KStr cell_str(const Row &r, size_t idx) {
    const Cell &c = cell_at(r, idx);
    if (c.kind == Cell::Null) return KStr();
    if (c.kind == Cell::Int) { KStr s; append_int_str_f_cmn_cmn2(s, c.i); return s; }
    if (c.kind == Cell::Real) return KStr();
    return c.s;
}

bool cell_is_null(const Row &r, size_t idx) {
    return cell_at(r, idx).kind == Cell::Null;
}

int64_t cell_int(const Row &r, size_t idx) {
    const Cell &c = cell_at(r, idx);
    if (c.kind == Cell::Int) return c.i;
    if (c.kind == Cell::Real) return static_cast<int64_t>(c.d);
    if (c.kind == Cell::Text && !c.s.empty()) {
        int64_t out = 0;
        std::from_chars(c.s.data(), c.s.data() + c.s.size(), out);
        return out;
    }
    return 0;
}

double cell_real(const Row &r, size_t idx) {
    const Cell &c = cell_at(r, idx);
    if (c.kind == Cell::Real) return c.d;
    if (c.kind == Cell::Int) return static_cast<double>(c.i);
    return 0.0;
}

U8Char utf8_decode_at(KStrView s, size_t pos) {
    if (pos >= s.size()) return {0, 0};
    unsigned char c0 = static_cast<unsigned char>(s[pos]);
    if (c0 < 0x80) return {c0, 1};
    if ((c0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
        uint32_t cp = ((c0 & 0x1F) << 6) | (static_cast<unsigned char>(s[pos + 1]) & 0x3F);
        if (cp >= 0x80) return {cp, 2};
    }
    if ((c0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
        uint32_t cp = ((c0 & 0x0F) << 12) | ((static_cast<unsigned char>(s[pos + 1]) & 0x3F) << 6) |
                      (static_cast<unsigned char>(s[pos + 2]) & 0x3F);
        if (cp >= 0x800) return {cp, 3};
    }
    if ((c0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
        uint32_t cp = ((c0 & 0x07) << 18) | ((static_cast<unsigned char>(s[pos + 1]) & 0x3F) << 12) |
                      ((static_cast<unsigned char>(s[pos + 2]) & 0x3F) << 6) |
                      (static_cast<unsigned char>(s[pos + 3]) & 0x3F);
        if (cp >= 0x10000) return {cp, 4};
    }
    return {c0, 1};
}

size_t utf8_next(KStrView s, size_t pos) {
    U8Char u = utf8_decode_at(s, pos);
    return pos + (u.len ? u.len : 1);
}

} // namespace kimix::runtime::memory
