/*
 * ptc_supervisor.h -- bounded supervisor over kimix_qjs_worker processes
 * (kimix-llm, P4).
 *
 * WHAT THIS IS
 * ------------
 * `kimix::ptc::PtcSupervisor` is the parent side of the PTC worker protocol
 * (src/qjs/qjs_protocol.h).  It owns:
 *   - a bounded pool of warm, handshake-complete worker processes (each worker
 *     serves AT MOST ONE run and is never reused afterwards);
 *   - the hard concurrency cap `max_workers` (when full, run() returns
 *     Status::worker with a "WORKER: busy ..." message immediately -- there is
 *     no unbounded wait queue);
 *   - the per-run event loop: it sends `run`, pumps worker frames, services
 *     `tool_call` frames on host-side threads (Promise.all concurrency),
 *     flushes `tool_result` frames, honours the caller's CancelToken (send
 *     `cancel`, wait `cancel_grace_ms`, then kill the process tree), enforces
 *     the wall-clock deadline, kills workers on timeout / cancel / malformed
 *     frames / crash, and always discards the worker after the run.
 *
 * Only already-checked, already-erased JavaScript is accepted: a RunSpec with
 * Language::typescript is rejected with Status::typecheck before any worker is
 * acquired or spawned.  TypeScript static checking and erasure belong to
 * PtcSession (src/ptc/ptc_session.*), never to the worker.
 *
 * The supervisor never exposes worker stderr to the caller: stderr goes into a
 * bounded diagnostic buffer inside framed_child and is not copied into
 * Result::message / Result::output.
 */
#pragma once
#ifndef KIMIX_PTC_PTC_SUPERVISOR_H
#define KIMIX_PTC_PTC_SUPERVISOR_H

#include <cstddef>
#include <cstdint>

#include <core/stl/functional.h>
#include <core/stl/memory.h>
#include <core/stl/string.h>
#include <core/stl/vector.h>

#include <qjs/qjs_protocol.h>
#include <qjs/qjs_sandbox.h>
#include <qjs/qjs_status.h>

namespace kimix::ptc {

struct SupervisorConfig {
    /* Explicit worker executable path.  Empty => locate_worker_executable(). */
    kimix::string worker_executable;
    /* Hard cap on concurrently running workers (clamped to 0..64; 0 makes
     * every run() return busy).  When full, run() returns Status::worker with
     * "WORKER: busy (max_workers reached)" immediately. */
    size_t max_workers = 4;
    /* Bounded warm idle pool (effective 0..min(max_workers, 64)).  A warm
     * worker only completed startup + the `ready` handshake; it is claimed for
     * at most one run and never reused afterwards.  Default 1. */
    size_t idle_pool_size = 1;
    /* Deadline for a freshly spawned worker to send its `ready` frame. */
    double handshake_timeout_ms = 5000.0;
    /* Per-frame byte cap (0 => kDefaultMaxFrameBytes; clamped to the 16 MiB
     * hard cap). */
    size_t max_frame_bytes = qjs::kDefaultMaxFrameBytes;
    /* Optional OS process memory cap for each worker (0 disables it). */
    size_t worker_memory_limit_bytes = 0;
    /* Start workers with an empty environment (minimal OS variables only). */
    bool clean_env = true;
};

/* Host-side tool implementation.  It is called on a supervisor-owned tool
 * thread; for one run() it can be invoked concurrently from at most
 * max_in_flight_host_calls threads (Promise.all), so it must be thread-safe.
 * It MUST observe `cancel` and return promptly once it is cancelled.  The
 * reply's `id` is overwritten with the call id. */
using ToolHandler =
    kimix::function<qjs::HostReply(const qjs::HostCall &call, const qjs::CancelToken &cancel)>;

class PtcSupervisor {
public:
    explicit PtcSupervisor(const SupervisorConfig &cfg = SupervisorConfig{});
    ~PtcSupervisor();
    PtcSupervisor(const PtcSupervisor &) = delete;
    PtcSupervisor &operator=(const PtcSupervisor &) = delete;

    /* Worker executable resolution order:
     *   1. explicit_path when non-empty (returned as-is, even when it does not
     *      exist, so an explicitly configured path fails at spawn instead of
     *      silently falling back);
     *   2. a sibling of the current executable named kimix_qjs_worker
     *      (kimix_qjs_worker.exe on Windows);
     *   3. the KIMIX_QJS_WORKER_PATH environment variable (when it names an
     *      existing regular file).
     * Returns "" when nothing was found. */
    static kimix::string locate_worker_executable(kimix::string_view explicit_path = {});

    /* Pre-spawn up to the configured idle pool size.  Returns true when the
     * pool is full afterwards (or its target is 0). */
    bool warm_up(kimix::string *err = nullptr);

    /* Execute one JavaScript run in a throw-away worker process.
     * Language::typescript is rejected with Status::typecheck without spawning
     * a worker.  When max_workers slots are busy, returns Status::worker
     * ("WORKER: busy ...") immediately.  Never throws. */
    qjs::Result run(const qjs::RunSpec &spec, const kimix::vector<qjs::ToolSpec> &tools,
                    const qjs::Limits &limits, ToolHandler handler,
                    const qjs::CancelToken *cancel = nullptr);

    [[nodiscard]] size_t active_workers() const;
    [[nodiscard]] size_t idle_workers() const;
    [[nodiscard]] uint64_t total_workers_spawned() const;

    /* Terminate every idle warm worker (sending `shutdown`, then kill on
     * timeout) and mark the supervisor closed: further run() calls return
     * Status::worker ("WORKER: supervisor is shutting down").  Active runs are
     * owned by their callers and finish through their own cleanup path. */
    void shutdown();

private:
    struct Impl;
    kimix::unique_ptr<Impl> _impl;
};

} // namespace kimix::ptc

#endif /* KIMIX_PTC_PTC_SUPERVISOR_H */
