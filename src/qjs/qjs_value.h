/*
 * qjs_value.h -- INTERNAL (QuickJS-free): JSON caps, strict UTF-8 validation,
 * the strict JSON validator/canonicalizer and Value -> canonical JSON.
 *
 * This header is deliberately independent of the interpreter: unit tests and
 * any QuickJS-free consumer may include it without pulling in <quickjs.h>.
 * The JS <-> Value marshalling functions live in qjs_value_js.h (which
 * includes the engine boundary) and are implemented in qjs_value.cpp.
 *
 * Strict JSON reader rules (host -> JSON, enforced by validate_strict_json
 * and canonicalize_json, and reused by the host -> JS builder):
 *   - comments, NaN/Infinity, trailing commas, single quotes and trailing
 *     garbage are rejected (yyjson YYJSON_READ_NOFLAG);
 *   - duplicate object keys are rejected at every level;
 *   - the text is bounded by JsonCaps::max_bytes, every string and object key
 *     by JsonCaps::max_string, each container level by JsonCaps::max_depth
 *     (further capped by kQjsJsonDepthLimit) and the total node count (every
 *     JSON value plus every object key) by JsonCaps::max_nodes;
 *   - only valid UTF-8 / valid Unicode scalar values are accepted.
 *
 * Depth convention: the root container is at depth 0; a container is accepted
 * while depth < min(max_depth, kQjsJsonDepthLimit).  max_depth == 0 therefore
 * accepts only scalars at the root.
 */
#pragma once
#ifndef KIMIX_QJS_VALUE_H
#define KIMIX_QJS_VALUE_H

#include <cstddef>
#include <cstdint>

#include <core/stl/string.h>

#include <qjs/qjs_status.h>

namespace kimix::qjs::detail {

struct JsonCaps {
    size_t max_bytes = 256u * 1024u; /* total JSON text bytes */
    size_t max_string = 1024u * 1024u; /* one string or object key */
    uint32_t max_depth = 32; /* container nesting levels */
    uint32_t max_nodes = 100'000; /* every JSON value plus every object key */
};

/* Native-recursion hard cap: no walk may nest deeper than this regardless of
 * max_depth, so a huge caller setting cannot overflow the C stack. */
constexpr uint32_t kQjsJsonDepthLimit = 64;

/* Strict UTF-8 check: rejects overlong sequences, surrogates U+D800..U+DFFF,
 * code points above U+10FFFF and truncated sequences. */
[[nodiscard]] bool is_valid_utf8(kimix::string_view text, size_t *bad_offset = nullptr) noexcept;

/* Validate strict JSON text under `caps`.  On failure returns false and writes
 * a short reason into `detail` (when non-null, cleared first). */
[[nodiscard]] bool validate_strict_json(kimix::string_view text, const JsonCaps &caps,
                                        kimix::string *detail) noexcept;

/* Validate and re-emit canonical JSON: minified, object keys sorted by UTF-8
 * byte order.  Enforces the same caps as validate_strict_json plus the
 * max_bytes cap on the produced text. */
[[nodiscard]] bool canonicalize_json(kimix::string_view text, const JsonCaps &caps, kimix::string &out,
                                     kimix::string *detail) noexcept;

/* Turn a boundary Value (any Kind) into canonical JSON text, useful for hosts
 * that want a uniform JSON representation of a Result::value. */
[[nodiscard]] bool value_to_canonical_json(const Value &value, kimix::string &out,
                                           kimix::string *detail) noexcept;

} // namespace kimix::qjs::detail

#endif /* KIMIX_QJS_VALUE_H */
