// py_memory.cpp — pybind11 bindings for RepoMem (runtime_py.memory).

#include <pybind11/pybind11.h>

#include <runtime/common/gil.h>
#include <runtime/memory/mem_diff.h>
#include <runtime/memory/mem_hash.h>
#include <runtime/memory/mem_paths.h>
#include <runtime/memory/mem_redact.h>
#include <runtime/memory/mem_service.h>
#include <runtime/memory/mem_git.h>
#include <runtime/memory/mem_tokenize.h>

namespace py = pybind11;

namespace src_runtime_py_py_memory {
using namespace kimix::runtime::memory;

static KStr str_to_kstr_f_pym(py::str s) {
    PyObject *b = PyUnicode_AsEncodedString(s.ptr(), "utf-8", "surrogatepass");
    if (!b) throw py::error_already_set();
    char *buf = nullptr;
    Py_ssize_t len = 0;
    int rc = PyBytes_AsStringAndSize(b, &buf, &len);
    KStr out = (rc == 0 && buf) ? KStr(buf, static_cast<size_t>(len)) : KStr();
    Py_DECREF(b);
    if (rc != 0) throw py::error_already_set();
    return out;
}

static py::object kstr_to_py_obj_f_pym(KStrView sv) {
    return py::reinterpret_steal<py::object>(PyUnicode_DecodeUTF8(
        sv.data() ? sv.data() : "", static_cast<Py_ssize_t>(sv.size()), "surrogatepass"));
}

static KStr bytes_to_kstr_f_pym(py::bytes b) {
    char *buf = nullptr;
    Py_ssize_t len = 0;
    if (PyBytes_AsStringAndSize(b.ptr(), &buf, &len) < 0) throw py::error_already_set();
    return KStr(buf, static_cast<size_t>(len));
}

static py::list kvec_to_list_f_pym(const kimix::vector<KStr> &v) {
    py::list out;
    for (const auto &s : v) out.append(kstr_to_py_obj_f_pym(s));
    return out;
}

static kimix::vector<KStr> py_list_to_kvec_f_pym(py::list lst) {
    kimix::vector<KStr> out;
    size_t n = static_cast<size_t>(PyList_GET_SIZE(lst.ptr()));
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        py::handle item = PyList_GET_ITEM(lst.ptr(), static_cast<Py_ssize_t>(i));
        if (py::isinstance<py::str>(item)) {
            Py_ssize_t len = 0;
            const char *p = PyUnicode_AsUTF8AndSize(item.ptr(), &len);
            if (p) out.emplace_back(p, static_cast<size_t>(len));
        } else {
            py::str s = py::str(item);
            out.push_back(str_to_kstr_f_pym(s));
        }
    }
    return out;
}

} // namespace src_runtime_py_py_memory

using namespace src_runtime_py_py_memory;

