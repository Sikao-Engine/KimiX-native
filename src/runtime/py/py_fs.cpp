/*
 * py_fs.cpp -- Python bindings for the native file-I/O kernels (runtime_py.fs).
 *
 * BINDING-LAYER ONLY: links the kimix::runtime::fs kernels (compiled into
 * kimix-llm) and pybind11. Every kernel call releases the GIL via
 * kimix::runtime::common::gil_scoped_release; Python objects are touched only
 * while the GIL is held (argument validation + encoding before the release,
 * result building + exception mapping after reacquire).
 *
 * Public surface (the 8 functions are a contract with kimix_native.fs):
 *   canonical_key(path, base=None) -> str
 *   file_lock_keys(paths, base=None) -> tuple[str, ...]
 *   atomic_write_bytes(path, data, preserve_mode=True) -> int
 *   atomic_write_text(path, text, encoding="utf-8", errors="strict",
 *                     preserve_mode=True) -> int
 *   atomic_append_bytes(path, data) -> int
 *   atomic_append_text(path, text, encoding="utf-8", errors="strict") -> int
 *   read_bytes(path) -> bytes
 *   read_text(path, encoding="utf-8", errors="strict") -> str
 *
 * Errors map to real Python OSError subclasses (FileNotFoundError,
 * PermissionError, IsADirectoryError, NotADirectoryError, FileExistsError)
 * with errno/winerror/filename; invalid_input -> ValueError; unsupported ->
 * NotImplementedError; Python codec failures surface as the natural
 * UnicodeEncodeError / UnicodeDecodeError before any filesystem effect.
 */
#include <pybind11/pybind11.h>

#include <core/kimix_core.h>
#include <runtime/common/gil.h>
#include <runtime/fs/atomic_file.h>
#include <runtime/fs/fs_types.h>
#include <runtime/fs/path_key.h>
#include <runtime/fs/path_util.h>
#include "py_util.h"

#include <cerrno>
#include <cstring>
#include <string>

namespace py = pybind11;

