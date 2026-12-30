/*
 * ptc_signature.cpp -- JSON Schema subset -> TypeScript declaration
 * (see ptc_signature.h).
 *
 * Schemas are parsed with the vendored yyjson through the kimix::allocate /
 * kimix::deallocate gateway (kimix::llm::kYYJsonAlcMi).  Rendering is a pure
 * text walk over the parsed document; no QuickJS symbol is used.
 */
#include <ptc/ptc_signature.h>

#include <cmath>
#include <cstdint>
#include <utility>

#include <yyjson.h>

#include <llm/yyjson_alc.h>

#include <core/stl/format.h>

#include <qjs/qjs_protocol.h> /* qjs::is_valid_tool_name */
#include <qjs/qjs_value.h>    /* qjs::detail::is_valid_utf8 */

namespace kimix::ptc {

namespace src_ptc_ptc_signature {

using kimix::string_view;

/* ---- small string helpers ---------------------------------------------- */

int ptc_sig_sv_compare(string_view a, string_view b) noexcept {
    const size_t n = (a.size() < b.size()) ? a.size() : b.size();
    for (size_t i = 0; i < n; ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca != cb) {
            return (ca < cb) ? -1 : 1;
        }
    }
    if (a.size() == b.size()) {
        return 0;
    }
    return (a.size() < b.size()) ? -1 : 1;
}

string_view ptc_sig_sv_of(const kimix::string &s) noexcept {
    return string_view(s.data(), s.size());
}

string_view ptc_sig_sv_of_val(yyjson_val *v) noexcept {
    return string_view(yyjson_get_str(v), yyjson_get_len(v));
}

void append_spaces(kimix::string &out, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        out.push_back(' ');
    }
}

/* ---- TypeScript literal helpers ---------------------------------------- */

bool ts_is_ident_start(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '$';
}

bool ts_is_ident_part(char c) noexcept {
    return ts_is_ident_start(c) || (c >= '0' && c <= '9');
}

bool ts_is_reserved_keyword(string_view name) noexcept {
    static const char *const kKeywords[] = {
        "break",     "case",      "catch",    "class",    "const",
        "continue",  "debugger",  "default",  "delete",   "do",
        "else",      "enum",      "export",   "extends",  "false",
        "finally",   "for",       "function", "if",       "import",
        "in",        "instanceof", "new",     "null",     "return",
        "super",     "switch",    "this",     "throw",    "true",
        "try",       "typeof",    "var",      "void",     "while",
        "with",      "yield",     "let",      "static",   "implements",
        "interface", "package",   "private",  "protected", "public",
    };
    for (const char *word : kKeywords) {
        if (name == string_view(word)) {
            return true;
        }
    }
    return false;
}

/* A property key can be written bare when it is a plain identifier that is
 * not a reserved word; everything else is emitted as a quoted string literal
 * (always valid inside a TypeScript type literal). */
bool ts_is_simple_property_name(string_view key) noexcept {
    if (key.empty() || !ts_is_ident_start(key[0])) {
        return false;
    }
    for (size_t i = 1; i < key.size(); ++i) {
        if (!ts_is_ident_part(key[i])) {
            return false;
        }
    }
    return !ts_is_reserved_keyword(key);
}

char hex_digit(unsigned v) noexcept {
    return static_cast<char>((v < 10) ? ('0' + v) : ('A' + (v - 10)));
}

/* Double-quoted TypeScript string literal with JSON-compatible escaping. */
void append_ts_string_literal(string_view value, kimix::string &out) {
    out.push_back('"');
    for (size_t i = 0; i < value.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(value[i]);
        switch (c) {
        case '"': out += "\\\""; continue;
        case '\\': out += "\\\\"; continue;
        case '\b': out += "\\b"; continue;
        case '\f': out += "\\f"; continue;
        case '\n': out += "\\n"; continue;
        case '\r': out += "\\r"; continue;
        case '\t': out += "\\t"; continue;
        default: break;
        }
        if (c < 0x20 || c == 0x7F) {
            out += "\\u00";
            out.push_back(hex_digit((c >> 4) & 0xF));
            out.push_back(hex_digit(c & 0xF));
            continue;
        }
        /* U+2028 / U+2029 are line terminators in JS source text. */
        if (c == 0xE2 && i + 2 < value.size() &&
            static_cast<unsigned char>(value[i + 1]) == 0x80) {
            const unsigned char c2 = static_cast<unsigned char>(value[i + 2]);
            if (c2 == 0xA8) {
                out += "\\u2028";
                i += 2;
                continue;
            }
            if (c2 == 0xA9) {
                out += "\\u2029";
                i += 2;
                continue;
            }
        }
        out.push_back(static_cast<char>(c));
    }
    out.push_back('"');
}

