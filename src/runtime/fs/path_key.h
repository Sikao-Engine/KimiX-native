/*
 * path_key.h — canonical `file:` lock keys for kimix::runtime::fs.
 *
 * Semantics match kimi_cli/tools/concurrency.py::canonical_file_key:
 *   1. A relative path with a non-empty base resolves base against cwd when
 *      the base itself is relative, then joins base / path. With no base the
 *      relative path resolves against cwd during canonicalization.
 *   2. Canonicalize with weakly-canonical semantics (resolves symlinks and
 *      junctions for the existing prefix of a not-yet-created path and
 *      normalizes separators); on failure fall back to
 *      absolute(path).lexically_normal(); on failure use the normalized raw
 *      path.
 *   3. Normalize case exactly where the Python reference does: POSIX keeps
 *      native bytes (no case folding); Windows replaces '/' with '\' and
 *      lowercases (LCMapStringEx LOCALE_NAME_INVARIANT).
 *   4. Prefix with "file:".
 *
 * file_lock_keys() computes each key, deduplicates and sorts ascending by
 * byte order (UTF-8 byte order equals Unicode code-point order for valid
 * UTF-8, matching Python sorted()). It does NOT skip empty strings; the
 * Python binding filters None before calling.
 */
#pragma once

#include <core/kimix_core.h>
#include <runtime/fs/fs_types.h>

namespace kimix {
namespace runtime {
namespace fs {

// Canonical `file:` lock key. `base_utf8` empty means "no base" (the Python
// `base=None`); an empty path is valid and resolves to cwd.
KIMIX_RUNTIME_API kimix::string canonical_key(kimix::string_view path_utf8,
                                              kimix::string_view base_utf8 = {}) noexcept;

// Variant for an already-resolved filesystem path (wide-safe on Windows).
// Distinct name so string arguments never become ambiguous with the
// string_view form (filesystem::path has an implicit string constructor).
KIMIX_RUNTIME_API kimix::string canonical_key_path(const kimix::filesystem::path &path) noexcept;

// Alias kept for discoverability.
KIMIX_RUNTIME_API kimix::string canonical_key_from_path(const kimix::filesystem::path &path) noexcept;

// Deduplicated, sorted lock keys for `paths` (no None filtering at this level).
KIMIX_RUNTIME_API kimix::vector<kimix::string> file_lock_keys(
    kimix::span<const kimix::string_view> paths, kimix::string_view base_utf8 = {}) noexcept;

KIMIX_RUNTIME_API kimix::vector<kimix::string> file_lock_keys(
    kimix::span<const kimix::string> paths, kimix::string_view base_utf8 = {}) noexcept;

} // namespace fs
} // namespace runtime
} // namespace kimix
