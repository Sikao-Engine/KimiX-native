/*
 * py_browser_snapshot.cpp — Python bindings for the browser compact snapshot
 * renderer (runtime_py.tools).
 *
 * BINDING-LAYER ONLY. Reproduces the Python reference's object coercion
 * semantics while the GIL is held (str(), truthiness, `is True` / `is False`
 * identity, isinstance(str), int(), len(), .lower(), key presence), then
 * releases the GIL for the pure kernel renderer and builds the Python str
 * with surrogatepass decoding.
 *
 * The binding uses raw CPython fast paths for the common case (plain dicts
 * with str values) while falling back to the exact generic API for other
 * mappings/types:
 *   - dict keys are pre-created once per call (cached hash, no temp str);
 *   - exact ASCII strings skip PyObject_Str and get an in-place ASCII lower;
 *   - string encoding uses the unicode object's cached UTF-8 buffer and only
 *     falls back to PyUnicode_AsEncodedString("utf-8", "surrogatepass") for
 *     lone surrogates.
 *
 * Registered API on runtime_py.tools:
 *   render_compact_snapshot(*, elements, url, title, tab, tab_count,
 *                           element_total, snapshot_id, console=None,
 *                           network_failures=None) -> str
 */

#include <pybind11/pybind11.h>

#include <runtime/runtime.h>
#include <runtime/common/gil.h>
#include <runtime/tools/browser_snapshot.h>
#include "py_util.h"

namespace py = pybind11;

namespace src_runtime_py_py_browser_snapshot {

using kimix::runtime::tools::CompactElementInput;
using kimix::runtime::tools::CompactSnapshotInput;

// Borrowed (dict) or owned (mapping fallback) reference with RAII release.
struct BsRef {
    PyObject* p = nullptr;
    bool owned = false;