void append_property_key(string_view key, kimix::string &out) {
    if (ts_is_simple_property_name(key)) {
        out.append(key.data(), key.size());
        return;
    }
    append_ts_string_literal(key, out);
}

/* Single-line JSDoc block.  The comment text is sanitized so it can never
 * contain a newline or the `*` `/` sequence that would close the comment
 * early. */
void append_jsdoc(string_view description, kimix::string &out) {
    kimix::string clean;
    clean.reserve(description.size());
    for (size_t i = 0; i < description.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(description[i]);
        if (c == '*' && i + 1 < description.size() && description[i + 1] == '/') {
            clean += "* /";
            ++i;
            continue;
        }
        if (c == '\r' || c == '\n' || c == '\t' || c < 0x20 || c == 0x7F) {
            if (clean.empty() || clean.back() != ' ') {
                clean.push_back(' ');
            }
            continue;
        }
        clean.push_back(static_cast<char>(c));
    }
    size_t begin = 0;
    size_t end = clean.size();
    while (begin < end && clean[begin] == ' ') {
        ++begin;
    }
    while (end > begin && clean[end - 1] == ' ') {
        --end;
    }
    if (end <= begin) {
        return;
    }
    const size_t len = end - begin;
    const size_t cap = 2048;
    const size_t emit_len = (len > cap) ? cap : len;
    out += "/** ";
    out.append(clean.data() + begin, emit_len);
    out += " */ ";
}

/* ---- schema parsing ----------------------------------------------------- */

bool parse_schema_text(string_view text, yyjson_doc *&out_doc, kimix::string &out_error) {
    out_doc = nullptr;
    if (!qjs::detail::is_valid_utf8(text)) {
        out_error.assign("schema is not valid UTF-8");
        return false;
    }
    kimix::string buffer(text.data() != nullptr ? text.data() : "", text.size());
    yyjson_read_err rerr;
    yyjson_doc *doc = yyjson_read_opts(buffer.data(), buffer.size(), YYJSON_READ_NOFLAG,
                                       &kimix::llm::kYYJsonAlcMi, &rerr);
    if (doc == nullptr) {
        out_error.assign("schema is not valid JSON");
        return false;
    }
    out_doc = doc;
    return true;
}

/* ---- schema -> TypeScript renderer ------------------------------------- */

struct schema_renderer {
    const SignatureOptions &opts;
    kimix::string error;

    /* Degrade an unmappable (sub)schema.  In strict mode the first reason is
     * recorded and the call fails; otherwise `fallback` is emitted. */
    bool degrade(kimix::string &out, string_view fallback, const char *reason) {
        if (opts.strict_schemas) {
            if (error.empty()) {
                error.assign(reason);
            }
            return false;
        }
        out.append(fallback.data(), fallback.size());
        return true;
    }

    bool render_literal_value(yyjson_val *v, kimix::string &out) {
        if (v == nullptr) {
            return false;
        }
        if (yyjson_is_null(v)) {
            out += "null";
            return true;
        }
        if (yyjson_is_bool(v)) {
            out += yyjson_get_bool(v) ? "true" : "false";
            return true;
        }
        if (yyjson_is_uint(v)) {
            out += kimix::format("{}", yyjson_get_uint(v));
            return true;
        }
        if (yyjson_is_sint(v)) {
            out += kimix::format("{}", yyjson_get_sint(v));
            return true;
        }
        if (yyjson_is_real(v)) {
            const double d = yyjson_get_real(v);
            if (!std::isfinite(d)) {
                return false;
            }
            out += kimix::format("{}", d);
            return true;
        }
        if (yyjson_is_str(v)) {
            const string_view s = ptc_sig_sv_of_val(v);
            if (!qjs::detail::is_valid_utf8(s)) {
                return false;
            }
            append_ts_string_literal(s, out);
            return true;
        }
        return false; /* array / object literals are not mapped */
    }

