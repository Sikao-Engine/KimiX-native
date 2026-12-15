/*
 * py_jsonl_search.cpp — Python bindings for the JSONL search tokenizer +
 * BM25 index kernels (runtime_py.search).
 *
 * BINDING-LAYER ONLY: bytes in/bytes out, GIL released around every kernel
 * call, Python objects built only after the release guard destructs.
 *
 * Registered API on runtime_py.search:
 *   jsonl_is_cjk_cp(cp: int) -> bool
 *   jsonl_tokenize(normalized_text: bytes) -> list[bytes]
 *   JsonlSearchIndex:
 *     .add_document(turn_id: int, tokens: list[bytes]) -> bool
 *     .search(tokens: list[bytes], top_k: int, allow_or_fallback: bool = True,
 *             min_match_ratio: float = 0.5) -> list[tuple[int, float]]
 *     .doc_count() / .total_length() / .doc_length(turn_id) /
 *     .has_document(turn_id) / .reset()
 */

#include <pybind11/pybind11.h>

#include <runtime/runtime.h>
#include <runtime/common/gil.h>
#include <runtime/search/jsonl_search.h>
#include "py_util.h"

using kimix_py_util::bytes_view;

namespace py = pybind11;

namespace src_runtime_py_py_jsonl_search {

using kimix::runtime::search::JsonlSearchHit;
using kimix::runtime::search::JsonlSearchIndex;

// Extract one token buffer view from a py::bytes item.
bool jsonl_item_view(py::handle item, kimix::string_view& view) {
    if (!PyBytes_Check(item.ptr())) {
        return false;
    }
    char* buf = nullptr;
    Py_ssize_t len = 0;
    if (PyBytes_AsStringAndSize(item.ptr(), &buf, &len) < 0) {
        return false;
    }
    view = kimix::string_view(buf, static_cast<size_t>(len));
    return true;
}

// Extract all token views from a py::list of py::bytes. The list/bytes
// objects stay alive for the whole call (held by the argument stack), so the
// views remain valid while the GIL is released.
bool jsonl_list_of_views(py::list items, kimix::vector<kimix::string_view>& views) {
    const Py_ssize_t n = PyList_GET_SIZE(items.ptr());
    views.reserve(static_cast<size_t>(n));
    for (Py_ssize_t i = 0; i < n; ++i) {
        py::handle item = PyList_GET_ITEM(items.ptr(), i);
        kimix::string_view v;
        if (!jsonl_item_view(item, v)) {
            return false;
        }
        views.push_back(v);
    }
    return true;
}

bool jsonl_cjk_cp_from_py(py::object cp_obj) {
    if (!PyLong_Check(cp_obj.ptr())) {
        throw py::type_error("cp must be an int");
    }
    int overflow = 0;
    const long long v = PyLong_AsLongLongAndOverflow(cp_obj.ptr(), &overflow);
    if (overflow != 0 || v < 0 || v > 0x10FFFFll) {
        return false;
    }
    return kimix::runtime::search::jsonl_is_cjk_cp(static_cast<uint32_t>(v));
}

} // namespace src_runtime_py_py_jsonl_search
using namespace src_runtime_py_py_jsonl_search;

void py_register_jsonl_search(py::module_& m) {
    m.def("jsonl_is_cjk_cp",
          [](py::object cp_obj) -> bool { return jsonl_cjk_cp_from_py(cp_obj); },
          "True when cp falls in one of the 9 CJK ranges of "
          "kimi_cli.soul.jsonl_search.is_cjk.",
          py::arg("cp"));

    m.def("jsonl_tokenize",
          [](py::bytes text) -> py::list {
              kimix::string_view view;
              if (!bytes_view(text, view)) {
                  throw py::error_already_set();
              }
              kimix::vector<kimix::string> tokens;
              {
                  kimix::runtime::common::gil_scoped_release release;
                  kimix::runtime::search::jsonl_tokenize_normalized(view,
                                                                    tokens);
              }
              py::list out;
              for (const kimix::string& t : tokens) {
                  out.append(py::bytes(t.data(), t.size()));
              }
              return out;
          },
          "Tokenize normalized text (NFKC + lower done by the caller): word "
          "runs whole, CJK runs into overlapping bigrams (1-char runs emit "
          "nothing).",
          py::arg("normalized_text"));

    py::class_<JsonlSearchIndex>(
        m, "JsonlSearchIndex",
        "Incremental postings + BM25 ranking index (jsonl_search.py "
        "InvertedSearchIndex contract).")
        .def(py::init<>())
        .def("add_document",
             [](JsonlSearchIndex& idx, int64_t turn_id,
                py::list tokens) -> bool {
                 kimix::vector<kimix::string_view> views;
                 if (!jsonl_list_of_views(tokens, views)) {
                     throw py::type_error("tokens must be a list of bytes");
                 }
                 bool added = false;
                 {
                     kimix::runtime::common::gil_scoped_release release;
                     added = idx.add_document(turn_id, views);
                 }
                 return added;
             },
             "Add a document's tokens (multiplicity counted). Returns False "
             "when turn_id already exists (state unchanged).",
             py::arg("turn_id"), py::arg("tokens"))
        .def("search",
             [](const JsonlSearchIndex& idx, py::list tokens, int64_t top_k,
                bool allow_or_fallback,
                double min_match_ratio) -> py::list {
                 kimix::vector<kimix::string_view> views;
                 if (!jsonl_list_of_views(tokens, views)) {
                     throw py::type_error("tokens must be a list of bytes");
                 }
                 kimix::vector<JsonlSearchHit> hits;
                 {
                     kimix::runtime::common::gil_scoped_release release;
                     idx.search(views, top_k, allow_or_fallback,
                                min_match_ratio, hits);
                 }
                 py::list out;
                 for (const JsonlSearchHit& h : hits) {
                     out.append(py::make_tuple(h.turn_id, h.score));
                 }
                 return out;
             },
             "Search over deduped unique tokens in order; returns ranked "
             "(turn_id, score) pairs sorted by (-score, turn_id) truncated to "
             "top_k.",
             py::arg("tokens"), py::arg("top_k"),
             py::arg("allow_or_fallback") = true,
             py::arg("min_match_ratio") = 0.5)
        .def("doc_count",
             [](const JsonlSearchIndex& idx) { return idx.doc_count(); },
             "Number of indexed documents.")
        .def("total_length",
             [](const JsonlSearchIndex& idx) { return idx.total_length(); },
             "Sum of all document token lengths.")
        .def("doc_length",
             [](const JsonlSearchIndex& idx, int64_t turn_id) {
                 return idx.doc_length(turn_id);
             },
             "Token count of turn_id (0 when absent).", py::arg("turn_id"))
        .def("has_document",
             [](const JsonlSearchIndex& idx, int64_t turn_id) {
                 return idx.has_document(turn_id);
             },
             "True when turn_id is indexed.", py::arg("turn_id"))
        .def("reset",
             [](JsonlSearchIndex& idx) {
                 kimix::runtime::common::gil_scoped_release release;
                 idx.reset();
             },
             "Clear all documents and postings.");
}
