/*
 * ptc_tool_bridge.h -- adapt built-in tools / the tool registry into PTC JSON
 * tools (kimix-llm, P5).
 *
 * WHAT THIS IS
 * ------------
 * `PtcToolset` is the host side of the PTC tool whitelist.  It owns:
 *   - one `qjs::ToolSpec` + handler per exposed tool (the exact list handed to
 *     the worker process and to the signature generator);
 *   - the access policy: by default only read-only tools may be added
 *     (`ToolAccessPolicy::read_only_only`); mutating tools require
 *     `allow_mutating`;
 *   - the approval policy for tools flagged `requires_approval`: `exclude`
 *     (default) refuses to add them so they are invisible in `tools.*` and the
 *     declaration; `reject_at_call` exposes them but every call fails with a
 *     catchable `ToolError { code: "APPROVAL_REQUIRED" }` without invoking the
 *     handler (v1 cannot pause a running script for an approval flow);
 *   - host-side argument validation (strict JSON, object root, then the JSON
 *     Schema subset: type / enum / const / required / properties /
 *     additionalProperties / items / anyOf / oneOf / allOf / not) BEFORE a
 *     handler is invoked -- rejections become `ToolError("INVALID_ARGS", ...)`;
 *   - result normalization: valid JSON output is canonicalized; text-only
 *     output is wrapped into canonical `{ "text": "..." }`; invalid / oversized
 *     output becomes `ToolError("INVALID_RESULT", ...)`; handler business errors
 *     pass through as `ToolError(code, message)` with bounded sanitized fields;
 *   - `tools_declaration()`: the memoized `ptc_signature` text for the current
 *     tool list (guaranteed identical for the prompt contract and the
 *     TypeScript static-check harness).
 *
 * Registry adaptation (`add_from_registry`) selects tools from the
 * process-wide `ToolRegistry` by explicit allowlist, classifies each one via a
 * pluggable classifier (default: a conservative read-only set + edit/write and
 * external tools need approval), creates a fresh `Tool` instance per call on a
 * copy of the session (so concurrent Promise.all host threads never share
 * mutable tool state), and validates arguments with the same host-side checker
 * used for custom entries.  External (wire) tools call `external_call`.
 *
 * `classify_ptc_error()` maps a `qjs::Status` to the built-in tool error
 * vocabulary (`builtin_tools::tool_status`) plus a stable short code string for
 * future agent tool wiring.
 *
 * No QuickJS type or header is visible here.  `dispatch()` is safe to call
 * concurrently from several host tool threads once the tool set is built;
 * mutating the set (`add_tool` / `clear`) must not race with `dispatch()`.
 */
#pragma once
#ifndef KIMIX_PTC_PTC_TOOL_BRIDGE_H
#define KIMIX_PTC_PTC_TOOL_BRIDGE_H

#include <cstddef>
#include <cstdint>

#include <core/stl/functional.h>
#include <core/stl/string.h>
#include <core/stl/vector.h>

#include <builtin_tools/tool_types.h> /* builtin_tools::tool_status */
#include <qjs/qjs_sandbox.h>          /* HostCall, HostReply, CancelToken, ToolSpec */

namespace kimix::builtin_tools {
class ToolRegistry;
struct Session;
struct ToolMeta;
} // namespace kimix::builtin_tools

namespace kimix::ptc {

enum class ToolAccessPolicy : uint8_t {
    read_only_only = 0,
    allow_mutating = 1,
};

enum class ApprovalMode : uint8_t {
    /* Tools that require approval are not exposed at all. */
    exclude = 0,
    /* Tools that require approval are exposed, but every call is rejected with
     * ToolError("APPROVAL_REQUIRED", ...) without invoking the handler. */
    reject_at_call = 1,
};

struct PtcToolsetConfig {
    ToolAccessPolicy access_policy = ToolAccessPolicy::read_only_only;
    ApprovalMode approval_mode = ApprovalMode::exclude;
    /* Caps enforced by dispatch() on tool arguments / normalized results. */
    size_t max_args_bytes = 64u * 1024u;
    size_t max_result_bytes = 1024u * 1024u;
    /* Passed to ptc_signature: reject unmappable schemas instead of degrading
     * them to JsonValue / Record<string, JsonValue>. */
    bool strict_schemas = false;
};

struct PtcToolEntry {
    qjs::ToolSpec spec;
    bool read_only = true;
    bool requires_approval = false;
    kimix::function<qjs::HostReply(const qjs::HostCall &call, const qjs::CancelToken &cancel)>
        handler;
};

/* Classification decision for one registry tool. */
struct PtcRegistryClassification {
    /* Exposed tool name; empty => meta.name.  Must be a valid dotted tool name
     * (qjs::is_valid_tool_name), e.g. "weather.get". */
    kimix::string name;
    bool read_only = false;
    bool requires_approval = false;
};

using PtcRegistryClassifier = kimix::function<void(
    const kimix::builtin_tools::ToolMeta &meta, PtcRegistryClassification &out)>;

/* Default classifier: a small conservative read-only set ("read", "grep",
 * "read_image", "retrieve", "list_agents", "readplan"), everything else is
 * mutating; edit/write-family tools (agent/tool_taxonomy.h) and external tools
 * require approval. */
void default_ptc_registry_classifier(const kimix::builtin_tools::ToolMeta &meta,
                                     PtcRegistryClassification &out);

struct PtcRegistryOptions {
    ToolAccessPolicy access_policy = ToolAccessPolicy::read_only_only;
    ApprovalMode approval_mode = ApprovalMode::exclude;
    /* Empty => default_ptc_registry_classifier. */
    PtcRegistryClassifier classifier;
};

class PtcToolset {
public:
    explicit PtcToolset(const PtcToolsetConfig &config = PtcToolsetConfig{});
    ~PtcToolset();
    PtcToolset(const PtcToolset &) = delete;
    PtcToolset &operator=(const PtcToolset &) = delete;
    PtcToolset(PtcToolset &&) = delete;
    PtcToolset &operator=(PtcToolset &&) = delete;