    bool render_enum(yyjson_val *enumeration, kimix::string &out) {
        if (enumeration == nullptr || !yyjson_is_arr(enumeration)) {
            return false;
        }
        const size_t count = yyjson_arr_size(enumeration);
        if (count == 0 || count > 64) {
            return false;
        }
        kimix::vector<kimix::string> members;
        yyjson_arr_iter iter;
        yyjson_arr_iter_init(enumeration, &iter);
        yyjson_val *item = nullptr;
        while ((item = yyjson_arr_iter_next(&iter)) != nullptr) {
            kimix::string lit;
            if (!render_literal_value(item, lit)) {
                return false;
            }
            bool seen = false;
            for (const kimix::string &existing : members) {
                if (existing == lit) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                members.push_back(std::move(lit));
            }
        }
        if (members.empty()) {
            return false;
        }
        for (size_t i = 0; i < members.size(); ++i) {
            if (i > 0) {
                out += " | ";
            }
            out.append(members[i].data(), members[i].size());
        }
        return true;
    }

    bool render(yyjson_val *schema, uint32_t depth, kimix::string &out);

    bool render_type_name(string_view type, yyjson_val *schema, uint32_t depth,
                          kimix::string &out) {
        if (type == "string") {
            out += "string";
            return true;
        }
        if (type == "number" || type == "integer") {
            out += "number";
            return true;
        }
        if (type == "boolean") {
            out += "boolean";
            return true;
        }
        if (type == "null") {
            out += "null";
            return true;
        }
        if (type == "array") {
            return render_array(schema, depth, out);
        }
        if (type == "object") {
            return render_object(schema, depth, out);
        }
        return false;
    }

    bool render_array(yyjson_val *schema, uint32_t depth, kimix::string &out) {
        yyjson_val *items = yyjson_obj_get(schema, "items");
        if (items == nullptr) {
            if (yyjson_obj_get(schema, "prefixItems") != nullptr) {
                return degrade(out, "JsonValue[]", "tuple prefixItems are not supported");
            }
            out += "JsonValue[]";
            return true;
        }
        if (yyjson_is_arr(items)) {
            return degrade(out, "JsonValue[]", "tuple items are not supported");
        }
        kimix::string child;
        if (!render(items, depth + 1, child)) {
            return false;
        }
        if (child == "JsonValue") {
            out += "JsonValue[]";
            return true;
        }
        out += "Array<";
        out.append(child.data(), child.size());
        out.push_back('>');
        return true;
    }

