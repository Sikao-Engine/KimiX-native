// Test for src/runtime/tools/browser_snapshot.h (Block C).
// Covers:
// - header arithmetic (empty elements, omitted note)
// - app fixture shape (checkbox / link / textbox / expanded / disabled)
// - role normalization table (a/a -> link, textarea/input types -> textbox,
//   select -> combobox, else role)
// - label newline replace / Python whitespace strip / >120 code-point clipping
//   (ASCII and CJK)
// - value clipping >80 code points and excluded roles
// - checked True/False + role rules; expanded absent/true/false;
//   selected/required/readonly/disabled; attribute ordering
// - console / network_failures footer lines
// - lone surrogate (WTF-8) label code-point handling

#include "ut/ut.hpp"

#include <runtime/tools/browser_snapshot.h>

#include <cstdint>
#include <string>

using namespace boost::ut;
using namespace boost::ut::literals;
using namespace kimix::runtime::tools;

namespace tests_unit_native_test_browser_snapshot {

kimix::string utf8_of(uint32_t cp) {
    kimix::string out;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    return out;
}

kimix::string render(const kimix::vector<CompactElementInput>& elements,
                     int64_t element_total, const char* url = "u",
                     const char* title = "T", int64_t tab = 1,
                     int64_t tab_count = 2, const char* snapshot_id = "s",
                     bool has_console = false, int64_t console_count = 0,
                     bool has_network = false, int64_t network_count = 0) {
    CompactSnapshotInput in;
    in.elements = kimix::span<const CompactElementInput>(
        elements.data(), elements.size());
    in.url = url;
    in.title = title;
    in.tab = tab;
    in.tab_count = tab_count;
    in.element_total = element_total;
    in.snapshot_id = snapshot_id;
    in.has_console = has_console;
    in.console_count = console_count;
    in.has_network_failures = has_network;
    in.network_failures_count = network_count;
    kimix::string out;
    render_compact_snapshot(in, out);
    return out;
}

CompactElementInput elem() {
    CompactElementInput e;
    e.role = "element";
    return e;
}

} // namespace tests_unit_native_test_browser_snapshot
using namespace tests_unit_native_test_browser_snapshot;