namespace src_runtime_py_py_fs {

using namespace kimix::runtime::fs;

kimix::string require_str(py::handle obj, const char *what) {
    if (!PyUnicode_Check(obj.ptr())) {
        throw py::type_error(std::string(what) + " must be str");
    }
    Py_ssize_t len = 0;
    const char *data = PyUnicode_AsUTF8AndSize(obj.ptr(), &len);
    if (data == nullptr) {
        throw py::error_already_set();
    }
    return kimix::string(data, static_cast<size_t>(len));
}

std::string require_encoding(py::handle obj, const char *what) {
    if (!PyUnicode_Check(obj.ptr())) {
        throw py::type_error(std::string(what) + " must be str");
    }
    Py_ssize_t len = 0;
    const char *data = PyUnicode_AsUTF8AndSize(obj.ptr(), &len);
    if (data == nullptr) {
        throw py::error_already_set();
    }
    return std::string(data, static_cast<size_t>(len));
}

bool status_is_os_derived(fs_status s) {
    switch (s) {
        case fs_status::not_found:
        case fs_status::permission_denied:
        case fs_status::is_directory:
        case fs_status::not_a_directory:
        case fs_status::already_exists:
        case fs_status::io_error:
            return true;
        default:
            return false;
    }
}

[[noreturn]] void throw_os_error(PyObject *exc_type, int errnum,
                                 const char *text, py::handle filename) {
    PyObject *args = Py_BuildValue("(isO)", errnum, text, filename.ptr());
    if (args == nullptr) {
        throw py::error_already_set();
    }
    PyObject *exc = PyObject_CallObject(exc_type, args);
    Py_DECREF(args);
    if (exc == nullptr) {
        throw py::error_already_set();
    }
    PyErr_SetObject(exc_type, exc);
    Py_DECREF(exc);
    throw py::error_already_set();
}

[[noreturn]] void raise_fs_error(const fs_result &r, py::handle filename) {
#if defined(KIMIX_PLATFORM_WINDOWS)
    if (r.native_error != 0 && status_is_os_derived(r.status)) {
        PyErr_SetExcFromWindowsErrWithFilenameObject(
            PyExc_OSError, static_cast<int>(r.native_error), filename.ptr());
        throw py::error_already_set();
    }
#else
    if (r.native_error != 0 && status_is_os_derived(r.status)) {
        const int saved = errno;
        errno = static_cast<int>(r.native_error);
        PyErr_SetFromErrnoWithFilenameObject(PyExc_OSError, filename.ptr());
        errno = saved;
        throw py::error_already_set();
    }
#endif
    switch (r.status) {
        case fs_status::not_found:
            throw_os_error(PyExc_FileNotFoundError, ENOENT,
                           "No such file or directory", filename);
        case fs_status::permission_denied:
            throw_os_error(PyExc_PermissionError, EACCES, "Permission denied",
                           filename);
        case fs_status::is_directory:
            throw_os_error(PyExc_IsADirectoryError, EISDIR, "Is a directory",
                           filename);
        case fs_status::not_a_directory:
            throw_os_error(PyExc_NotADirectoryError, ENOTDIR,
                           "Not a directory", filename);
        case fs_status::already_exists:
            throw_os_error(PyExc_FileExistsError, EEXIST, "File exists",
                           filename);
        case fs_status::invalid_input:
            throw py::value_error(r.message.empty()
                                      ? std::string("invalid input")
                                      : std::string(r.message.data(), r.message.size()));
        case fs_status::unsupported:
            PyErr_SetString(PyExc_NotImplementedError,
                            r.message.empty() ? "unsupported" : r.message.c_str());
            throw py::error_already_set();
        case fs_status::reentrant_error:
        case fs_status::io_error:
        default:
            PyErr_SetString(PyExc_OSError,
                            r.message.empty() ? "I/O error" : r.message.c_str());
            throw py::error_already_set();
    }
}

// Encode text with the Python codec; throws the natural UnicodeEncodeError
// (or TypeError for a non-bytes codec result) BEFORE any filesystem effect.
py::object encode_text(py::handle text_obj, const std::string &encoding,
                       const std::string &errors) {
    if (!PyUnicode_Check(text_obj.ptr())) {
        throw py::type_error("text must be str");
    }
    PyObject *raw = PyUnicode_AsEncodedString(text_obj.ptr(), encoding.c_str(),
                                              errors.c_str());
    if (raw == nullptr) {
        throw py::error_already_set();
    }
    py::object encoded = py::reinterpret_steal<py::object>(raw);
    if (!PyBytes_Check(encoded.ptr())) {
        throw py::type_error("encoder did not return bytes");
    }
    return encoded;
}

kimix::span<const std::byte> bytes_span(const py::object &encoded,
                                        Py_ssize_t *out_len) {
    char *buf = nullptr;
    Py_ssize_t len = 0;
    if (PyBytes_AsStringAndSize(encoded.ptr(), &buf, &len) < 0) {
        throw py::error_already_set();
    }
    if (out_len != nullptr) {
        *out_len = len;
    }
    return kimix::span<const std::byte>(
        reinterpret_cast<const std::byte *>(buf), static_cast<size_t>(len));
}

fs_result kernel_write(const kimix::string &path, kimix::span<const std::byte> data,
                       bool preserve_mode) {
    fs_result r;
    {
        kimix::runtime::common::gil_scoped_release release;
        r = atomic_write_bytes(view_of(path), data, preserve_mode);
    }
    return r;
}

fs_result kernel_append(const kimix::string &path, kimix::span<const std::byte> data) {
    fs_result r;
    {
        kimix::runtime::common::gil_scoped_release release;
        r = atomic_append_bytes(view_of(path), data);
    }
    return r;
}

read_file_result kernel_read(const kimix::string &path) {
    read_file_result r;
    {
        kimix::runtime::common::gil_scoped_release release;
        r = read_file_bytes(view_of(path));
    }
    return r;
}

} // namespace src_runtime_py_py_fs
using namespace src_runtime_py_py_fs;