    bool render_object(yyjson_val *schema, uint32_t depth, kimix::string &out) {
        yyjson_val *props = yyjson_obj_get(schema, "properties");
        if (props != nullptr && !yyjson_is_obj(props)) {
            return degrade(out, "Record<string, JsonValue>",
                           "object 'properties' must be an object");
        }
        kimix::vector<string_view> required;
        if (yyjson_val *req = yyjson_obj_get(schema, "required")) {
            if (yyjson_is_arr(req)) {
                yyjson_arr_iter iter;
                yyjson_arr_iter_init(req, &iter);
                yyjson_val *item = nullptr;
                while ((item = yyjson_arr_iter_next(&iter)) != nullptr) {
                    if (yyjson_is_str(item)) {
                        required.push_back(ptc_sig_sv_of_val(item));
                    }
                }
            }
        }
        bool closed = false;
        if (yyjson_val *ap = yyjson_obj_get(schema, "additionalProperties")) {
            if (yyjson_is_bool(ap) && !yyjson_get_bool(ap)) {
                closed = true;
            }
        }
        const size_t prop_count = (props != nullptr) ? yyjson_obj_size(props) : 0;
        if (prop_count == 0 && required.empty()) {
            out += closed ? "Record<string, never>" : "Record<string, JsonValue>";
            return true;
        }

        kimix::string body;
        body += "{ ";
        if (props != nullptr && prop_count > 0) {
            yyjson_obj_iter iter;
            yyjson_obj_iter_init(props, &iter);
            yyjson_val *key = nullptr;
            while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
                const string_view key_name = ptc_sig_sv_of_val(key);
                yyjson_val *child_schema = yyjson_obj_iter_get_val(key);
                kimix::string child;
                if (!render(child_schema, depth + 1, child)) {
                    return false;
                }
                if (opts.include_descriptions && child_schema != nullptr &&
                    yyjson_is_obj(child_schema)) {
                    if (yyjson_val *desc = yyjson_obj_get(child_schema, "description")) {
                        if (yyjson_is_str(desc)) {
                            append_jsdoc(ptc_sig_sv_of_val(desc), body);
                        }
                    }
                }
                append_property_key(key_name, body);
                bool is_required = false;
                for (string_view name : required) {
                    if (name == key_name) {
                        is_required = true;
                        break;
                    }
                }
                if (!is_required) {
                    body.push_back('?');
                }
                body += ": ";
                body.append(child.data(), child.size());
                body += "; ";
            }
        }
        /* `required` names without a declared property still need to exist in
         * the type (a required open object can carry them). */
        for (string_view name : required) {
            bool declared = false;
            if (props != nullptr) {
                yyjson_val *hit = yyjson_obj_getn(props, name.data(), name.size());
                declared = (hit != nullptr);
            }
            if (declared) {
                continue;
            }
            append_property_key(name, body);
            body += ": JsonValue; ";
        }
        if (closed) {
            body += "/* additionalProperties: false */ ";
        } else {
            body += "[key: string]: JsonValue; ";
        }
        body.push_back('}');
        out.append(body.data(), body.size());
        return true;
    }

    bool render_union_list(yyjson_val *list, uint32_t depth, kimix::string &out) {
        if (list == nullptr || !yyjson_is_arr(list) || yyjson_arr_size(list) == 0) {
            return degrade(out, "JsonValue", "anyOf/oneOf must be a non-empty array");
        }
        kimix::vector<kimix::string> members;
        bool json_value_member = false;
        yyjson_arr_iter iter;
        yyjson_arr_iter_init(list, &iter);
        yyjson_val *item = nullptr;
        while ((item = yyjson_arr_iter_next(&iter)) != nullptr) {
            kimix::string member;
            if (!render(item, depth + 1, member)) {
                return false;
            }
            if (member == "JsonValue") {
                json_value_member = true;
                continue;
            }
            bool seen = false;
            for (const kimix::string &existing : members) {
                if (existing == member) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                members.push_back(std::move(member));
            }
        }
        if (json_value_member || members.empty()) {
            out += "JsonValue";
            return true;
        }
        for (size_t i = 0; i < members.size(); ++i) {
            if (i > 0) {
                out += " | ";
            }
            out.append(members[i].data(), members[i].size());
        }
        return true;
    }

    bool render_all_of(yyjson_val *list, uint32_t depth, kimix::string &out) {
        if (list == nullptr || !yyjson_is_arr(list) || yyjson_arr_size(list) == 0) {
            return degrade(out, "JsonValue", "allOf must be a non-empty array");
        }
        kimix::vector<kimix::string> members;
        yyjson_arr_iter iter;
        yyjson_arr_iter_init(list, &iter);
        yyjson_val *item = nullptr;
        while ((item = yyjson_arr_iter_next(&iter)) != nullptr) {
            kimix::string member;
            if (!render(item, depth + 1, member)) {
                return false;
            }
            members.push_back(std::move(member));
        }
        for (size_t i = 0; i < members.size(); ++i) {
            if (i > 0) {
                out += " & ";
            }
            const kimix::string &m = members[i];
            const bool needs_parens =
                m.find(" | ") != kimix::string::npos || m.find(" & ") != kimix::string::npos;
            if (needs_parens) {
                out.push_back('(');
                out.append(m.data(), m.size());
                out.push_back(')');
            } else {
                out.append(m.data(), m.size());
            }
        }
        return true;
    }

    bool render_type(yyjson_val *type_val, yyjson_val *schema, uint32_t depth,
                     kimix::string &out) {
        if (yyjson_is_str(type_val)) {
            kimix::string member;
            if (!render_type_name(ptc_sig_sv_of_val(type_val), schema, depth, member)) {
                return degrade(out, "JsonValue", "unsupported schema type");
            }
            out.append(member.data(), member.size());
            return true;
        }
        if (yyjson_is_arr(type_val)) {
            if (yyjson_arr_size(type_val) == 0) {
                return degrade(out, "JsonValue", "'type' array is empty");
            }
            kimix::vector<kimix::string> members;
            bool json_value_member = false;
            yyjson_arr_iter iter;
            yyjson_arr_iter_init(type_val, &iter);
            yyjson_val *item = nullptr;
            while ((item = yyjson_arr_iter_next(&iter)) != nullptr) {
                if (!yyjson_is_str(item)) {
                    return degrade(out, "JsonValue", "'type' array must contain strings");
                }
                kimix::string member;
                if (!render_type_name(ptc_sig_sv_of_val(item), schema, depth, member)) {
                    return degrade(out, "JsonValue", "unsupported type in 'type' array");
                }
                if (member == "JsonValue") {
                    json_value_member = true;
                    continue;
                }
                bool seen = false;
                for (const kimix::string &existing : members) {
                    if (existing == member) {
                        seen = true;
                        break;
                    }
                }
                if (!seen) {
                    members.push_back(std::move(member));
                }
            }
            if (json_value_member || members.empty()) {
                out += "JsonValue";
                return true;
            }
            for (size_t i = 0; i < members.size(); ++i) {
                if (i > 0) {
                    out += " | ";
                }
                out.append(members[i].data(), members[i].size());
            }
            return true;
        }
        return degrade(out, "JsonValue", "'type' must be a string or array of strings");
    }
};