int main(int argc, char* argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(
        argc, const_cast<const char**>(argv));

    "header_and_empty"_test = [] {
        const kimix::vector<CompactElementInput> empty;
        const kimix::string out = render(
            empty, 10, "https://example.com", "Page", 1, 2, "snap1");
        expect(kimix::string_view(out) ==
               "[tab 1/2] Page \xE2\x80\x94 https://example.com "
               "(showing 0/10, 10 omitted; snapshot_id=snap1)");
        // element_total < shown -> omitted clamped to 0.
        const kimix::vector<CompactElementInput> one{elem()};
        const kimix::string out2 = render(one, 0, "u", "t", 3, 4, "sid");
        expect(kimix::string_view(out2) ==
               "[tab 3/4] t \xE2\x80\x94 u (showing 1/0; snapshot_id=sid)\n"
               "e0 element");
    };

    "app_fixture"_test = [] {
        kimix::vector<CompactElementInput> els;
        {
            CompactElementInput e;
            e.index = 1;
            e.tag = "input";
            e.role = "checkbox";
            e.label = "Select user37";
            e.checked = 1;
            els.push_back(std::move(e));
        }
        {
            CompactElementInput e;
            e.index = 2;
            e.tag = "a";
            e.role = "link";
            e.label = "user37";
            e.has_href = true;
            e.href = "/users/37";
            els.push_back(std::move(e));
        }
        {
            CompactElementInput e;
            e.index = 3;
            e.tag = "input";
            e.role = "email";
            e.label = "Email";
            e.has_value = true;
            e.value = "a@b.com";
            e.required = true;
            els.push_back(std::move(e));
        }
        {
            CompactElementInput e;
            e.index = 4;
            e.tag = "button";
            e.role = "button";
            e.label = "More options";
            e.expanded = 2;
            els.push_back(std::move(e));
        }
        {
            CompactElementInput e;
            e.index = 5;
            e.tag = "button";
            e.role = "button";
            e.label = "Submit";
            e.disabled = true;
            els.push_back(std::move(e));
        }
        const kimix::string out =
            render(els, 138, "https://example.com/users", "Users", 1, 2,
                   "snap123");
        expect(kimix::string_view(out) ==
               "[tab 1/2] Users \xE2\x80\x94 https://example.com/users "
               "(showing 5/138, 133 omitted; snapshot_id=snap123)\n"
               "e1 checkbox \"Select user37\" [checked]\n"
               "e2 link \"user37\" [href=/users/37]\n"
               "e3 textbox \"Email\" [value=\"a@b.com\", required]\n"
               "e4 button \"More options\" [expanded=false]\n"
               "e5 button \"Submit\" [disabled]");
    };

    "role_normalization"_test = [] {
        struct Case {
            const char* tag;
            const char* role;
            const char* expected;
        };
        const Case cases[] = {
            {"a", "a", "link"},
            {"a", "link", "link"},
            {"textarea", "text", "textbox"},
            {"textarea", "anything", "textbox"},
            {"input", "text", "textbox"},
            {"input", "email", "textbox"},
            {"input", "search", "textbox"},
            {"input", "url", "textbox"},
            {"input", "tel", "textbox"},
            {"input", "password", "textbox"},
            {"input", "number", "textbox"},
            {"input", "checkbox", "checkbox"},
            {"input", "button", "button"},
            {"select", "dropdown", "combobox"},
            {"div", "button", "button"},
            {"span", "element", "element"},
        };
        kimix::vector<CompactElementInput> els;
        int64_t idx = 0;
        for (const Case& c : cases) {
            ++idx;
            CompactElementInput e;
            e.index = idx;
            e.tag = c.tag;
            e.role = c.role;
            els.push_back(std::move(e));
        }
        const kimix::string out = render(els, idx, "u", "t", 1, 1, "s");
        kimix::string expected =
            "[tab 1/1] t \xE2\x80\x94 u (showing 16/16; snapshot_id=s)";
        idx = 0;
        for (const Case& c : cases) {
            ++idx;
            expected += "\ne";
            expected += std::to_string(idx);
            expected += " ";
            expected += c.expected;
        }
        expect(kimix::string_view(out) == kimix::string_view(expected));
    };

    "label_handling"_test = [] {
        {
            CompactElementInput e = elem();
            e.label = " a\nb ";
            expect(kimix::string_view(render({e}, 1)) ==
                   "[tab 1/2] T \xE2\x80\x94 u (showing 1/1; snapshot_id=s)\n"
                   "e0 element \"a b\"");
        }
        {
            // Python whitespace (U+3000, NBSP) stripped; U+200B is NOT space.
            CompactElementInput e = elem();
            e.label = utf8_of(0x3000) + "x" + utf8_of(0x00A0);
            expect(kimix::string_view(render({e}, 1)) ==
                   "[tab 1/2] T \xE2\x80\x94 u (showing 1/1; snapshot_id=s)\n"
                   "e0 element \"x\"");
        }
        {
            CompactElementInput e = elem();
            e.label = "a" + utf8_of(0x200B) + "b"; // zero-width space kept
            const kimix::string out = render({e}, 1);
            expect(out.find("a\xE2\x80\x8B" "b") != kimix::string::npos);
        }
        {
            // Whitespace-only label -> no label part.
            CompactElementInput e = elem();
            e.label = " \t\n\r";
            expect(kimix::string_view(render({e}, 1)) ==
                   "[tab 1/2] T \xE2\x80\x94 u (showing 1/1; snapshot_id=s)\n"
                   "e0 element");
        }
        {
            // 120 chars unchanged, 121 -> 117 + "...".
            CompactElementInput e = elem();
            kimix::string s120;
            for (int i = 0; i < 120; ++i) {
                s120.push_back('x');
            }
            e.label = s120;
            kimix::string out = render({e}, 1);
            kimix::string want =
                "[tab 1/2] T \xE2\x80\x94 u (showing 1/1; snapshot_id=s)\n"
                "e0 element \"";
            want += s120;
            want += "\"";
            expect(kimix::string_view(out) == kimix::string_view(want));

            e.label = s120 + "y";
            out = render({e}, 1);
            kimix::string clipped;
            for (int i = 0; i < 117; ++i) {
                clipped.push_back('x');
            }
            want = "[tab 1/2] T \xE2\x80\x94 u (showing 1/1; snapshot_id=s)\n"
                   "e0 element \"";
            want += clipped;
            want += "...\"";
            expect(kimix::string_view(out) == kimix::string_view(want));
        }
        {
            // CJK clipping counts CODE POINTS, not bytes.
            CompactElementInput e = elem();
            kimix::string cjk;
            for (int i = 0; i < 121; ++i) {
                cjk += utf8_of(0x4E2D);
            }
            e.label = cjk;
            const kimix::string out = render({e}, 1);
            kimix::string want =
                "[tab 1/2] T \xE2\x80\x94 u (showing 1/1; snapshot_id=s)\n"
                "e0 element \"";
            for (int i = 0; i < 117; ++i) {
                want += utf8_of(0x4E2D);
            }
            want += "...\"";
            expect(kimix::string_view(out) == kimix::string_view(want));
        }
        {
            // Lone surrogate (WTF-8 ED A0 80) is one code point, not space.
            CompactElementInput e = elem();
            e.label = kimix::string("\xED\xA0\x80", 3) + "z";
            const kimix::string out = render({e}, 1);
            expect(out.find("e0 element \"\xED\xA0\x80z\"") !=
                   kimix::string::npos);
        }
    };

    "value_attrs_and_flags"_test = [] {
        {
            CompactElementInput e = elem();
            e.role = "textbox";
            e.has_value = true;
            kimix::string s80;
            for (int i = 0; i < 80; ++i) {
                s80.push_back('v');
            }
            e.value = s80;
            kimix::string out = render({e}, 1);
            expect(out.find("value=\"" + std::string(s80.data(), 80) + "\"") !=
                   kimix::string::npos);
            e.value = s80 + "w";
            kimix::string clipped;
            for (int i = 0; i < 77; ++i) {
                clipped.push_back('v');
            }
            out = render({e}, 1);
            kimix::string want = "value=\"";
            want += clipped;
            want += "...\"";
            expect(out.find(want) != kimix::string::npos);
        }
        for (const char* role :
             {"checkbox", "radio", "button", "submit"}) {
            CompactElementInput e = elem();
            e.role = role;
            e.has_value = true;
            e.value = "v";
            const kimix::string out = render({e}, 1);
            expect(out.find("value=") == kimix::string::npos) << role;
        }
        {
            // Quotes / newlines in values are not escaped or replaced.
            CompactElementInput e = elem();
            e.role = "textbox";
            e.has_value = true;
            e.value = "a\"b\nc";
            const kimix::string out = render({e}, 1);
            expect(out.find("value=\"a\"b\nc\"") != kimix::string::npos);
        }
        {
            CompactElementInput e = elem();
            e.role = "checkbox";
            e.checked = 2; // False
            expect(render({e}, 1).find("[unchecked]") != kimix::string::npos);
            e.role = "radio";
            expect(render({e}, 1).find("[unchecked]") != kimix::string::npos);
            e.role = "switch";
            expect(render({e}, 1).find("[unchecked]") != kimix::string::npos);
            e.role = "button";
            expect(render({e}, 1).find("unchecked") == kimix::string::npos);
        }
        {
            CompactElementInput e = elem();
            expect(render({e}, 1).find("expanded") == kimix::string::npos);
            e.expanded = 1;
            expect(render({e}, 1).find("expanded=true") !=
                   kimix::string::npos);
            e.expanded = 2;
            expect(render({e}, 1).find("expanded=false") !=
                   kimix::string::npos);
        }
        {
            // Attribute order: checked, href, value, expanded, selected,
            // required, readonly, disabled.
            CompactElementInput e = elem();
            e.role = "checkbox";
            e.checked = 1;
            e.has_href = true;
            e.href = "/h";
            e.has_value = true;
            e.value = "v";
            e.expanded = 1;
            e.selected = true;
            e.required = true;
            e.readonly = true;
            e.disabled = true;
            const kimix::string out = render({e}, 1);
            // checkbox excludes value.
            expect(out.find(
                       "e0 checkbox [checked, href=/h, expanded=true, "
                       "selected, required, readonly, disabled]") !=
                   kimix::string::npos);
        }
    };

    "footers"_test = [] {
        const kimix::vector<CompactElementInput> empty;
        expect(kimix::string_view(render(empty, 0, "u", "t", 1, 1, "s",
                                         true, 3, true, 2)) ==
               "[tab 1/1] t \xE2\x80\x94 u (showing 0/0; snapshot_id=s)\n"
               "[console: 3 recent message(s)]\n"
               "[network_failures: 2 recent failure(s)]");
        expect(kimix::string_view(render(empty, 0, "u", "t", 1, 1, "s",
                                         false, 5, false, 9)) ==
               "[tab 1/1] t \xE2\x80\x94 u (showing 0/0; snapshot_id=s)");
    };
}