    /* Add one custom tool entry.  Validates the name, schema bounds and JSON
     * Schema meta-validity (builtin_tools::schema_validate), enforces the
     * access and approval policies, rejects duplicates and prefix collisions
     * ("foo" vs "foo.bar"), and regenerates the declaration (failing when
     * `strict_schemas` is set and a schema cannot be mapped).  On false the
     * set is unchanged and `err` (when non-null) carries the reason. */
    bool add_tool(const PtcToolEntry &entry, kimix::string *err = nullptr);

    /* Registry adapters.  `allowlist` names registry keys (exact match) in
     * order; an unknown name fails closed.  Tools rejected by the policy or
     * approval mode are skipped (not exposed).  All tools successfully added
     * in one call are rolled back when any entry fails. */
    bool add_from_registry(const kimix::builtin_tools::ToolRegistry &registry,
                           const kimix::vector<kimix::string> &allowlist,
                           const kimix::builtin_tools::Session *session = nullptr,
                           kimix::string *err = nullptr);

    /* Same, with an explicit access policy for this call (the toolset's
     * approval mode is used). */
    bool add_from_registry(const kimix::builtin_tools::ToolRegistry &registry,
                           const kimix::vector<kimix::string> &allowlist,
                           const kimix::builtin_tools::Session *session,
                           ToolAccessPolicy policy, kimix::string *err = nullptr);

    /* Same, with full options (policy, approval mode, classifier). */
    bool add_from_registry(const kimix::builtin_tools::ToolRegistry &registry,
                           const kimix::vector<kimix::string> &allowlist,
                           const kimix::builtin_tools::Session *session,
                           const PtcRegistryOptions &options,
                           kimix::string *err = nullptr);

    /* Sorted by tool name; the exact vector sent to the worker process. */
    [[nodiscard]] const kimix::vector<qjs::ToolSpec> &specs() const { return _specs; }
    /* Memoized `ptc_signature` text for `specs()` (the same string for the
     * prompt contract and TsCheckRequest::tools_declaration). */
    [[nodiscard]] const kimix::string &tools_declaration() const { return _declaration; }
    [[nodiscard]] const PtcToolsetConfig &config() const noexcept { return _config; }
    [[nodiscard]] size_t size() const noexcept { return _entries.size(); }
    [[nodiscard]] bool empty() const noexcept { return _entries.empty(); }
    [[nodiscard]] bool contains(kimix::string_view name) const noexcept;
    [[nodiscard]] const qjs::ToolSpec *find_spec(kimix::string_view name) const noexcept;

    /* Whitelist lookup -> approval check -> host-side argument validation ->
     * handler invocation -> result normalization.  Never invokes the handler
     * for an unknown, approval-blocked or invalid-args call.  Returns a reply
     * whose `id` equals `call.id`. */
    [[nodiscard]] qjs::HostReply dispatch(const qjs::HostCall &call,
                                          const qjs::CancelToken &cancel) const;

    void clear();

    /* A copyable dispatcher callable bound to this toolset (the toolset must
     * outlive the callable; PtcSession owns both). */
    [[nodiscard]] kimix::function<qjs::HostReply(const qjs::HostCall &call,
                                                 const qjs::CancelToken &cancel)>
    dispatcher() const;

private:
    bool add_tool_with_config(const PtcToolEntry &entry, const PtcToolsetConfig &config,
                              kimix::string *err);

    PtcToolsetConfig _config;
    kimix::vector<PtcToolEntry> _entries; /* sorted by spec.name */
    kimix::vector<qjs::ToolSpec> _specs;  /* sorted by name */
    kimix::string _declaration;
};

/* ---- PTC result -> built-in tool error classification ------------------- */

struct PtcErrorClassification {
    kimix::builtin_tools::tool_status status = kimix::builtin_tools::tool_status::ok;
    kimix::string_view code = "OK"; /* stable short uppercase code */
};

/* Stable short code for a run status: "OK", "SYNTAX", "TYPECHECK", "RUNTIME",
 * "MEMORY", "TIMEOUT", "CANCELLED", "LIMIT", "WORKER", "INTERNAL". */
[[nodiscard]] const char *ptc_status_code(qjs::Status status) noexcept;

/* Map a PTC run status onto the built-in tool error vocabulary:
 *   syntax/typecheck/runtime -> invalid_input
 *   memory/timeout/limit     -> too_large
 *   cancelled                -> blocked
 *   worker/internal          -> external_library (infrastructure unavailable)
 *   ok                       -> ok */
[[nodiscard]] PtcErrorClassification classify_ptc_error(qjs::Status status) noexcept;

} // namespace kimix::ptc

#endif /* KIMIX_PTC_PTC_TOOL_BRIDGE_H */