    BsRef() noexcept = default;
    BsRef(PyObject* ptr, bool own) noexcept : p(ptr), owned(own) {}
    BsRef(const BsRef&) = delete;
    BsRef& operator=(const BsRef&) = delete;
    ~BsRef() noexcept {
        if (owned && p != nullptr) {
            Py_DECREF(p);
        }
    }
    PyObject* get() const noexcept { return p; }
};

// item.get(key) (default == nullptr -> None) for a plain dict (fast path) or
// an arbitrary mapping. Only exact dicts take the fast path: a dict subclass
// may override .get() / __contains__, which the reference calls.
BsRef bs_item_get(PyObject* item, PyObject* key, PyObject* def = nullptr) {
    if (PyDict_CheckExact(item)) {
        PyObject* v = PyDict_GetItemWithError(item, key);
        if (v != nullptr) {
            return BsRef(v, false);
        }
        if (PyErr_Occurred() != nullptr) {
            throw py::error_already_set();
        }
        return BsRef(def != nullptr ? def : Py_None, false);
    }
    PyObject* res = def != nullptr
                        ? PyObject_CallMethod(item, "get", "OO", key, def)
                        : PyObject_CallMethod(item, "get", "O", key);
    if (res == nullptr) {
        throw py::error_already_set();
    }
    return BsRef(res, true);
}

// item[key] — used for the "expanded" value after the key-presence check
// (the reference evaluates item["expanded"], not item.get("expanded")).
BsRef bs_item_getitem(PyObject* item, PyObject* key) {
    if (PyDict_CheckExact(item)) {
        PyObject* v = PyDict_GetItemWithError(item, key);
        if (v != nullptr) {
            return BsRef(v, false);
        }
        if (PyErr_Occurred() == nullptr) {
            PyErr_SetObject(PyExc_KeyError, key);
        }
        throw py::error_already_set();
    }
    PyObject* res = PyObject_GetItem(item, key);
    if (res == nullptr) {
        throw py::error_already_set();
    }
    return BsRef(res, true);
}

// Python truthiness with fast paths for the common singletons/strings.
bool bs_py_truthy(PyObject* obj) {
    if (obj == Py_None || obj == Py_False) {
        return false;
    }
    if (obj == Py_True) {
        return true;
    }
    if (PyUnicode_CheckExact(obj)) {
        return PyUnicode_GET_LENGTH(obj) > 0;
    }
    const int r = PyObject_IsTrue(obj);
    if (r < 0) {
        throw py::error_already_set();
    }
    return r != 0;
}

// Encode a Python unicode object to WTF-8 bytes (surrogatepass for lone
// surrogates; cached UTF-8 buffer for ordinary strings).
kimix::string bs_unicode_wtf8(PyObject* obj) {
    Py_ssize_t len = 0;
    const char* data = PyUnicode_AsUTF8AndSize(obj, &len);
    if (data != nullptr) {
        return kimix::string(data, static_cast<size_t>(len));
    }
    PyErr_Clear();
    PyObject* b =
        PyUnicode_AsEncodedString(obj, "utf-8", "surrogatepass");
    if (b == nullptr) {
        throw py::error_already_set();
    }
    char* bytes = nullptr;
    Py_ssize_t blen = 0;
    const int rc = PyBytes_AsStringAndSize(b, &bytes, &blen);
    if (rc < 0) {
        Py_DECREF(b);
        throw py::error_already_set();
    }
    kimix::string out(bytes, static_cast<size_t>(blen));
    Py_DECREF(b);
    return out;
}

// str(obj) encoded UTF-8 with surrogatepass (WTF-8).
kimix::string bs_py_str_utf8(PyObject* obj) {
    if (PyUnicode_CheckExact(obj)) {
        return bs_unicode_wtf8(obj);
    }
    PyObject* s = PyObject_Str(obj);
    if (s == nullptr) {
        throw py::error_already_set();
    }
    kimix::string out = bs_unicode_wtf8(s);
    Py_DECREF(s);
    return out;
}

// str(obj).lower() encoded UTF-8 with surrogatepass. Pure-ASCII strings take
// a direct byte loop (no Python method call, no lower() allocation).
kimix::string bs_py_str_lower_utf8(PyObject* obj) {
    PyObject* s = obj;
    bool owned = false;
    if (!PyUnicode_CheckExact(obj)) {
        s = PyObject_Str(obj);
        if (s == nullptr) {
            throw py::error_already_set();
        }
        owned = true;
    }
    Py_ssize_t len = 0;
    const char* data = PyUnicode_AsUTF8AndSize(s, &len);
    if (data != nullptr) {
        bool ascii = true;
        for (Py_ssize_t i = 0; i < len; ++i) {
            if (static_cast<unsigned char>(data[i]) >= 0x80) {
                ascii = false;
                break;
            }
        }
        if (ascii) {
            kimix::string out;
            out.resize(static_cast<size_t>(len));
            for (Py_ssize_t i = 0; i < len; ++i) {
                char c = data[i];
                if (c >= 'A' && c <= 'Z') {
                    c = static_cast<char>(c - 'A' + 'a');
                }
                out[static_cast<size_t>(i)] = c;
            }
            if (owned) {
                Py_DECREF(s);
            }
            return out;
        }
    } else {
        PyErr_Clear();
    }
    PyObject* low = PyObject_CallMethod(s, "lower", nullptr);
    if (owned) {
        Py_DECREF(s);
    }
    if (low == nullptr) {
        throw py::error_already_set();
    }
    kimix::string out = bs_unicode_wtf8(low);
    Py_DECREF(low);
    return out;
}

// Python int(obj) conversion (truncates floats, parses strings, etc.).
int64_t bs_py_int64(PyObject* obj) {
    if (PyLong_CheckExact(obj)) {
        int overflow = 0;
        const long long v = PyLong_AsLongLongAndOverflow(obj, &overflow);
        if (v == -1 && PyErr_Occurred() != nullptr) {
            throw py::error_already_set();
        }
        if (overflow != 0) {
            throw py::value_error("integer does not fit in 64 bits");
        }
        return static_cast<int64_t>(v);
    }
    PyObject* l = PyNumber_Long(obj);
    if (l == nullptr) {
        throw py::error_already_set();
    }
    int overflow = 0;
    const long long v = PyLong_AsLongLongAndOverflow(l, &overflow);
    const bool err = (v == -1 && PyErr_Occurred() != nullptr);
    Py_DECREF(l);
    if (err) {
        throw py::error_already_set();
    }
    if (overflow != 0) {
        throw py::value_error("integer does not fit in 64 bits");
    }
    return static_cast<int64_t>(v);
}

py::str bs_py_str_from_wtf8(const kimix::string& s) {
    PyObject* obj = PyUnicode_DecodeUTF8(s.data(),
                                         static_cast<Py_ssize_t>(s.size()),
                                         "surrogatepass");
    if (obj == nullptr) {
        throw py::error_already_set();
    }
    return py::reinterpret_steal<py::str>(obj);
}

} // namespace src_runtime_py_py_browser_snapshot
using namespace src_runtime_py_py_browser_snapshot;

