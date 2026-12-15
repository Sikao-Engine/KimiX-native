/*
 * py_hybrid.cpp — Python bindings for the hybrid word/CJK tokenizer and
 * Porter stemmer (runtime_py.search).
 *
 * BINDING-LAYER ONLY (same conventions as py_search.cpp): bytes in/bytes
 * out, GIL released around every kernel call, Python objects built only
 * after the release guard destructs.
 *
 * Registered API on runtime_py.search:
 *   is_cjk_cp(cp: int) -> bool
 *   porter_stem(word: bytes) -> bytes        (ASCII word; kernel lowercases)
 *   hybrid_tokenize(normalized_text: bytes, stem: bool) -> list[bytes]
 *     (text must be normalized (lower + NFKC) and camel-split by the caller;
 *      the kernel does not normalize)
 */

#include <pybind11/pybind11.h>

#include <runtime/runtime.h>
#include <runtime/common/gil.h>
#include <runtime/search/hybrid_tokenizer.h>
#include "py_util.h"

using kimix_py_util::bytes_view;
using kimix_py_util::to_bytes;

namespace py = pybind11;

namespace src_runtime_py_py_hybrid {

bool hybrid_cjk_cp_from_py(py::object cp_obj, bool& result) {
    if (!PyLong_Check(cp_obj.ptr())) {
        throw py::type_error("cp must be an int");
    }
    int overflow = 0;
    const long long v = PyLong_AsLongLongAndOverflow(cp_obj.ptr(), &overflow);
    if (overflow != 0 || v < 0 || v > 0x10FFFFll) {
        result = false;
        return true;
    }
    result = kimix::runtime::search::is_cjk_cp(static_cast<uint32_t>(v));
    return true;
}

} // namespace src_runtime_py_py_hybrid
using namespace src_runtime_py_py_hybrid;

void py_register_hybrid(py::module_& m) {
    m.def("is_cjk_cp",
          [](py::object cp_obj) -> bool {
              bool result = false;
              return hybrid_cjk_cp_from_py(std::move(cp_obj), result) && result;
          },
          "True when cp falls in one of the 16 CJK/Hangul/Kana ranges of "
          "kimix.retrieval.is_cjk_char.",
          py::arg("cp"));

    m.def("porter_stem",
          [](py::bytes word) -> py::bytes {
              kimix::string_view view;
              if (!bytes_view(word, view)) {
                  throw py::error_already_set();
              }
              kimix::string result;
              {
                  kimix::runtime::common::gil_scoped_release release;
                  kimix::runtime::search::porter_stem_ascii(view, result);
              }
              return to_bytes(result);
          },
          "Porter stemmer for an ASCII word (bytes in/out; the kernel "
          "lowercases ASCII A-Z). The caller handles non-ASCII words.",
          py::arg("word"));

    m.def("hybrid_tokenize",
          [](py::bytes text, bool stem) -> py::list {
              kimix::string_view view;
              if (!bytes_view(text, view)) {
                  throw py::error_already_set();
              }
              kimix::vector<kimix::string> tokens;
              {
                  kimix::runtime::common::gil_scoped_release release;
                  kimix::runtime::search::hybrid_tokenize_normalized(
                      view, stem, tokens);
              }
              py::list out;
              for (const kimix::string& t : tokens) {
                  out.append(py::bytes(t.data(), t.size()));
              }
              return out;
          },
          "Hybrid word/CJK tokenizer over bytes; text must be normalized "
          "(lower + NFKC) and camel-split by the caller; the kernel does not "
          "normalize. Emits word tokens (Porter-stemmed when stem=True) and "
          "CJK unigrams/bigrams.",
          py::arg("normalized_text"), py::arg("stem"));
}
