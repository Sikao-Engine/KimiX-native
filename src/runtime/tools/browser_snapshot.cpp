/*
 * browser_snapshot.cpp — implementation of the browser compact snapshot
 * renderer (see header). Exact port of
 * kimi-cli/src/kimi_cli/tools/browser_use/backend.py::render_compact_snapshot.
 */

#include <runtime/tools/browser_snapshot.h>

#include <charconv>
#include <cstdint>

namespace kimix {
namespace runtime {
namespace tools {

namespace src_runtime_tools_browser_snapshot {

// Python str.isspace() over any code point (duplicated constant set; the
// hashline generator guards its own tables, this kernel owns only this small
// predicate).
bool bs_is_py_space_cp(uint32_t cp) noexcept {
    if (cp < 0x80) {
        if (cp >= 0x09 && cp <= 0x0D) {
            return true;
        }
        return cp >= 0x1C && cp <= 0x20;
    }
    return cp == 0x0085 || cp == 0x00A0 || cp == 0x1680 ||
           (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 || cp == 0x2029 ||
           cp == 0x202F || cp == 0x205F || cp == 0x3000;
}

// Decode one WTF-8 code point at `pos` (1-4 bytes incl. 3-byte surrogates).
// Invalid bytes decode as U+FFFD and advance 1 byte; never reads past end.
void bs_decode_wtf8(kimix::string_view s, size_t& pos, uint32_t& cp,
                 size_t& len) noexcept {
    const unsigned char b0 = static_cast<unsigned char>(s[pos]);
    const size_t n = s.size();
    if (b0 < 0x80) {
        cp = b0;
        len = 1;
        return;
    }
    if ((b0 & 0xE0) == 0xC0 && pos + 1 < n) {
        const unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        if ((b1 & 0xC0) == 0x80) {
            cp = (static_cast<uint32_t>(b0 & 0x1F) << 6) |
                 static_cast<uint32_t>(b1 & 0x3F);
            len = 2;
            return;
        }
    } else if ((b0 & 0xF0) == 0xE0 && pos + 2 < n) {
        const unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        const unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
            cp = (static_cast<uint32_t>(b0 & 0x0F) << 12) |
                 (static_cast<uint32_t>(b1 & 0x3F) << 6) |
                 static_cast<uint32_t>(b2 & 0x3F);
            len = 3;
            return;
        }
    } else if ((b0 & 0xF8) == 0xF0 && pos + 3 < n) {
        const unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        const unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        const unsigned char b3 = static_cast<unsigned char>(s[pos + 3]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 &&
            (b3 & 0xC0) == 0x80) {
            cp = (static_cast<uint32_t>(b0 & 0x07) << 18) |
                 (static_cast<uint32_t>(b1 & 0x3F) << 12) |
                 (static_cast<uint32_t>(b2 & 0x3F) << 6) |
                 static_cast<uint32_t>(b3 & 0x3F);
            len = 4;
            return;
        }
    }
    cp = 0xFFFD;
    len = 1;
}

void bs_append_i64(kimix::string& out, int64_t v) {
    char buf[32];
    auto res = std::to_chars(buf, buf + sizeof(buf), v);
    out.append(buf, static_cast<size_t>(res.ptr - buf));
}

void bs_append_sv(kimix::string& out, kimix::string_view sv) {
    out.append(sv.data(), sv.size());
}

// Append [from, to) of `data` with LF replaced by space.
void bs_append_label_span(kimix::string& out, const char* data, size_t from,
                       size_t to) {
    for (size_t i = from; i < to; ++i) {
        char c = data[i];
        if (c == '\n') {
            c = ' ';
        }
        out.push_back(c);
    }
}

// Compute the stripped / clipped span of `label` (after LF -> space and
// Python whitespace strip) as byte offsets into `label`. Returns false when
// the stripped label is empty.
bool bs_prepare_label(kimix::string_view label, size_t& out_start,
                   size_t& out_end, bool& clipped) {
    out_start = 0;
    out_end = 0;
    clipped = false;
    if (label.empty()) {
        return false;
    }
    size_t pos = 0;
    // leading strip
    size_t first_start = label.size();
    size_t first_end = 0;
    // trailing strip: track end of last non-space code point
    size_t stripped_end = 0;
    bool any = false;
    while (pos < label.size()) {
        const size_t cp_start = pos;
        uint32_t cp = 0;
        size_t len = 1;
        bs_decode_wtf8(label, pos, cp, len);
        pos += len;
        const bool space = bs_is_py_space_cp(cp);
        if (!space) {
            if (!any) {
                first_start = cp_start;
                any = true;
            }
            stripped_end = pos;
        }
    }
    if (!any) {
        return false;
    }
    (void)first_end;
    out_start = first_start;
    out_end = stripped_end;

    // Count code points in [out_start, out_end); clip > 120 -> first 117 + "..."
    size_t count = 0;
    pos = out_start;
    size_t cut = out_end;
    while (pos < out_end) {
        uint32_t cp = 0;
        size_t len = 1;
        bs_decode_wtf8(label, pos, cp, len);
        pos += len;
        ++count;
        if (count == 117) {
            cut = pos;
        }
    }
    if (count > 120) {
        out_end = cut;
        clipped = true;
    }
    return true;
}

// Clip `value` to <= 80 code points (>80 -> first 77 + "...").
void bs_append_clipped_value(kimix::string& out, kimix::string_view value) {
    size_t count = 0;
    size_t pos = 0;
    size_t cut = value.size();
    bool over = false;
    while (pos < value.size()) {
        const size_t cp_start = pos;
        uint32_t cp = 0;
        size_t len = 1;
        bs_decode_wtf8(value, pos, cp, len);
        pos += len;
        ++count;
        if (count == 77) {
            cut = pos;
        }
        if (count > 80) {
            over = true;
        }
        (void)cp_start;
    }
    if (over) {
        out.append(value.data(), cut);
        out.append("...");
    } else {
        out.append(value.data(), value.size());
    }
}

kimix::string_view bs_normalize_compact_role(
    const CompactElementInput& e) noexcept {
    const kimix::string_view tag(e.tag.data(), e.tag.size());
    const kimix::string_view role(e.role.data(), e.role.size());
    if (tag == "a" && role == "a") {
        return "link";
    }
    if (tag == "textarea") {
        return "textbox";
    }
    if (tag == "input") {
        if (role == "text" || role == "email" || role == "search" ||
            role == "url" || role == "tel" || role == "password" ||
            role == "number") {
            return "textbox";
        }
    }
    if (tag == "select") {
        return "combobox";
    }
    return role;
}

} // namespace src_runtime_tools_browser_snapshot
using namespace src_runtime_tools_browser_snapshot;

void render_compact_snapshot(const CompactSnapshotInput& in,
                             kimix::string& out) {
    out.clear();
    const int64_t shown = static_cast<int64_t>(in.elements.size());
    int64_t omitted = in.element_total - shown;
    if (omitted < 0) {
        omitted = 0;
    }

    // Header
    out.append("[tab ");
    bs_append_i64(out, in.tab);
    out.push_back('/');
    bs_append_i64(out, in.tab_count);
    out.append("] ");
    bs_append_sv(out, in.title);
    out.append(" \xE2\x80\x94 ");
    bs_append_sv(out, in.url);
    out.append(" (showing ");
    bs_append_i64(out, shown);
    out.push_back('/');
    bs_append_i64(out, in.element_total);
    if (omitted > 0) {
        out.append(", ");
        bs_append_i64(out, omitted);
        out.append(" omitted");
    }
    out.append("; snapshot_id=");
    bs_append_sv(out, in.snapshot_id);
    out.push_back(')');

    for (const CompactElementInput& item : in.elements) {
        out.push_back('\n');
        const kimix::string_view role = bs_normalize_compact_role(item);
        const kimix::string_view label_view(item.label.data(),
                                           item.label.size());
        const kimix::string_view value_view(item.value.data(),
                                            item.value.size());

        size_t label_start = 0;
        size_t label_end = 0;
        bool label_clipped = false;
        const bool has_label =
            bs_prepare_label(label_view, label_start, label_end, label_clipped);

        // Build the attribute list, tracking whether any attribute exists.
        bool has_attr = false;
        out.push_back('e');
        bs_append_i64(out, item.index);
        out.push_back(' ');
        bs_append_sv(out, role);
        if (has_label) {
            out.append(" \"");
            bs_append_label_span(out, item.label.data(), label_start, label_end);
            if (label_clipped) {
                out.append("...");
            }
            out.push_back('"');
        }

        auto begin_attr = [&]() {
            if (!has_attr) {
                out.append(" [");
                has_attr = true;
            } else {
                out.append(", ");
            }
        };

        // checked / unchecked
        if (item.checked == 1) {
            begin_attr();
            out.append("checked");
        } else if (item.checked == 2) {
            if (role == "checkbox" || role == "radio" ||
                role == "switch") {
                begin_attr();
                out.append("unchecked");
            }
        }
        // href
        if (item.has_href && !item.href.empty()) {
            begin_attr();
            out.append("href=");
            out.append(item.href.data(), item.href.size());
        }
        // value
        if (item.has_value && !value_view.empty()) {
            const bool excluded = role == "checkbox" || role == "radio" ||
                                  role == "button" || role == "submit";
            if (!excluded) {
                begin_attr();
                out.append("value=\"");
                bs_append_clipped_value(out, value_view);
                out.push_back('"');
            }
        }
        // expanded
        if (item.expanded != 0) {
            begin_attr();
            if (item.expanded == 1) {
                out.append("expanded=true");
            } else {
                out.append("expanded=false");
            }
        }
        if (item.selected) {
            begin_attr();
            out.append("selected");
        }
        if (item.required) {
            begin_attr();
            out.append("required");
        }
        if (item.readonly) {
            begin_attr();
            out.append("readonly");
        }
        if (item.disabled) {
            begin_attr();
            out.append("disabled");
        }
        if (has_attr) {
            out.push_back(']');
        }
    }

    if (in.has_console) {
        out.push_back('\n');
        out.append("[console: ");
        bs_append_i64(out, in.console_count);
        out.append(" recent message(s)]");
    }
    if (in.has_network_failures) {
        out.push_back('\n');
        out.append("[network_failures: ");
        bs_append_i64(out, in.network_failures_count);
        out.append(" recent failure(s)]");
    }
}

} // namespace tools
} // namespace runtime
} // namespace kimix