bool schema_renderer::render(yyjson_val *schema, uint32_t depth, kimix::string &out) {
    if (depth > opts.max_depth) {
        return degrade(out, "JsonValue", "schema nesting exceeds max_depth");
    }
    if (schema == nullptr) {
        return degrade(out, "JsonValue", "missing schema");
    }
    if (yyjson_is_bool(schema)) {
        out += yyjson_get_bool(schema) ? "JsonValue" : "never";
        return true;
    }
    if (!yyjson_is_obj(schema)) {
        return degrade(out, "JsonValue", "schema must be an object or boolean");
    }
    if (yyjson_obj_get(schema, "$ref") != nullptr) {
        return degrade(out, "JsonValue", "unsupported $ref schema");
    }
    if (yyjson_val *c = yyjson_obj_get(schema, "const")) {
        kimix::string lit;
        if (render_literal_value(c, lit)) {
            out.append(lit.data(), lit.size());
            return true;
        }
        return degrade(out, "JsonValue", "unsupported const value");
    }
    if (yyjson_val *e = yyjson_obj_get(schema, "enum")) {
        kimix::string uni;
        if (render_enum(e, uni)) {
            out.append(uni.data(), uni.size());
            return true;
        }
        return degrade(out, "JsonValue", "unsupported enum");
    }
    if (yyjson_val *u = yyjson_obj_get(schema, "anyOf")) {
        return render_union_list(u, depth, out);
    }
    if (yyjson_val *u = yyjson_obj_get(schema, "oneOf")) {
        return render_union_list(u, depth, out);
    }
    if (yyjson_val *a = yyjson_obj_get(schema, "allOf")) {
        return render_all_of(a, depth, out);
    }
    if (yyjson_val *t = yyjson_obj_get(schema, "type")) {
        return render_type(t, schema, depth, out);
    }
    if (yyjson_obj_get(schema, "properties") != nullptr ||
        yyjson_obj_get(schema, "required") != nullptr ||
        yyjson_obj_get(schema, "additionalProperties") != nullptr ||
        yyjson_obj_get(schema, "patternProperties") != nullptr) {
        return render_object(schema, depth, out);
    }
    if (yyjson_obj_get(schema, "items") != nullptr ||
        yyjson_obj_get(schema, "prefixItems") != nullptr) {
        return render_array(schema, depth, out);
    }
    return degrade(out, "JsonValue", "schema has no recognized type");
}

/* Render one tool's parameter or result type.  Parse errors degrade to
 * `fallback` (or fail in strict mode). */
bool render_tool_type(string_view schema_text, string_view fallback,
                      const SignatureOptions &opts, kimix::string &out,
                      kimix::string &out_error) {
    schema_renderer renderer{opts, {}};
    yyjson_doc *doc = nullptr;
    kimix::string parse_error;
    if (!parse_schema_text(schema_text, doc, parse_error)) {
        if (opts.strict_schemas) {
            out_error.assign(parse_error);
            return false;
        }
        out.append(fallback.data(), fallback.size());
        return true;
    }
    const bool ok = renderer.render(yyjson_doc_get_root(doc), 0, out);
    yyjson_doc_free(doc);
    if (!ok) {
        out.clear();
        out_error = renderer.error.empty() ? kimix::string("unsupported schema") : renderer.error;
        return false;
    }
    if (out.empty()) {
        out.append(fallback.data(), fallback.size());
    }
    return true;
}

/* ---- declaration tree --------------------------------------------------- */

struct decl_node {
    kimix::string segment;
    size_t tool_index = static_cast<size_t>(-1);
    kimix::vector<decl_node> children;
};