void py_register_browser_snapshot(py::module_& m) {
    m.def(
        "render_compact_snapshot",
        [](py::object elements, py::object url, py::object title,
           py::object tab, py::object tab_count, py::object element_total,
           py::object snapshot_id, py::object console,
           py::object network_failures) -> py::str {
            if (PyObject_Size(elements.ptr()) < 0) {
                throw py::error_already_set();
            }

            kimix::vector<CompactElementInput> items;

            const py::int_ zero(0);
            const py::str k_element("element");
            const py::str k_tag("tag");
            const py::str k_role("role");
            const py::str k_label("label");
            const py::str k_href("href");
            const py::str k_value("value");
            const py::str k_checked("checked");
            const py::str k_expanded("expanded");
            const py::str k_selected("selected");
            const py::str k_required("required");
            const py::str k_readonly("readonly");
            const py::str k_disabled("disabled");

            PyObject* raw_iter = PyObject_GetIter(elements.ptr());
            if (raw_iter == nullptr) {
                throw py::error_already_set();
            }
            py::object iter_obj = py::reinterpret_steal<py::object>(raw_iter);
            while (true) {
                PyObject* raw_item = PyIter_Next(iter_obj.ptr());
                if (raw_item == nullptr) {
                    break;
                }
                py::object item = py::reinterpret_steal<py::object>(raw_item);

                CompactElementInput e;

                // idx = int(item.get("element", 0))
                {
                    BsRef v =
                        bs_item_get(item.ptr(), k_element.ptr(), zero.ptr());
                    e.index = bs_py_int64(v.get());
                }

                // tag = str(detail.get("tag") or "").lower()
                // role = str(detail.get("role") or tag or "element").lower()
                {
                    BsRef tag_obj = bs_item_get(item.ptr(), k_tag.ptr());
                    const bool tag_truthy = bs_py_truthy(tag_obj.get());
                    if (tag_truthy) {
                        e.tag = bs_py_str_lower_utf8(tag_obj.get());
                    }
                    BsRef role_obj = bs_item_get(item.ptr(), k_role.ptr());
                    if (bs_py_truthy(role_obj.get())) {
                        e.role = bs_py_str_lower_utf8(role_obj.get());
                    } else if (tag_truthy) {
                        e.role = e.tag;
                    } else {
                        e.role = "element";
                    }
                }

                // label = str(item.get("label") or "")
                {
                    BsRef label_obj = bs_item_get(item.ptr(), k_label.ptr());
                    if (bs_py_truthy(label_obj.get())) {
                        e.label = bs_py_str_utf8(label_obj.get());
                    }
                }

                // href = item.get("href"); isinstance(href, str) and href
                {
                    BsRef href_obj = bs_item_get(item.ptr(), k_href.ptr());
                    PyObject* h = href_obj.get();
                    if (PyUnicode_Check(h) && PyUnicode_GET_LENGTH(h) > 0) {
                        e.has_href = true;
                        e.href = bs_unicode_wtf8(h);
                    }
                }

                // val = item.get("value"); isinstance(val, str) and val != ""
                {
                    BsRef val_obj = bs_item_get(item.ptr(), k_value.ptr());
                    PyObject* v = val_obj.get();
                    if (PyUnicode_Check(v) && PyUnicode_GET_LENGTH(v) > 0) {
                        e.has_value = true;
                        e.value = bs_unicode_wtf8(v);
                    }
                }

                // checked is True / is False (identity, bool singletons only)
                {
                    BsRef checked_obj =
                        bs_item_get(item.ptr(), k_checked.ptr());
                    PyObject* c = checked_obj.get();
                    if (c == Py_True) {
                        e.checked = 1;
                    } else if (c == Py_False) {
                        e.checked = 2;
                    }
                }

                // "expanded" in item and item["expanded"] is not None
                {
                    int contains = 0;
                    if (PyDict_CheckExact(item.ptr())) {
                        contains =
                            PyDict_Contains(item.ptr(), k_expanded.ptr());
                    } else {
                        contains = PySequence_Contains(
                            item.ptr(), k_expanded.ptr());
                    }
                    if (contains < 0) {
                        throw py::error_already_set();
                    }
                    if (contains == 1) {
                        BsRef exp_obj =
                            bs_item_getitem(item.ptr(), k_expanded.ptr());
                        PyObject* ex = exp_obj.get();
                        if (ex != Py_None) {
                            e.expanded = bs_py_truthy(ex) ? 1 : 2;
                        }
                    }
                }

                // selected / required / readonly / disabled `is True`
                e.selected = bs_item_get(item.ptr(), k_selected.ptr()).get() ==
                             Py_True;
                e.required = bs_item_get(item.ptr(), k_required.ptr()).get() ==
                             Py_True;
                e.readonly = bs_item_get(item.ptr(), k_readonly.ptr()).get() ==
                             Py_True;
                e.disabled = bs_item_get(item.ptr(), k_disabled.ptr()).get() ==
                             Py_True;

                items.push_back(std::move(e));
            }
            if (PyErr_Occurred() != nullptr) {
                throw py::error_already_set();
            }

            kimix::string url_s = bs_py_str_utf8(url.ptr());
            kimix::string title_s = bs_py_str_utf8(title.ptr());
            kimix::string snapshot_id_s = bs_py_str_utf8(snapshot_id.ptr());

            CompactSnapshotInput in;
            in.elements = kimix::span<const CompactElementInput>(
                items.data(), items.size());
            in.url = kimix::string_view(url_s.data(), url_s.size());
            in.title = kimix::string_view(title_s.data(), title_s.size());
            in.tab = bs_py_int64(tab.ptr());
            in.tab_count = bs_py_int64(tab_count.ptr());
            in.element_total = bs_py_int64(element_total.ptr());
            in.snapshot_id =
                kimix::string_view(snapshot_id_s.data(), snapshot_id_s.size());

            if (console.ptr() != Py_None && bs_py_truthy(console.ptr())) {
                const Py_ssize_t n = PyObject_Size(console.ptr());
                if (n < 0) {
                    throw py::error_already_set();
                }
                in.has_console = true;
                in.console_count = static_cast<int64_t>(n);
            }
            if (network_failures.ptr() != Py_None &&
                bs_py_truthy(network_failures.ptr())) {
                const Py_ssize_t n = PyObject_Size(network_failures.ptr());
                if (n < 0) {
                    throw py::error_already_set();
                }
                in.has_network_failures = true;
                in.network_failures_count = static_cast<int64_t>(n);
            }

            kimix::string result;
            {
                kimix::runtime::common::gil_scoped_release release;
                kimix::runtime::tools::render_compact_snapshot(in, result);
            }
            return bs_py_str_from_wtf8(result);
        },
        "Render a compact 1-line-per-element browser snapshot with e1 short "
        "refs. All arguments are keyword-only; Python coercion semantics are "
        "preserved exactly.",
        py::kw_only(), py::arg("elements"), py::arg("url"), py::arg("title"),
        py::arg("tab"), py::arg("tab_count"), py::arg("element_total"),
        py::arg("snapshot_id"), py::arg("console") = py::none(),
        py::arg("network_failures") = py::none());
}
