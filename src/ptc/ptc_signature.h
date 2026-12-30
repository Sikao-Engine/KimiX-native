/*
 * ptc_signature.h -- JSON Schema subset -> TypeScript `tools` declaration
 * (kimix-llm, P5).
 *
 * WHAT THIS IS
 * ------------
 * `generate_tools_declaration()` turns the per-session list of `qjs::ToolSpec`
 * entries into the single `declare const tools: { ... };` TypeScript text that
 * is used BOTH as the model-facing prompt contract AND as the declaration
 * injected into the TypeScript static-check harness (`TsCheckRequest::
 * tools_declaration`).  There is exactly one generator, so the type checker
 * always sees the same tool types the model was shown.
 *
 * Mapping (JSON Schema subset; unknown/invalid/too-deep subschemas degrade
 * conservatively to `JsonValue` / `Record<string, JsonValue>`, or make the call
 * fail when `strict_schemas` is set):
 *   - "string"                  -> string (enum -> "a" | "b" literal union)
 *   - "number" / "integer"      -> number
 *   - "boolean"                 -> boolean
 *   - "null"                    -> null
 *   - "array" + items           -> Array<T> (missing/complex items -> JsonValue[])
 *   - "object" + properties     -> { key: T; opt?: U; } (required keys have no
 *                                  `?`; open objects append
 *                                  `[key: string]: JsonValue;`; an explicit
 *                                  `additionalProperties: false` closes the
 *                                  type and is noted with a comment)
 *   - anyOf / oneOf             -> A | B
 *   - allOf                     -> A & B
 *   - enum / const              -> literal union / literal
 *   - type: ["string", "null"]  -> string | null
 *
 * Tool names are dotted identifier paths (`weather.get` -> nested readonly
 * namespace objects).  Output is deterministic: tools and namespace children
 * are sorted by name, independent of input order.  Descriptions become
 * single-line JSDoc comments whose text can never close the comment early
 * (`*` + `/` is neutralized) and never contains newlines.
 *
 * `ptc_prompt_contract()` wraps the generated declaration in the concise
 * system-prompt contract of plan section 4.10 (function body, top-level
 * return, mandatory static type check, erasable TypeScript only, no
 * import/export, awaited tool calls, no process/fetch/setTimeout/eval/Function,
 * big integers as decimal strings).
 *
 * No QuickJS type or header is visible here.
 */
#pragma once
#ifndef KIMIX_PTC_PTC_SIGNATURE_H
#define KIMIX_PTC_PTC_SIGNATURE_H

#include <cstddef>
#include <cstdint>

#include <core/stl/string.h>
#include <core/stl/vector.h>

#include <qjs/qjs_sandbox.h> /* qjs::ToolSpec */

namespace kimix::ptc {

struct SignatureOptions {
    /* Reject schemas that cannot be mapped instead of degrading them:
     * invalid JSON, unknown `type`, unsupported `$ref` / tuple items /
     * prefixItems, nesting deeper than `max_depth`, unsupported enum/const
     * values. */
    bool strict_schemas = false;
    /* Schema nesting cap (root = depth 0); deeper subschemas degrade to
     * JsonValue (or fail in strict mode). 16 by default. */
    uint32_t max_depth = 16;
    /* Hard cap on the generated declaration text; exceeding it fails the
     * call even in non-strict mode. */
    size_t max_bytes = 512u * 1024u;
    /* Emit JSDoc comments from tool and property descriptions. */
    bool include_descriptions = true;
};

struct SignatureResult {
    bool ok = false;
    /* `declare const tools: { ... };\n` (or `declare const tools: {};\n` when
     * there are no tools). Empty when !ok. */
    kimix::string declaration;
    /* Short ASCII reason when !ok (mentions the offending tool name). */
    kimix::string error;
};

/* Generate the tools declaration for `tools` (sorted deterministically).
 * Tool names must satisfy qjs::is_valid_tool_name(); duplicate names and
 * prefix collisions ("foo" vs "foo.bar") are rejected. */
[[nodiscard]] SignatureResult generate_tools_declaration(
    const kimix::vector<qjs::ToolSpec> &tools,
    const SignatureOptions &opts = SignatureOptions{});

/* Convenience form: returns true and fills `out_declaration` on success.  On
 * failure returns false, clears `out_declaration` and (when non-null) writes
 * the reason into `err`. */
[[nodiscard]] bool generate_tools_declaration(
    const kimix::vector<qjs::ToolSpec> &tools, kimix::string &out_declaration,
    kimix::string *err = nullptr,
    const SignatureOptions &opts = SignatureOptions{});

/* The concise PTC system-prompt contract of plan section 4.10, embedding
 * `tools_declaration` verbatim (the identical text handed to the static
 * checker). */
[[nodiscard]] kimix::string ptc_prompt_contract(
    kimix::string_view tools_declaration);

} // namespace kimix::ptc

#endif /* KIMIX_PTC_PTC_SIGNATURE_H */