bool insert_tool_node(decl_node &root, string_view name, size_t tool_index,
                      kimix::string &out_error) {
    size_t start = 0;
    decl_node *node = &root;
    for (size_t i = 0; i <= name.size(); ++i) {
        if (i != name.size() && name[i] != '.') {
            continue;
        }
        const string_view segment(name.data() + start, i - start);
        size_t pos = 0;
        while (pos < node->children.size() &&
               ptc_sig_sv_compare(ptc_sig_sv_of(node->children[pos].segment), segment) < 0) {
            ++pos;
        }
        if (pos < node->children.size() &&
            ptc_sig_sv_compare(ptc_sig_sv_of(node->children[pos].segment), segment) == 0) {
            node = &node->children[pos];
        } else {
            if (node->tool_index != static_cast<size_t>(-1)) {
                out_error.assign("duplicate or colliding tool name");
                return false;
            }
            decl_node child;
            child.segment.assign(segment.data(), segment.size());
            node->children.insert(node->children.begin() + pos, std::move(child));
            node = &node->children[pos];
        }
        if (node->tool_index != static_cast<size_t>(-1)) {
            out_error.assign("duplicate or colliding tool name");
            return false;
        }
        start = i + 1;
    }
    if (!node->children.empty()) {
        out_error.assign("duplicate or colliding tool name");
        return false;
    }
    if (node->tool_index != static_cast<size_t>(-1)) {
        out_error.assign("duplicate or colliding tool name");
        return false;
    }
    node->tool_index = tool_index;
    return true;
}

void render_decl_node(const decl_node &node, size_t indent_level,
                      const kimix::vector<qjs::ToolSpec> &tools,
                      const kimix::vector<kimix::string> &params_types,
                      const kimix::vector<kimix::string> &result_types,
                      const SignatureOptions &opts, kimix::string &out) {
    const size_t indent = indent_level * 2;
    for (const decl_node &child : node.children) {
        append_spaces(out, indent);
        if (child.tool_index < tools.size()) {
            const qjs::ToolSpec &spec = tools[child.tool_index];
            if (opts.include_descriptions && !spec.description.empty()) {
                append_jsdoc(ptc_sig_sv_of(spec.description), out);
            }
            out += "readonly ";
            append_property_key(ptc_sig_sv_of(child.segment), out);
            out += ": (args: ";
            out.append(params_types[child.tool_index].data(),
                       params_types[child.tool_index].size());
            out += ") => Promise<";
            out.append(result_types[child.tool_index].data(),
                       result_types[child.tool_index].size());
            out += ">;\n";
        } else {
            out += "readonly ";
            append_property_key(ptc_sig_sv_of(child.segment), out);
            out += ": {\n";
            render_decl_node(child, indent_level + 1, tools, params_types, result_types, opts,
                             out);
            append_spaces(out, indent);
            out += "};\n";
        }
    }
}

/* ---- prompt contract ---------------------------------------------------- */

constexpr const char *kPromptContractHead =
    "## Programmatic Tool Calling (PTC)\n"
    "\n"
    "Write a single JavaScript or TypeScript function body that returns one JSON value.\n"
    "\n"
    "Rules:\n"
    "- The source is a function body; finish with a top-level `return` of a JSON value "
    "(object, array, string, number, boolean or null).\n"
    "- TypeScript is statically type-checked before execution; any type error rejects the "
    "run with TYPECHECK diagnostics.\n"
    "- TypeScript must be erasable syntax only: no `enum`, no `namespace`, no decorators, "
    "no constructor parameter properties and no angle-bracket `<T>x` casts.\n"
    "- No `import` and no `export`; the only host capability is the global `tools` object "
    "declared below.\n"
    "- Call tools with `await`; use `Promise.all([...])` to run several tool calls "
    "concurrently.\n"
    "- A failed tool call rejects with a `ToolError` carrying `code` and `message`; catch "
    "it with try/catch when recovery is expected.\n"
    "- There is no `process`, `fetch`, `setTimeout`, `eval` or `Function`.\n"
    "- Return JSON only; encode big integers as decimal strings.\n"
    "- `JsonValue` = `string | number | boolean | null | JsonValue[] | { [key: string]: "
    "JsonValue }`.\n"
    "\n"
    "Tools:\n"
    "```ts\n";

constexpr const char *kPromptContractTail = "```\n";

} // namespace src_ptc_ptc_signature
using namespace src_ptc_ptc_signature;

