/*
 * ptc_tscheck_tsc.h -- the default TsStaticChecker adapter (kimix-llm).
 *
 * `TscProcessChecker` performs the mandatory TypeScript static check by
 * spawning an independent `tsc --noEmit` process through the repository's
 * process_runner layer (never a shell).  It writes a single virtual harness
 * file (JSON helper types + the session's `tools` declaration + the user
 * source wrapped as an async function body or raw script) into a unique
 * temporary directory, runs tsc with locked options (`--strict --target
 * ES2022 --module none --lib esnext --skipLibCheck --noResolve`) and the
 * temporary directory as working directory (so no workspace tsconfig.json,
 * node_modules or @types packages are ever read), maps diagnostics back to the
 * original chunk name and user line numbers, redacts every trace of the temp
 * paths, and cleans the directory up on return.
 *
 * Fail-closed: an unavailable checker, spawn failure, timeout, cancel or a
 * non-zero exit without parseable diagnostics all return `ok = false`.
 *
 * Command resolution order:
 *   1. config.node_executable + config.tsc_script (e.g. `node .../tsc.js`,
 *      needed on Windows where npm installs `tsc.cmd` that cannot be spawned
 *      without a shell);
 *   2. config.tsc_executable (spawned directly as argv[0]; a `.js`/`.cjs`/
 *      `.mjs` path is run through node);
 *   3. environment `KIMIX_TSC_PATH` (same rules; `KIMIX_NODE_PATH` overrides
 *      node lookup for `.js` paths);
 * 4. a safe PATH search for a real `tsc` executable (never a Windows
 * `.cmd`/`.bat`); an npm shim (Windows `tsc` POSIX sh script / `tsc.cmd`, or a
 * POSIX `#!/usr/bin/env node` entry or sh shim beside node_modules/typescript)
 * resolves through node to the package's `lib/tsc.js` (or `bin/tsc`) so a
 * standard global npm install works without configuration; a node-dependent
 * entry with no resolvable node is reported unavailable (`KIMIX_NODE_PATH`
 * overrides node lookup).
 * When none resolves, `check()` returns ok=false, checker_available=false and
 * the summary "TYPECHECK: TypeScript checker (tsc) is not available".
 */
#pragma once
#ifndef KIMIX_PTC_TSCHECK_TSC_H
#define KIMIX_PTC_TSCHECK_TSC_H

#include <core/stl/string.h>

#include <qjs/qjs_tscheck.h>

namespace kimix::ptc {

struct TscCheckerConfig {
    /* Direct executable placed at argv[0]; never run through a shell. */
    kimix::string tsc_executable;
    /* Optional `node` invocation: `node_executable` + `tsc_script` (path to
     * typescript/lib/tsc.js).  Both non-empty takes precedence over
     * tsc_executable. */
    kimix::string node_executable;
    kimix::string tsc_script;
};

class TscProcessChecker final : public qjs::TsStaticChecker {
public:
    explicit TscProcessChecker(TscCheckerConfig config = TscCheckerConfig{});
    ~TscProcessChecker() override = default;

    qjs::TsCheckResult check(const qjs::TsCheckRequest &req) override;

    [[nodiscard]] const TscCheckerConfig &config() const noexcept { return _config; }

private:
    TscCheckerConfig _config;
};

} // namespace kimix::ptc

#endif /* KIMIX_PTC_TSCHECK_TSC_H */
