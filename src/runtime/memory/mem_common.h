/* mem_common.h — Shared error types, canonical JSON helpers, and SQLite wrappers
 * for RepoMem C++ kernels. Pure C++20, exceptions disabled, no RTTI, kimix containers only.
 */

#pragma once

#include <core/kimix_core.h>
#include <sqlite3.h>

#include "yyjson.h"

namespace kimix::runtime::memory {

using KStr = kimix::string;
using KStrView = kimix::string_view;

struct Err {
    KStr code;
    KStr message;
    KStr details_json{"{}"}; // canonical JSON object string
};

template <typename T>
struct Res {
    bool ok = false;
    T value{};
    Err err{};
};

template <typename T>
Res<T> ok_val(T v) {
    Res<T> r;
    r.ok = true;
    r.value = std::move(v);
    return r;
}

template <typename T>
Res<T> err_val(KStr code, KStr msg, KStr details_json = "{}") {
    Res<T> r;
    r.ok = false;
    r.err = Err{std::move(code), std::move(msg), std::move(details_json)};
    return r;
}

// ---- JSON (yyjson with kimix allocator) -----------------------------------

yyjson_doc *json_parse(KStrView text);          // nullptr on parse error
yyjson_doc *json_parse_or_null(KStrView text);  // alias for convenience
yyjson_mut_doc *new_doc();                      // yyjson_mut_doc_new with kimix allocator
void free_doc(yyjson_mut_doc *d);               // safe null-aware free
KStr json_stringify(yyjson_mut_val *val);       // compact raw UTF-8 via yyjson writer
KStr json_stringify_sorted(yyjson_mut_val *val); // canonical keys sorted recursively
KStr json_escape_string(KStrView raw);          // JSON quoted string matching orjson
KStr json_envelope_ok(KStrView data_json);      // {"ok":true,"data":...}
KStr json_envelope_err(const Err &err);         // {"ok":false,"error":{...}}

// Typed readers on immutable yyjson values (return defaults when missing/wrong type).
const yyjson_val *obj_get(const yyjson_val *obj, KStrView key);
KStr val_str(const yyjson_val *v, KStrView def = "");
KStr obj_str(const yyjson_val *obj, KStrView key, KStrView def = "");
int64_t obj_int(const yyjson_val *obj, KStrView key, int64_t def = 0);
bool obj_bool(const yyjson_val *obj, KStrView key, bool def = false);
double obj_real(const yyjson_val *obj, KStrView key, double def = 0.0);
bool obj_has(const yyjson_val *obj, KStrView key);

// Mutable builder helpers (doc-allocated).
yyjson_mut_val *mut_str(yyjson_mut_doc *doc, KStrView s);
yyjson_mut_val *mut_int(yyjson_mut_doc *doc, int64_t v);
yyjson_mut_val *mut_real(yyjson_mut_doc *doc, double v);
yyjson_mut_val *mut_bool(yyjson_mut_doc *doc, bool v);
yyjson_mut_val *mut_arr(yyjson_mut_doc *doc);
yyjson_mut_val *mut_obj(yyjson_mut_doc *doc);
void obj_put(yyjson_mut_doc *doc, yyjson_mut_val *obj, KStrView key, yyjson_mut_val *val);
void arr_push(yyjson_mut_doc *doc, yyjson_mut_val *arr, yyjson_mut_val *val);
yyjson_mut_val *clone_to_mut(yyjson_mut_doc *dst, const yyjson_val *src);
KStr py_scalar_str(const yyjson_val *v); // str(value) approximation for string/number/bool/null
KStr int_to_kstr(int64_t v);

inline KStr ksub(KStrView s, size_t pos, size_t n) {
    if (pos >= s.size()) return KStr();
    size_t avail = s.size() - pos;
    return KStr(s.data() + pos, n < avail ? n : avail);
}
inline KStr ksub_all(KStrView s, size_t pos) { return ksub(s, pos, s.size()); }

// ---- SQLite wrappers -------------------------------------------------------

struct Cell {
    enum Kind { Null = 0, Int = 1, Real = 2, Text = 3, Blob = 4 } kind = Null;
    int64_t i = 0;
    double d = 0.0;
    KStr s; // text or blob bytes
};

using Row = kimix::vector<Cell>;

struct QueryResult {
    bool ok = false;
    KStr err_msg;
    int changes = 0;
    int64_t last_rowid = 0;
    kimix::vector<Row> rows;
};

struct SqlVal {
    enum Kind { Null, Int, Real, Text, Blob } kind = Null;
    int64_t i = 0;
    double d = 0.0;
    KStr s;

    static SqlVal null() { SqlVal v; v.kind = Null; return v; }
    static SqlVal integer(int64_t x) { SqlVal v; v.kind = Int; v.i = x; return v; }
    static SqlVal real(double x) { SqlVal v; v.kind = Real; v.d = x; return v; }
    static SqlVal text(KStr s) { SqlVal v; v.kind = Text; v.s = std::move(s); return v; }
    static SqlVal blob(KStr s) { SqlVal v; v.kind = Blob; v.s = std::move(s); return v; }
};

using Params = kimix::vector<SqlVal>;

QueryResult db_exec(sqlite3 *db, KStrView sql, const Params &params = {});
bool db_exec_script(sqlite3 *db, KStrView sql, KStr &err_msg);
bool db_in_transaction(sqlite3 *db);

class Tx {
public:
    explicit Tx(sqlite3 *db);
    ~Tx();
    bool commit(); // returns false if already committed/rolled back or COMMIT failed
    void rollback();
    bool ok() const { return active_; }

private:
    sqlite3 *db_ = nullptr;
    bool active_ = false;
};

// Column helpers on QueryResult rows.
const Cell &cell_at(const Row &r, size_t idx);
KStr cell_str(const Row &r, size_t idx);
bool cell_is_null(const Row &r, size_t idx);
int64_t cell_int(const Row &r, size_t idx);
double cell_real(const Row &r, size_t idx);

// ---- UTF-8 helpers ---------------------------------------------------------

struct U8Char {
    uint32_t cp;
    size_t len;
};

U8Char utf8_decode_at(KStrView s, size_t pos);
size_t utf8_next(KStrView s, size_t pos);

} // namespace kimix::runtime::memory
