/*
 * ptc_session.h -- one PTC run over the worker supervisor (kimix-llm, P5).
 *
 * WHAT THIS IS
 * ------------
 * `PtcSession` owns a `PtcToolset` and a `PtcSupervisor` and orchestrates the
 * full PTC pipeline for one run:
 *
 *   Language::typescript:
 *     1. `precheck_typescript_source()` (size cap, UTF-8, suppression
 *        directives / /// <reference>) -- failure => Status::typecheck;
 *     2. a NULL checker is fail-closed: `TYPECHECK: checker unavailable`
 *        (no worker is started);
 *     3. `TsStaticChecker::check()` -- an extra, independent static check
 *        call carrying the toolset's exact `tools_declaration()` text; any
 *        failure (diagnostics, unavailable checker, timeout, cancel) =>
 *        Status::typecheck (or cancelled), no worker started;
 *     4. `strip_typescript()` -- erasable-subset erasure only; rejection =>
 *        the stripper's status (Status::typecheck for non-erasable syntax),
 *        no worker started;
 *     5. the erased JavaScript is handed to `PtcSupervisor::run()`.
 *   Language::javascript:
 *     pass-through to `PtcSupervisor::run()`; the checker is NEVER called.
 *
 * `PtcSession` never instantiates `qjs::Sandbox`: every script runs inside a
 * throw-away `kimix_qjs_worker` process supervised by `PtcSupervisor`.
 *
 * `PtcResult` wraps the supervisor result and additionally records the
 * TypeScript stage: `typechecked`, `typecheck_ms`, `typecheck_diagnostics` and
 * `strip_ms`.
 *
 * `format_ptc_tool_output()` renders a `PtcResult` as the stable
 * `{ ok, status, message, value, output, stats }` JSON envelope of plan
 * section 4.10 (keys `value`, `output` and `stats` are always present) for a
 * future agent tool entry such as `ptc/run_code`.
 *
 * `prompt_contract()` returns `ptc_prompt_contract(toolset().tools_declaration())`;
 * the identical declaration string is passed to
 * `TsCheckRequest::tools_declaration`, so the model and the type checker never
 * see different tool types.
 *
 * No QuickJS type or header is visible here.
 */
#pragma once
#ifndef KIMIX_PTC_PTC_SESSION_H
#define KIMIX_PTC_PTC_SESSION_H

#include <cstddef>
#include <cstdint>

#include <core/stl/string.h>

#include <ptc/ptc_supervisor.h>
#include <ptc/ptc_tool_bridge.h>
#include <qjs/qjs_sandbox.h> /* RunSpec, Limits, CancelToken, Language */
#include <qjs/qjs_status.h>  /* Result, Status */
#include <qjs/qjs_tscheck.h> /* TsStaticChecker */

namespace kimix::ptc {

struct PtcSessionConfig {
    /* Worker pool / executable configuration. */
    SupervisorConfig supervisor;
    /* Default run limits (run(spec) uses these; precheck, checker and stripper
     * also take max_source_bytes from the effective limits). */
    qjs::Limits limits;
    /* Non-owning static checker.  Required for Language::typescript: a null
     * pointer (or a checker reporting checker_available == false) fails closed
     * with Status::typecheck before any worker is acquired. */
    qjs::TsStaticChecker *checker = nullptr;
    /* TsCheckRequest knobs. */
    double typecheck_timeout_ms = 10000.0;
    size_t typecheck_max_diagnostics = 32;
    size_t typecheck_max_output_bytes = 64u * 1024u;
};

struct PtcResult {
    qjs::Result run;
    /* True when the TypeScript static check passed (always false for JS). */
    bool typechecked = false;
    /* Wall time of the TypeScript precheck + static check stage, ms. */
    double typecheck_ms = 0.0;
    /* Number of diagnostics reported by the precheck / static checker. */
    size_t typecheck_diagnostics = 0;
    /* Wall time of the TypeScript erasure stage, ms. */
    double strip_ms = 0.0;

    [[nodiscard]] bool ok() const noexcept { return run.ok(); }
    [[nodiscard]] qjs::Status status() const noexcept { return run.status; }
};

class PtcSession {
public:
    explicit PtcSession(const PtcSessionConfig &config = PtcSessionConfig{});
    ~PtcSession();
    PtcSession(const PtcSession &) = delete;
    PtcSession &operator=(const PtcSession &) = delete;
    PtcSession(PtcSession &&) = delete;
    PtcSession &operator=(PtcSession &&) = delete;

    /* Toolset owned by this session (populate it with add_tool /
     * add_from_registry before running; do not mutate during a run). */
    [[nodiscard]] PtcToolset &toolset() noexcept { return _toolset; }
    [[nodiscard]] const PtcToolset &toolset() const noexcept { return _toolset; }

    /* Supervisor owned by this session (total_workers_spawned(), active /
     * idle counts, shutdown()). */
    [[nodiscard]] PtcSupervisor &supervisor() noexcept { return _supervisor; }
    [[nodiscard]] const PtcSupervisor &supervisor() const noexcept { return _supervisor; }

    [[nodiscard]] qjs::TsStaticChecker *checker() const noexcept { return _config.checker; }
    void set_checker(qjs::TsStaticChecker *checker) noexcept { _config.checker = checker; }

    [[nodiscard]] const qjs::Limits &limits() const noexcept { return _config.limits; }
    void set_limits(const qjs::Limits &limits) noexcept { _config.limits = limits; }

    /* `ptc_prompt_contract(toolset().tools_declaration())` -- the exact
     * declaration text used by the prompt is also the one passed to the
     * static checker. */
    [[nodiscard]] kimix::string prompt_contract() const;

    /* Pre-spawn the configured warm worker pool. */
    [[nodiscard]] bool warm_up(kimix::string *err = nullptr);

    void shutdown();

    /* Run with the session's configured default limits. */
    [[nodiscard]] PtcResult run(const qjs::RunSpec &spec,
                                const qjs::CancelToken *cancel = nullptr);

    /* Run with explicit limits.  TypeScript goes through the mandatory
     * check -> strip pipeline; JavaScript passes straight through (the
     * checker is not called). */
    [[nodiscard]] PtcResult run(const qjs::RunSpec &spec, const qjs::Limits &limits,
                                const qjs::CancelToken *cancel = nullptr);

private:
    PtcSessionConfig _config;
    PtcToolset _toolset;
    PtcSupervisor _supervisor;
};

/* Render a `PtcResult` as stable JSON:
 *   { "ok": bool, "status": "ok"|"typecheck"|...,
 *     "message": "...", "value": <JSON>, "output": "...",
 *     "stats": { memory_peak, memory_leaked, host_calls, microtasks, js_ms,
 *                wall_ms, typechecked, typecheck_ms, typecheck_diagnostics,
 *                strip_ms } }
 * Always valid UTF-8 JSON; never empty. */
[[nodiscard]] kimix::string format_ptc_tool_output(const PtcResult &res);

} // namespace kimix::ptc

#endif /* KIMIX_PTC_PTC_SESSION_H */