void py_register_memory(py::module_ &m) {
    m.doc() = "RepoMem Git-native memory kernels and service (C++20 runtime).";

    m.def("blob_hash", [](py::bytes data) -> py::str {
        KStr d = bytes_to_kstr_f_pym(data);
        KStr out;
        {
            kimix::runtime::common::gil_scoped_release rel;
            out = blob_hash_bytes(d.data(), d.size());
        }
        return kstr_to_py_obj_f_pym(out);
    }, py::arg("data"));

    m.def("range_hash", [](py::str text, int64_t start_line, int64_t end_line) -> py::str {
        KStr t = str_to_kstr_f_pym(text);
        KStr out;
        Res<KStr> r;
        {
            kimix::runtime::common::gil_scoped_release rel;
            r = range_hash(t, start_line, end_line);
        }
        if (!r.ok) throw py::value_error(r.err.message.c_str());
        return kstr_to_py_obj_f_pym(r.value);
    }, py::arg("text"), py::arg("start_line"), py::arg("end_line"));

    m.def("norm_hash", [](py::str text, int64_t start_line, int64_t end_line) -> py::str {
        KStr t = str_to_kstr_f_pym(text);
        Res<KStr> r;
        {
            kimix::runtime::common::gil_scoped_release rel;
            r = norm_hash(t, start_line, end_line);
        }
        if (!r.ok) throw py::value_error(r.err.message.c_str());
        return kstr_to_py_obj_f_pym(r.value);
    }, py::arg("text"), py::arg("start_line"), py::arg("end_line"));

    m.def("identifier_tokens", [](py::str text) -> py::list {
        KStr t = str_to_kstr_f_pym(text);
        kimix::vector<KStr> v;
        {
            kimix::runtime::common::gil_scoped_release rel;
            v = identifier_tokens(t);
        }
        return kvec_to_list_f_pym(v);
    }, py::arg("text"));

    m.def("ngram_tokens", [](py::str text) -> py::list {
        KStr t = str_to_kstr_f_pym(text);
        kimix::vector<KStr> v;
        {
            kimix::runtime::common::gil_scoped_release rel;
            v = ngram_tokens(t, 4096);
        }
        return kvec_to_list_f_pym(v);
    }, py::arg("text"));

    m.def("build_word_match_query", [](py::str query, py::list keywords) -> py::str {
        KStr q = str_to_kstr_f_pym(query);
        auto kws = py_list_to_kvec_f_pym(keywords);
        KStr out;
        {
            kimix::runtime::common::gil_scoped_release rel;
            out = build_word_match_query(q, kws);
        }
        return kstr_to_py_obj_f_pym(out);
    }, py::arg("query"), py::arg("keywords") = py::list());

    m.def("build_ngram_match_query", [](py::str query) -> py::tuple {
        KStr q = str_to_kstr_f_pym(query);
        std::pair<KStr, KStr> p;
        {
            kimix::runtime::common::gil_scoped_release rel;
            p = build_ngram_match_query(q);
        }
        return py::make_tuple(kstr_to_py_obj_f_pym(p.first), kstr_to_py_obj_f_pym(p.second));
    }, py::arg("query"));

    m.def("like_pattern", [](py::str query) -> py::str {
        KStr q = str_to_kstr_f_pym(query);
        KStr out;
        {
            kimix::runtime::common::gil_scoped_release rel;
            out = like_pattern(q);
        }
        return kstr_to_py_obj_f_pym(out);
    }, py::arg("query"));

    m.def("normalize_repo_path", [](py::str path, bool allow_glob) -> py::str {
        KStr p = str_to_kstr_f_pym(path);
        Res<KStr> r;
        {
            kimix::runtime::common::gil_scoped_release rel;
            r = normalize_repo_path(p, allow_glob);
        }
        if (!r.ok) throw py::value_error(r.err.message.c_str());
        return kstr_to_py_obj_f_pym(r.value);
    }, py::arg("path"), py::arg("allow_glob") = false);

    m.def("path_glob_match", [](py::str pattern, py::str path) -> bool {
        KStr p = str_to_kstr_f_pym(pattern);
        KStr s = str_to_kstr_f_pym(path);
        bool ok = false;
        {
            kimix::runtime::common::gil_scoped_release rel;
            ok = path_glob_match(p, s);
        }
        return ok;
    }, py::arg("pattern"), py::arg("path"));

    m.def("git_run", [](py::str work_dir, py::list args) -> py::dict {
        fs::path wd = fs_path_from_utf8(str_to_kstr_f_pym(work_dir));
        auto kargs = py_list_to_kvec_f_pym(args);
        GitRunResult r;
        {
            kimix::runtime::common::gil_scoped_release rel;
            r = run_git(wd, kargs);
        }
        py::dict d;
        d["code"] = r.code;
        d["out"] = kstr_to_py_obj_f_pym(r.out);
        d["err"] = kstr_to_py_obj_f_pym(r.err);
        return d;
    }, py::arg("work_dir"), py::arg("args"));

    m.def("redact_secrets", [](py::str text) -> py::str {
        KStr t = str_to_kstr_f_pym(text);
        KStr out;
        {
            kimix::runtime::common::gil_scoped_release rel;
            out = redact_secrets(t);
        }
        return kstr_to_py_obj_f_pym(out);
    }, py::arg("text"));

    m.def("diff_hunks_json", [](py::str old_text, py::str new_text) -> py::bytes {
        KStr o = str_to_kstr_f_pym(old_text);
        KStr n = str_to_kstr_f_pym(new_text);
        KStr res;
        {
            kimix::runtime::common::gil_scoped_release rel;
            auto hunks = diff_hunks_from_texts(o, n);
            yyjson_mut_doc *d2 = new_doc();
            yyjson_mut_val *arr = mut_arr(d2);
            for (const auto &h : hunks) {
                yyjson_mut_val *obj = mut_obj(d2);
                obj_put(d2, obj, "old_start", mut_int(d2, h.old_start));
                obj_put(d2, obj, "old_len", mut_int(d2, h.old_len));
                obj_put(d2, obj, "new_start", mut_int(d2, h.new_start));
                obj_put(d2, obj, "new_len", mut_int(d2, h.new_len));
                arr_push(d2, arr, obj);
            }
            res = json_stringify(arr);
            free_doc(d2);
        }
        return py::bytes(res.data(), res.size());
    }, py::arg("old_text"), py::arg("new_text"));

    m.def("map_span_json", [](py::str old_text, py::str new_text, py::bytes req_json) -> py::bytes {
        KStr o = str_to_kstr_f_pym(old_text);
        KStr n = str_to_kstr_f_pym(new_text);
        KStr rq = bytes_to_kstr_f_pym(req_json);
        KStr out_str;
        {
            kimix::runtime::common::gil_scoped_release rel;
            yyjson_doc *rd = json_parse(rq);
            const yyjson_val *rp = rd ? yyjson_doc_get_root(rd) : nullptr;
            int64_t sl = obj_int(rp, "start_line", 1);
            int64_t el = obj_int(rp, "end_line", 1);
            KStr bnh = obj_str(rp, "bound_norm_hash", "");
            bool has_bnh = false;
            const yyjson_val *bnhv = obj_get(rp, "bound_norm_hash");
            if (bnhv && yyjson_is_str(bnhv)) { has_bnh = true; bnh = val_str(bnhv); }
            (void)has_bnh;
            KStr bsh = obj_str(rp, "bound_sig_hash", "");
            KStr ws = obj_str(rp, "watch_scope", "range");
            SpanMapResult m = map_span_lines(o, n, sl, el, bnh, bsh, ws);
            if (rd) yyjson_doc_free(rd);
            yyjson_mut_doc *d = new_doc();
            yyjson_mut_val *obj = mut_obj(d);
            obj_put(d, obj, "start_line", m.has_lines ? mut_int(d, m.start_line) : yyjson_mut_null(d));
            obj_put(d, obj, "end_line", m.has_lines ? mut_int(d, m.end_line) : yyjson_mut_null(d));
            obj_put(d, obj, "match_state", mut_str(d, m.match_state));
            obj_put(d, obj, "norm_hash", m.has_norm_hash ? mut_str(d, m.norm_hash) : yyjson_mut_null(d));
            obj_put(d, obj, "overlap_lines", mut_int(d, m.overlap_lines));
            obj_put(d, obj, "overlap_ratio", mut_real(d, m.overlap_ratio));
            out_str = json_stringify(obj);
            free_doc(d);
        }
        return py::bytes(out_str.data(), out_str.size());
    }, py::arg("old_text"), py::arg("new_text"), py::arg("req_json"));

    py::class_<MemoryService>(m, "MemoryService")
        .def(py::init([](py::str work_dir, py::str db_path, py::bytes options_json) -> std::unique_ptr<MemoryService> {
            KStr wd = str_to_kstr_f_pym(work_dir);
            KStr dp = str_to_kstr_f_pym(db_path);
            KStr opt = bytes_to_kstr_f_pym(options_json);
            std::unique_ptr<MemoryService> svc;
            {
                kimix::runtime::common::gil_scoped_release rel;
                svc = std::unique_ptr<MemoryService>(new MemoryService(KStrView(wd), KStrView(dp), KStrView(opt)));
            }
            return svc;
        }), py::arg("work_dir"), py::arg("db_path"), py::arg("options_json"))
        .def("call", [](MemoryService &self, py::str method, py::bytes params) -> py::bytes {
            KStr mname = str_to_kstr_f_pym(method);
            KStr pj = bytes_to_kstr_f_pym(params);
            KStr res;
            {
                kimix::runtime::common::gil_scoped_release rel;
                res = self.call(mname, pj);
            }
            return py::bytes(res.data(), res.size());
        }, py::arg("method"), py::arg("params"));
}