void py_register_fs(py::module_ &m) {
    m.doc() = "Native file-I/O kernels (canonical path keys, atomic whole-file "
              "write/append/read).";

    m.def(
        "canonical_key",
        [](py::object path_obj, py::object base_obj) -> py::str {
            const kimix::string path = require_str(path_obj, "path");
            kimix::string base;
            if (!base_obj.is_none()) {
                base = require_str(base_obj, "base");
            }
            kimix::string key;
            {
                kimix::runtime::common::gil_scoped_release release;
                key = canonical_key(view_of(path), view_of(base));
            }
            return kimix_py_util::to_py_str(key);
        },
        "Canonical `file:` lock key (base=None means no base).",
        py::arg("path"), py::arg("base") = py::none());

    m.def(
        "file_lock_keys",
        [](py::object paths_obj, py::object base_obj) -> py::tuple {
            if (PyUnicode_Check(paths_obj.ptr()) || PyBytes_Check(paths_obj.ptr())) {
                throw py::type_error("paths must be a sequence of str or None");
            }
            PyObject *raw_seq = PySequence_Fast(
                paths_obj.ptr(), "paths must be a sequence of str or None");
            if (raw_seq == nullptr) {
                throw py::error_already_set();
            }
            py::object seq = py::reinterpret_steal<py::object>(raw_seq);
            const Py_ssize_t n = PySequence_Fast_GET_SIZE(seq.ptr());
            kimix::vector<kimix::string> path_list;
            path_list.reserve(static_cast<size_t>(n));
            for (Py_ssize_t i = 0; i < n; ++i) {
                PyObject *item = PySequence_Fast_GET_ITEM(seq.ptr(), i);
                if (item == Py_None) {
                    continue;
                }
                if (!PyUnicode_Check(item)) {
                    throw py::type_error("paths must be a sequence of str or None");
                }
                Py_ssize_t len = 0;
                const char *data = PyUnicode_AsUTF8AndSize(item, &len);
                if (data == nullptr) {
                    throw py::error_already_set();
                }
                path_list.emplace_back(data, static_cast<size_t>(len));
            }
            kimix::string base;
            if (!base_obj.is_none()) {
                base = require_str(base_obj, "base");
            }
            kimix::vector<kimix::string> keys;
            {
                kimix::runtime::common::gil_scoped_release release;
                keys = file_lock_keys(
                    kimix::span<const kimix::string>(path_list.data(),
                                                     path_list.size()),
                    view_of(base));
            }
            py::tuple result(keys.size());
            for (size_t i = 0; i < keys.size(); ++i) {
                result[i] = kimix_py_util::to_py_str(keys[i]);
            }
            return result;
        },
        "Deduplicated, sorted lock keys for a sequence of str|None (None skipped, "
        "base=None means no base).",
        py::arg("paths"), py::arg("base") = py::none());

    m.def(
        "atomic_write_bytes",
        [](py::object path_obj, py::object data_obj,
           bool preserve_mode) -> Py_ssize_t {
            const kimix::string path = require_str(path_obj, "path");
            if (!PyBytes_Check(data_obj.ptr())) {
                throw py::type_error("data must be bytes");
            }
            Py_ssize_t len = 0;
            const kimix::span<const std::byte> span = bytes_span(data_obj, &len);
            const fs_result r = kernel_write(path, span, preserve_mode);
            if (!r.ok()) {
                raise_fs_error(r, path_obj);
            }
            return len;
        },
        "Atomic whole-file byte publish (temp sibling + replace); returns the "
        "number of bytes written.",
        py::arg("path"), py::arg("data"), py::arg("preserve_mode") = true);

    m.def(
        "atomic_write_text",
        [](py::object path_obj, py::object text_obj, py::object encoding_obj,
           py::object errors_obj, bool preserve_mode) -> Py_ssize_t {
            const kimix::string path = require_str(path_obj, "path");
            if (!PyUnicode_Check(text_obj.ptr())) {
                throw py::type_error("text must be str");
            }
            const std::string encoding = require_encoding(encoding_obj, "encoding");
            const std::string errors = require_encoding(errors_obj, "errors");
            const Py_ssize_t char_len = PyUnicode_GetLength(text_obj.ptr());
            if (char_len < 0) {
                throw py::error_already_set();
            }
            const py::object encoded = encode_text(text_obj, encoding, errors);
            const kimix::span<const std::byte> span = bytes_span(encoded, nullptr);
            const fs_result r = kernel_write(path, span, preserve_mode);
            if (!r.ok()) {
                raise_fs_error(r, path_obj);
            }
            return char_len;
        },
        "Encode with the Python codec (before touching the target), then atomic "
        "whole-file publish; returns len(text).",
        py::arg("path"), py::arg("text"), py::arg("encoding") = "utf-8",
        py::arg("errors") = "strict", py::arg("preserve_mode") = true);

    m.def(
        "atomic_append_bytes",
        [](py::object path_obj, py::object data_obj) -> Py_ssize_t {
            const kimix::string path = require_str(path_obj, "path");
            if (!PyBytes_Check(data_obj.ptr())) {
                throw py::type_error("data must be bytes");
            }
            Py_ssize_t len = 0;
            const kimix::span<const std::byte> span = bytes_span(data_obj, &len);
            const fs_result r = kernel_append(path, span);
            if (!r.ok()) {
                raise_fs_error(r, path_obj);
            }
            return len;
        },
        "Lock-free read-current + concat + atomic write (missing target = "
        "empty); returns the number of bytes appended.",
        py::arg("path"), py::arg("data"));

    m.def(
        "atomic_append_text",
        [](py::object path_obj, py::object text_obj, py::object encoding_obj,
           py::object errors_obj) -> Py_ssize_t {
            const kimix::string path = require_str(path_obj, "path");
            if (!PyUnicode_Check(text_obj.ptr())) {
                throw py::type_error("text must be str");
            }
            const std::string encoding = require_encoding(encoding_obj, "encoding");
            const std::string errors = require_encoding(errors_obj, "errors");
            const Py_ssize_t char_len = PyUnicode_GetLength(text_obj.ptr());
            if (char_len < 0) {
                throw py::error_already_set();
            }
            const py::object encoded = encode_text(text_obj, encoding, errors);
            const kimix::span<const std::byte> span = bytes_span(encoded, nullptr);
            const fs_result r = kernel_append(path, span);
            if (!r.ok()) {
                raise_fs_error(r, path_obj);
            }
            return char_len;
        },
        "Encode with the Python codec (before touching the target), then atomic "
        "append; returns len(text).",
        py::arg("path"), py::arg("text"), py::arg("encoding") = "utf-8",
        py::arg("errors") = "strict");

    m.def(
        "read_bytes",
        [](py::object path_obj) -> py::bytes {
            const kimix::string path = require_str(path_obj, "path");
            const read_file_result rr = kernel_read(path);
            if (!rr.ok()) {
                raise_fs_error(rr.result, path_obj);
            }
            return py::bytes(reinterpret_cast<const char *>(rr.data.data()),
                             rr.data.size());
        },
        "Read a whole file as bytes.",
        py::arg("path"));

    m.def(
        "read_text",
        [](py::object path_obj, py::object encoding_obj,
           py::object errors_obj) -> py::object {
            const kimix::string path = require_str(path_obj, "path");
            const std::string encoding = require_encoding(encoding_obj, "encoding");
            const std::string errors = require_encoding(errors_obj, "errors");
            const read_file_result rr = kernel_read(path);
            if (!rr.ok()) {
                raise_fs_error(rr.result, path_obj);
            }
            const char *data = rr.data.empty()
                                   ? ""
                                   : reinterpret_cast<const char *>(rr.data.data());
            PyObject *decoded = PyUnicode_Decode(
                data, static_cast<Py_ssize_t>(rr.data.size()), encoding.c_str(),
                errors.c_str());
            if (decoded == nullptr) {
                throw py::error_already_set();
            }
            return py::reinterpret_steal<py::object>(decoded);
        },
        "Read a whole file and decode it with the Python codec.",
        py::arg("path"), py::arg("encoding") = "utf-8",
        py::arg("errors") = "strict");
}
