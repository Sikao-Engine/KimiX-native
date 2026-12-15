/*
 * browser_snapshot.h — Browser compact snapshot renderer
 * (kimix::runtime::tools).
 *
 * Native port of the Python reference in kimi-agent
 * kimi-cli/src/kimi_cli/tools/browser_use/backend.py (new in commit
 * afffefa79):
 *   - _normalize_compact_role (lines 517-527)
 *   - render_compact_snapshot (lines 529-587)
 *
 * The kernel is a pure UTF-8 (WTF-8 / surrogatepass) formatter over an
 * already-coerced input struct. All Python object semantics (str(),
 * truthiness, `is True` identity, isinstance(str), int(), len(), `.lower()`)
 * are reproduced by the pybind11 binding layer while the GIL is held; the
 * kernel receives plain byte strings and flags. Documented contract:
 *   - `tag` and `role` hold the already-lowered str(...) values; the binding
 *     applies the reference `str(x or "").lower()` / `str(role or tag or
 *     "element").lower()` coercion.
 *   - `label` is raw str(...) bytes; the kernel replaces LF with space,
 *     strips Python Unicode whitespace, and clips to 120 code points
 *     (>120 -> first 117 + "...").
 *   - `value` is raw non-empty str bytes when has_value; the kernel excludes
 *     it for checkbox/radio/button/submit roles and clips >80 code points to
 *     first 77 + "...".
 *   - `checked`: 0 none / 1 `is True` / 2 `is False`.
 *   - `expanded`: 0 key absent or None / 1 truthy / 2 falsy.
 *   - `has_console`/`has_network_failures` carry the Python truthiness result
 *     and the precomputed len() count.
 * All length checks/slicing are in Unicode code points, never bytes.
 *
 * Pure C++ kernel: no Python includes; GIL released in the binding layer.
 */

#pragma once

#include <core/kimix_core.h>

namespace kimix {
namespace runtime {
namespace tools {

struct CompactElementInput {
    int64_t index = 0;
    kimix::string tag;   // str(tag or "").lower()
    kimix::string role;  // str(role or tag or "element").lower()
    kimix::string label; // str(label or "")
    bool has_href = false;
    kimix::string href;
    bool has_value = false;
    kimix::string value;
    uint8_t checked = 0;  // 0 none, 1 True, 2 False
    uint8_t expanded = 0; // 0 absent/None, 1 truthy, 2 falsy
    bool selected = false;
    bool required = false;
    bool readonly = false;
    bool disabled = false;
};

struct CompactSnapshotInput {
    kimix::span<const CompactElementInput> elements;
    kimix::string_view url;
    kimix::string_view title;
    int64_t tab = 0;
    int64_t tab_count = 0;
    int64_t element_total = 0;
    kimix::string_view snapshot_id;
    bool has_console = false;
    int64_t console_count = 0;
    bool has_network_failures = false;
    int64_t network_failures_count = 0;
};

// Render the compact 1-line-per-element snapshot. `out` is cleared first and
// receives the exact reference string (no trailing newline).
KIMIX_RUNTIME_API void render_compact_snapshot(const CompactSnapshotInput& in,
                                               kimix::string& out);

} // namespace tools
} // namespace runtime
} // namespace kimix