/* ---- public API --------------------------------------------------------- */

SignatureResult generate_tools_declaration(const kimix::vector<qjs::ToolSpec> &tools,
                                           const SignatureOptions &opts) {
    SignatureResult res;

    kimix::vector<qjs::ToolSpec> sorted;
    sorted.reserve(tools.size());
    for (const qjs::ToolSpec &spec : tools) {
        sorted.push_back(spec);
    }
    /* Deterministic order: sort by full dotted name (byte order). */
    for (size_t i = 0; i < sorted.size(); ++i) {
        for (size_t j = i + 1; j < sorted.size(); ++j) {
            if (ptc_sig_sv_compare(ptc_sig_sv_of(sorted[j].name), ptc_sig_sv_of(sorted[i].name)) < 0) {
                qjs::ToolSpec tmp = std::move(sorted[i]);
                sorted[i] = std::move(sorted[j]);
                sorted[j] = std::move(tmp);
            }
        }
    }

    decl_node root;
    kimix::vector<kimix::string> params_types;
    kimix::vector<kimix::string> result_types;
    params_types.reserve(sorted.size());
    result_types.reserve(sorted.size());

    for (size_t i = 0; i < sorted.size(); ++i) {
        const qjs::ToolSpec &spec = sorted[i];
        const string_view name(spec.name.data(), spec.name.size());
        if (!qjs::is_valid_tool_name(name)) {
            res.error = "invalid tool name '";
            res.error.append(name.data(), name.size() > 64 ? 64 : name.size());
            res.error.push_back('\'');
            return res;
        }
        kimix::string tree_error;
        if (!insert_tool_node(root, name, i, tree_error)) {
            res.error = "tool '";
            res.error.append(name.data(), name.size());
            res.error += "': ";
            res.error += tree_error;
            return res;
        }

        kimix::string params_ts;
        kimix::string result_ts;
        kimix::string type_error;
        const string_view params_schema(spec.params_schema.data(), spec.params_schema.size());
        const string_view result_schema(spec.result_schema.data(), spec.result_schema.size());
        if (params_schema.empty()) {
            params_ts.assign("Record<string, JsonValue>");
        } else if (!render_tool_type(params_schema, "Record<string, JsonValue>", opts, params_ts,
                                     type_error)) {
            res.error = "tool '";
            res.error.append(name.data(), name.size());
            res.error += "': parameters schema: ";
            res.error += type_error;
            return res;
        }
        if (result_schema.empty()) {
            result_ts.assign("JsonValue");
        } else if (!render_tool_type(result_schema, "JsonValue", opts, result_ts, type_error)) {
            res.error = "tool '";
            res.error.append(name.data(), name.size());
            res.error += "': result schema: ";
            res.error += type_error;
            return res;
        }
        params_types.push_back(std::move(params_ts));
        result_types.push_back(std::move(result_ts));
    }

    kimix::string out;
    if (sorted.empty()) {
        out.assign("declare const tools: {};\n");
    } else {
        out.assign("declare const tools: {\n");
        render_decl_node(root, 1, sorted, params_types, result_types, opts, out);
        out += "};\n";
    }
    if (out.size() > opts.max_bytes) {
        res.error.assign("tools declaration exceeds max_bytes");
        return res;
    }
    res.ok = true;
    res.declaration = std::move(out);
    return res;
}

bool generate_tools_declaration(const kimix::vector<qjs::ToolSpec> &tools,
                                kimix::string &out_declaration, kimix::string *err,
                                const SignatureOptions &opts) {
    SignatureResult res = generate_tools_declaration(tools, opts);
    if (err != nullptr) {
        err->clear();
    }
    if (!res.ok) {
        out_declaration.clear();
        if (err != nullptr) {
            *err = res.error;
        }
        return false;
    }
    out_declaration = std::move(res.declaration);
    return true;
}

kimix::string ptc_prompt_contract(kimix::string_view tools_declaration) {
    kimix::string out;
    out.reserve(tools_declaration.size() + 1536);
    out += kPromptContractHead;
    out.append(tools_declaration.data() != nullptr ? tools_declaration.data() : "",
               tools_declaration.size());
    if (!tools_declaration.empty() && tools_declaration.back() != '\n') {
        out.push_back('\n');
    }
    out += kPromptContractTail;
    return out;
}

} // namespace kimix::ptc
