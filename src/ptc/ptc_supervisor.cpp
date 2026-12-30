/*
 * ptc_supervisor.cpp -- PtcSupervisor implementation (see ptc_supervisor.h).
 *
 * One run is a synchronous event loop over one framed_child process:
 *   send `run` -> pump worker stdout in short slices ->
 *     - `tool_call`  -> whitelist check -> run ToolHandler on a host thread
 *                       (bounded by max_in_flight_host_calls) -> flush the
 *                       completed `tool_result` frames on the next iteration;
 *     - `result`     -> finish (graceful worker exit);
 *     - cancel token -> send `cancel` once, mark the host tool token cancelled,
 *                       wait cancel_grace_ms, then kill the process tree;
 *     - wall deadline-> kill the process tree and return Status::timeout;
 *     - invalid frame / wrong run_id / EOF / crash -> kill, Status::worker.
 *
 * The worker is ALWAYS discarded after the run (it never serves a second run).
 * Tool threads are joined through the RAII tool_dispatch state before run()
 * returns, so no handler ever outlives the call.
 *
 * Only process creation via src/builtin_tools/process_runner.* (framed_child)
 * is used here -- reproc is never called from src/ptc.
 */
#include <ptc/ptc_supervisor.h>

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include <core/clock.h>
#include <core/platform.h>
#include <core/stl/filesystem.h>
#include <core/stl/unordered_map.h>

#include <qjs/qjs_protocol.h>
#include <qjs/qjs_value.h>

#include "builtin_tools/process_runner.h"

namespace kimix::ptc {

namespace src_ptc_ptc_supervisor {

using kimix::builtin_tools::proc::framed_child;
using kimix::builtin_tools::proc::framed_child_options;

int64_t ptc_sup_now_ms() noexcept {
    return static_cast<int64_t>(kimix::Clock::now_ms());
}

kimix::string ptc_sup_sanitize_chunk(kimix::string_view chunk_name) {
    kimix::string_view view = chunk_name;
    size_t start = 0;
    for (size_t i = 0; i < view.size(); ++i) {
        const char c = view[i];
        if (c == '/' || c == '\\' || c == ':') {
            start = i + 1;
        }
    }
    view = view.substr(start);
    kimix::string out;
    const size_t cap = 80;
    for (size_t i = 0; i < view.size() && out.size() < cap; ++i) {
        unsigned char c = static_cast<unsigned char>(view[i]);
        if (c < 0x20 || c == 0x7F) {
            c = '_';
        }
        out.push_back(static_cast<char>(c));
    }
    if (out.empty()) {
        out.assign("script.js");
    }
    return out;
}

kimix::string ptc_sup_compose(kimix::string_view chunk, qjs::Status status,
                              kimix::string_view detail) {
    const kimix::string_view prefix = qjs::prefix_for(status);
    kimix::string out;
    out.reserve(chunk.size() + 4 + prefix.size() + detail.size());
    out.append(chunk.data(), chunk.size());
    out.append(":1: ", 4);
    out.append(prefix.data(), prefix.size());
    out.append(detail.data(), detail.size());
    return out;
}

qjs::Result ptc_sup_make_result(qjs::Status status, kimix::string_view chunk,
                                kimix::string_view detail) {
    qjs::Result result;
    result.status = status;
    result.message = ptc_sup_compose(chunk, status, detail);
    return result;
}

kimix::string ptc_sup_trim(kimix::string_view text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' ||
                           text[begin] == '\n')) {
        ++begin;
    }
    while (end > begin &&
           (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r' ||
            text[end - 1] == '\n')) {
        --end;
    }
    return kimix::string(text.data() + begin, end - begin);
}

bool ptc_sup_regular_file(kimix::string_view path) {
    if (path.empty()) {
        return false;
    }
    kimix::filesystem::path fs_path;
    if (!kimix::path_from_narrow(path, fs_path)) {
        return false;
    }
    std::error_code ec;
    const kimix::filesystem::file_status st = kimix::filesystem::status(fs_path, ec);
    return !ec && kimix::filesystem::is_regular_file(st);
}

// Incremental wire-frame reader on top of framed_child::read_available.
struct ptc_sup_frame_stream {
    framed_child *child = nullptr;
    size_t max_frame_bytes = qjs::kDefaultMaxFrameBytes;
    std::byte header[4]{};
    size_t header_have = 0;
    bool reading_body = false;
    size_t body_expected = 0;
    kimix::vector<std::byte> body;
    size_t body_have = 0;
    bool io_error = false;
    bool eof = false;

    void reset_frame() {
        header_have = 0;
        reading_body = false;
        body_expected = 0;
        body_have = 0;
    }

    // 0 = need more bytes, 1 = complete frame ready in frame_view() (caller
    // resets after decoding), -1 = invalid frame length (err), -2 = EOF or
    // I/O failure.
    int pump(int64_t timeout_ms, kimix::string &err) {
        if (child == nullptr) {
            io_error = true;
            return -2;
        }
        void *dst = nullptr;
        size_t want = 0;
        if (!reading_body) {
            dst = header + header_have;
            want = 4 - header_have;
        } else {
            dst = body.data() + body_have;
            want = body_expected - body_have;
        }
        size_t got = 0;
        bool got_eof = false;
        bool got_err = false;
        if (!child->read_available(dst, want, timeout_ms, got, got_eof, got_err) || got_err) {
            io_error = true;
            return -2;
        }
        if (got > 0) {
            if (!reading_body) {
                header_have += got;
                if (header_have == 4) {
                    size_t len = 0;
                    if (!qjs::decode_frame_length(header, max_frame_bytes, len)) {
                        err.assign("invalid frame length");
                        return -1;
                    }
                    body_expected = len;
                    body_have = 0;
                    body.resize(len);
                    reading_body = true;
                    header_have = 0;
                }
                return 0;
            }
            body_have += got;
            return (body_have == body_expected) ? 1 : 0;
        }
        if (got_eof) {
            eof = true;
            return -2;
        }
        return 0;
    }

    kimix::string_view frame_view() const {
        return kimix::string_view(reinterpret_cast<const char *>(body.data()), body.size());
    }
};

// Per-run host tool dispatch state.  The destructor cancels the token handed
// to handlers and joins every tool thread, so no handler outlives run().
struct ptc_sup_tool_dispatch {
    qjs::CancelToken cancel_token;
    std::mutex mutex;
    kimix::vector<qjs::HostReply> completed;
    kimix::vector<std::thread> threads;

    ~ptc_sup_tool_dispatch() {
        cancel_token.cancel();
        for (std::thread &thread : threads) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    }

    void take_completed(kimix::vector<qjs::HostReply> &out) {
        std::lock_guard<std::mutex> lock(mutex);
        out.clear();
        out.reserve(completed.size());
        for (qjs::HostReply &reply : completed) {
            out.push_back(static_cast<qjs::HostReply &&>(reply));
        }
        completed.clear();
    }
};

// Reaps / kills the worker on every exit path of run_on_worker.  Declared
// after the dispatch state so it runs first (the worker is terminated before
// the destructor joins a possibly still-running handler thread).
struct ptc_sup_worker_reaper {
    framed_child *child = nullptr;
    bool graceful = false;

    ~ptc_sup_worker_reaper() {
        if (child == nullptr) {
            return;
        }
        int code = 0;
        child->close_stdin();
        if (graceful) {
            if (!child->wait_exit(1000, code)) {
                child->kill_tree();
                (void)child->wait_exit(1000, code);
            }
        } else {
            child->kill_tree();
            (void)child->wait_exit(2000, code);
        }
    }
};

bool ptc_sup_result_within_limits(const qjs::ProtocolMessage &msg, const qjs::Limits &limits) {
    if (msg.message.size() > qjs::kProtocolMaxMessageBytes) {
        return false;
    }
    if (msg.output.size() > limits.max_output_bytes) {
        return false;
    }
    if (msg.value.kind == qjs::Value::Kind::json) {
        if (msg.value.s.size() > limits.max_result_bytes) {
            return false;
        }
        qjs::detail::JsonCaps caps;
        caps.max_bytes = limits.max_result_bytes;
        caps.max_string = limits.max_string_bytes;
        caps.max_depth = limits.max_result_depth;
        caps.max_nodes = limits.max_result_nodes;
        if (!qjs::detail::validate_strict_json(msg.value.s, caps, nullptr)) {
            return false;
        }
    } else if (msg.value.kind == qjs::Value::Kind::string) {
        if (msg.value.s.size() > limits.max_string_bytes) {
            return false;
        }
    }
    return true;
}

} // namespace src_ptc_ptc_supervisor
using namespace src_ptc_ptc_supervisor;

/* ---- PtcSupervisor::Impl ------------------------------------------------ */

struct PtcSupervisor::Impl : kimix::IOperatorNewBase {
    SupervisorConfig cfg;
    mutable std::mutex mutex;
    kimix::vector<kimix::unique_ptr<framed_child>> idle;
    size_t active = 0;
    size_t spawning_warm = 0;
    uint64_t total_spawned = 0;
    bool shutting_down = false;
    std::atomic<uint64_t> next_run_id{1};

    size_t effective_max_workers() const noexcept {
        return (cfg.max_workers > 64) ? 64 : cfg.max_workers;
    }

    size_t effective_idle_target() const noexcept {
        const size_t target = cfg.idle_pool_size;
        const size_t max_workers = effective_max_workers();
        return (target > max_workers) ? max_workers : target;
    }

    kimix::string worker_exe_path() const {
        if (!cfg.worker_executable.empty()) {
            return cfg.worker_executable;
        }
        return PtcSupervisor::locate_worker_executable();
    }

    void shutdown_worker(framed_child &child) {
        qjs::ProtocolMessage msg;
        msg.kind = qjs::MessageKind::shutdown;
        msg.protocol = qjs::kProtocolVersion;
        kimix::string json;
        kimix::vector<std::byte> frame;
        if (qjs::encode_message(msg, json) && qjs::encode_frame(json, cfg.max_frame_bytes, frame)) {
            (void)child.write_all(frame.data(), frame.size(), 200);
        }
        child.close_stdin();
        int code = 0;
        if (!child.wait_exit(1000, code)) {
            child.kill_tree();
            (void)child.wait_exit(1000, code);
        }
    }

    kimix::unique_ptr<framed_child> spawn_ready_worker(const qjs::CancelToken *cancel,
                                                       kimix::string &err, bool &out_cancelled) {
        out_cancelled = false;
        const kimix::string exe = worker_exe_path();
        if (exe.empty()) {
            err.assign("worker executable not found");
            return nullptr;
        }
        framed_child_options opts;
        opts.argv.push_back(exe);
        opts.clean_env = cfg.clean_env;
        opts.memory_limit_bytes = cfg.worker_memory_limit_bytes;
        opts.stderr_cap_bytes = 16u * 1024u;
        kimix::unique_ptr<framed_child> child;
        if (!framed_child::spawn(opts, child, err)) {
            return nullptr;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            ++total_spawned;
        }
        const auto fail = [&]() -> kimix::unique_ptr<framed_child> {
            child->close_stdin();
            child->kill_tree();
            int code = 0;
            (void)child->wait_exit(1000, code);
            return nullptr;
        };
        // The handshake itself is bounded by handshake_timeout_ms.
        const double hs_ms = (cfg.handshake_timeout_ms > 0.0) ? cfg.handshake_timeout_ms : 1.0;
        const int64_t deadline = ptc_sup_now_ms() + static_cast<int64_t>(std::ceil(hs_ms));
        ptc_sup_frame_stream stream;
        stream.child = child.get();
        stream.max_frame_bytes = cfg.max_frame_bytes;
        for (;;) {
            if (cancel != nullptr && cancel->cancelled()) {
                out_cancelled = true;
                err.assign("cancelled during the worker handshake");
                return fail();
            }
            const int64_t now = ptc_sup_now_ms();
            if (now >= deadline) {
                err.assign("worker handshake timed out");
                return fail();
            }
            int64_t slice = deadline - now;
            if (slice > 10) {
                slice = 10;
            }
            if (slice < 1) {
                slice = 1;
            }
            kimix::string stream_err;
            const int r = stream.pump(slice, stream_err);
            if (r == -1) {
                err.assign("worker sent an invalid handshake frame");
                return fail();
            }
            if (r == -2) {
                err.assign(stream.eof ? "worker closed its stdout before the ready handshake"
                                      : "failed to read the worker handshake frame");
                return fail();
            }
            if (r == 0) {
                continue;
            }
            qjs::ProtocolMessage msg;
            kimix::string detail;
            if (!qjs::decode_message(stream.frame_view(), msg, &detail)) {
                err.assign("invalid worker handshake message");
                if (!detail.empty()) {
                    err.append(": ");
                    err.append(detail);
                }
                return fail();
            }
            if (msg.kind != qjs::MessageKind::ready) {
                err.assign("unexpected first message from the worker");
                return fail();
            }
            return child;
        }
    }

    bool fill_idle(kimix::string *err, bool best_effort) {
        const size_t target = effective_idle_target();
        if (target == 0) {
            return true;
        }
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (shutting_down) {
                    return idle.size() >= target;
                }
                if (idle.size() + spawning_warm >= target) {
                    return true;
                }
                ++spawning_warm;
            }
            kimix::string spawn_err;
            bool cancelled = false;
            kimix::unique_ptr<framed_child> worker =
                spawn_ready_worker(nullptr, spawn_err, cancelled);
            const bool spawn_ok = worker != nullptr;
            bool stored = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (spawning_warm > 0) {
                    --spawning_warm;
                }
                if (worker != nullptr && !shutting_down && idle.size() < target) {
                    idle.push_back(static_cast<kimix::unique_ptr<framed_child> &&>(worker));
                    stored = true;
                }
            }
            if (spawn_ok) {
                if (!stored) {
                    shutdown_worker(*worker);
                }
                continue;
            }
            if (err != nullptr && !spawn_err.empty()) {
                *err = spawn_err;
            }
            (void)best_effort;
            return false;
        }
    }

    void release_active(bool replenish) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (active > 0) {
                --active;
            }
        }
        if (replenish && effective_idle_target() > 0) {
            (void)fill_idle(nullptr, true);
        }
    }

    qjs::Result run_on_worker(framed_child &child, uint64_t run_id, const qjs::RunSpec &spec,
                              const kimix::string &chunk, const kimix::vector<qjs::ToolSpec> &tools,
                              const qjs::Limits &limits, ToolHandler &handler,
                              const qjs::CancelToken *cancel);
    qjs::Result run(const qjs::RunSpec &spec, const kimix::vector<qjs::ToolSpec> &tools,
                    const qjs::Limits &limits, ToolHandler &handler,
                    const qjs::CancelToken *cancel);
};

qjs::Result PtcSupervisor::Impl::run(const qjs::RunSpec &spec,
                                     const kimix::vector<qjs::ToolSpec> &tools,
                                     const qjs::Limits &limits, ToolHandler &handler,
                                     const qjs::CancelToken *cancel) {
    const kimix::string chunk = ptc_sup_sanitize_chunk(spec.chunk_name);
    if (spec.language != qjs::Language::javascript) {
        return ptc_sup_make_result(
            qjs::Status::typecheck, chunk,
            "TypeScript source must be statically checked and erased before reaching the worker");
    }
    if (!qjs::limits_in_range(limits)) {
        return ptc_sup_make_result(qjs::Status::internal, chunk,
                                   "limits are outside the protocol bounds");
    }
    if (!qjs::tools_valid(tools)) {
        return ptc_sup_make_result(
            qjs::Status::internal, chunk,
            "the tool list violates the protocol tool-name or size rules");
    }
    if (spec.source.size() > limits.max_source_bytes ||
        spec.source.size() > qjs::kProtocolMaxSourceBytes) {
        return ptc_sup_make_result(qjs::Status::limit, chunk, "source exceeds max_source_bytes");
    }
    if (cancel != nullptr && cancel->cancelled()) {
        return ptc_sup_make_result(qjs::Status::cancelled, chunk, "the host cancelled this run");
    }

    /* ---- acquire a worker slot (bounded; immediate busy, no queue) ------ */
    kimix::unique_ptr<framed_child> child;
    bool from_idle = false;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (shutting_down) {
            return ptc_sup_make_result(qjs::Status::worker, chunk,
                                       "supervisor is shutting down");
        }
        if (active >= effective_max_workers()) {
            return ptc_sup_make_result(qjs::Status::worker, chunk,
                                       "busy (max_workers reached)");
        }
        ++active;
        if (!idle.empty()) {
            child = static_cast<kimix::unique_ptr<framed_child> &&>(idle.back());
            idle.pop_back();
            from_idle = true;
        }
    }

    if (child != nullptr && from_idle) {
        /* Probe the warm worker: it must still be alive and must not have sent
         * any unsolicited bytes while it was sitting in the pool. */
        int code = 0;
        bool healthy = !child->wait_exit(0, code);
        if (healthy) {
            unsigned char probe = 0;
            size_t got = 0;
            bool eof = false;
            bool ioerr = false;
            if (!child->read_available(&probe, 1, 0, got, eof, ioerr) || got > 0 || eof ||
                ioerr) {
                healthy = false;
            }
        }
        if (!healthy) {
            child.reset();
            from_idle = false;
        }
    }

    if (child == nullptr) {
        kimix::string spawn_err;
        bool cancelled = false;
        child = spawn_ready_worker(cancel, spawn_err, cancelled);
        if (child == nullptr) {
            release_active(false);
            if (cancelled || (cancel != nullptr && cancel->cancelled())) {
                return ptc_sup_make_result(qjs::Status::cancelled, chunk,
                                           "the host cancelled this run");
            }
            return ptc_sup_make_result(
                qjs::Status::worker, chunk,
                spawn_err.empty() ? "worker unavailable" : kimix::string_view(spawn_err));
        }
    }

    const uint64_t run_id = next_run_id.fetch_add(1, std::memory_order_relaxed);
    qjs::Result result = run_on_worker(*child, run_id, spec, chunk, tools, limits, handler, cancel);
    child.reset();
    release_active(true);
    return result;
}

qjs::Result PtcSupervisor::Impl::run_on_worker(framed_child &child, uint64_t run_id,
                                               const qjs::RunSpec &spec,
                                               const kimix::string &chunk,
                                               const kimix::vector<qjs::ToolSpec> &tools,
                                               const qjs::Limits &limits, ToolHandler &handler,
                                               const qjs::CancelToken *cancel) {
    const int64_t run_start = ptc_sup_now_ms();
    const int64_t wall_deadline =
        (limits.max_wall_ms >= 0.0)
            ? run_start + static_cast<int64_t>(std::ceil(limits.max_wall_ms))
            : -1;
    const int64_t grace_ms =
        (limits.cancel_grace_ms >= 0.0) ? static_cast<int64_t>(std::ceil(limits.cancel_grace_ms))
                                        : 0;

    /* ---- send the run frame --------------------------------------------- */
    {
        qjs::ProtocolMessage msg;
        msg.kind = qjs::MessageKind::run;
        msg.protocol = qjs::kProtocolVersion;
        msg.run_id = run_id;
        msg.mode = spec.mode;
        msg.source.assign(spec.source.data(), spec.source.size());
        msg.chunk_name = chunk;
        msg.limits = limits;
        msg.tools = tools;
        kimix::string json;
        kimix::vector<std::byte> frame;
        if (!qjs::encode_message(msg, json) ||
            !qjs::encode_frame(json, cfg.max_frame_bytes, frame)) {
            return ptc_sup_make_result(qjs::Status::internal, chunk,
                                       "the run message could not be encoded");
        }
        int64_t write_timeout = 10000;
        if (wall_deadline >= 0) {
            const int64_t rem = wall_deadline - ptc_sup_now_ms();
            write_timeout = (rem < 1) ? 1 : ((rem < write_timeout) ? rem : write_timeout);
        }
        if (!child.write_all(frame.data(), frame.size(), write_timeout)) {
            child.kill_tree();
            if (wall_deadline >= 0 && ptc_sup_now_ms() >= wall_deadline) {
                return ptc_sup_make_result(qjs::Status::timeout, chunk,
                                           "wall time budget exceeded");
            }
            if (cancel != nullptr && cancel->cancelled()) {
                return ptc_sup_make_result(qjs::Status::cancelled, chunk,
                                           "the host cancelled this run");
            }
            return ptc_sup_make_result(qjs::Status::worker, chunk,
                                       "failed to send the run message to the worker");
        }
    }

    /*
     * Declaration order matters: `dispatch` (tools) is declared first and
     * `reaper` second, so on return the worker is killed/reaped FIRST and the
     * tool threads are then cancelled and joined.
     */
    ptc_sup_tool_dispatch dispatch;
    ptc_sup_worker_reaper reaper;
    reaper.child = &child;

    kimix::unordered_set<uint64_t> seen_call_ids;
    kimix::unordered_set<uint64_t> inflight_ids;
    uint64_t total_calls = 0;

    ptc_sup_frame_stream stream;
    stream.child = &child;
    stream.max_frame_bytes = cfg.max_frame_bytes;

    bool cancel_sent = false;
    int64_t cancel_sent_at = 0;
    bool have_result = false;
    qjs::Result worker_result;

    for (;;) {
        const int64_t now = ptc_sup_now_ms();

        /* 1) external cancellation: send `cancel` once, then wait the grace
         *    period before killing the process tree. */
        if (cancel != nullptr && cancel->cancelled() && !cancel_sent) {
            cancel_sent = true;
            cancel_sent_at = now;
            dispatch.cancel_token.cancel();
            qjs::ProtocolMessage cm;
            cm.kind = qjs::MessageKind::cancel;
            cm.protocol = qjs::kProtocolVersion;
            cm.run_id = run_id;
            kimix::string cj;
            kimix::vector<std::byte> cf;
            if (qjs::encode_message(cm, cj) &&
                qjs::encode_frame(cj, cfg.max_frame_bytes, cf)) {
                (void)child.write_all(cf.data(), cf.size(), 200);
            }
        }
        if (cancel_sent && now - cancel_sent_at >= grace_ms) {
            child.kill_tree();
            return ptc_sup_make_result(qjs::Status::cancelled, chunk,
                                       "the host cancelled this run");
        }

        /* 2) supervisor wall-clock deadline */
        if (wall_deadline >= 0 && now >= wall_deadline) {
            child.kill_tree();
            return ptc_sup_make_result(qjs::Status::timeout, chunk, "wall time budget exceeded");
        }

        /* 3) flush completed tool results to the worker */
        {
            kimix::vector<qjs::HostReply> batch;
            dispatch.take_completed(batch);
            for (qjs::HostReply &reply : batch) {
                auto it = inflight_ids.find(reply.id);
                if (it != inflight_ids.end()) {
                    inflight_ids.erase(it);
                }
                qjs::ProtocolMessage tm;
                tm.kind = qjs::MessageKind::tool_result;
                tm.protocol = qjs::kProtocolVersion;
                tm.run_id = run_id;
                tm.call_id = reply.id;
                tm.ok = reply.ok;
                if (reply.ok) {
                    tm.result = static_cast<kimix::string &&>(reply.json);
                } else {
                    tm.error_code = static_cast<kimix::string &&>(reply.error_code);
                    tm.error_message = static_cast<kimix::string &&>(reply.error_message);
                    if (tm.error_code.empty()) {
                        tm.error_code.assign("TOOL_ERROR");
                    }
                }
                kimix::string tj;
                kimix::vector<std::byte> tf;
                if (!qjs::encode_message(tm, tj) ||
                    !qjs::encode_frame(tj, cfg.max_frame_bytes, tf)) {
                    child.kill_tree();
                    return ptc_sup_make_result(
                        qjs::Status::limit, chunk,
                        "a tool result could not be encoded within the protocol bounds");
                }
                int64_t write_timeout = 5000;
                if (wall_deadline >= 0) {
                    const int64_t rem = wall_deadline - ptc_sup_now_ms();
                    write_timeout = (rem < 1) ? 1 : ((rem < write_timeout) ? rem : write_timeout);
                }
                if (!child.write_all(tf.data(), tf.size(), write_timeout)) {
                    child.kill_tree();
                    if (wall_deadline >= 0 && ptc_sup_now_ms() >= wall_deadline) {
                        return ptc_sup_make_result(qjs::Status::timeout, chunk,
                                                   "wall time budget exceeded");
                    }
                    if (cancel_sent) {
                        return ptc_sup_make_result(qjs::Status::cancelled, chunk,
                                                   "the host cancelled this run");
                    }
                    return ptc_sup_make_result(qjs::Status::worker, chunk,
                                               "failed to send a tool result to the worker");
                }
            }
        }

        /* 4) poll the worker stdout in a short slice so in-flight tool results
         *    and cancellation are serviced promptly */
        int64_t slice_ms = 20;
        if (!inflight_ids.empty() || cancel_sent) {
            slice_ms = 5;
        } else if (cancel != nullptr) {
            slice_ms = 10;
        }
        if (wall_deadline >= 0) {
            const int64_t rem = wall_deadline - ptc_sup_now_ms();
            if (rem < slice_ms) {
                slice_ms = rem;
            }
        }
        if (cancel_sent) {
            const int64_t rem = cancel_sent_at + grace_ms - ptc_sup_now_ms();
            if (rem < slice_ms) {
                slice_ms = rem;
            }
        }
        if (slice_ms < 1) {
            slice_ms = 1;
        }

        kimix::string stream_err;
        const int pr = stream.pump(slice_ms, stream_err);
        if (pr == -1) {
            child.kill_tree();
            return ptc_sup_make_result(qjs::Status::worker, chunk,
                                       "worker sent an invalid frame length");
        }
        if (pr == -2) {
            child.kill_tree();
            if (cancel_sent) {
                return ptc_sup_make_result(qjs::Status::cancelled, chunk,
                                           "the host cancelled this run");
            }
            if (wall_deadline >= 0 && ptc_sup_now_ms() >= wall_deadline) {
                return ptc_sup_make_result(qjs::Status::timeout, chunk,
                                           "wall time budget exceeded");
            }
            if (stream.eof) {
                return ptc_sup_make_result(qjs::Status::worker, chunk,
                                           "worker exited before returning a result");
            }
            return ptc_sup_make_result(qjs::Status::worker, chunk,
                                       "failed to read from the worker");
        }
        if (pr == 0) {
            continue;
        }

        /* ---- one complete message frame from the worker ------------------ */
        qjs::ProtocolMessage msg;
        kimix::string detail;
        const bool decoded = qjs::decode_message(stream.frame_view(), msg, &detail);
        stream.reset_frame();
        if (!decoded) {
            child.kill_tree();
            kimix::string text("worker sent an invalid message");
            if (!detail.empty()) {
                text.append(": ");
                text.append(detail);
            }
            return ptc_sup_make_result(qjs::Status::worker, chunk, text);
        }
        if (msg.run_id != run_id) {
            child.kill_tree();
            return ptc_sup_make_result(qjs::Status::worker, chunk,
                                       "worker sent a message for a different run");
        }
        if (msg.kind == qjs::MessageKind::result) {
            if (!ptc_sup_result_within_limits(msg, limits)) {
                child.kill_tree();
                return ptc_sup_make_result(qjs::Status::worker, chunk,
                                           "worker result exceeds the run limits");
            }
            worker_result.status = msg.status;
            worker_result.message = static_cast<kimix::string &&>(msg.message);
            worker_result.value = static_cast<qjs::Value &&>(msg.value);
            worker_result.output = static_cast<kimix::string &&>(msg.output);
            worker_result.stats = msg.stats;
            have_result = true;
            break;
        }
        if (msg.kind != qjs::MessageKind::tool_call) {
            child.kill_tree();
            return ptc_sup_make_result(qjs::Status::worker, chunk,
                                       "unexpected message type from the worker");
        }

        /* ---- tool_call --------------------------------------------------- */
        if (!seen_call_ids.insert(msg.call_id).second) {
            child.kill_tree();
            return ptc_sup_make_result(qjs::Status::worker, chunk,
                                       "worker reused a tool call id");
        }
        if (limits.max_host_calls == 0 || total_calls >= limits.max_host_calls) {
            child.kill_tree();
            return ptc_sup_make_result(qjs::Status::limit, chunk, "max_host_calls exceeded");
        }
        ++total_calls;

        bool allowed_tool = false;
        for (const qjs::ToolSpec &tool_spec : tools) {
            if (tool_spec.name.size() == msg.name.size() &&
                std::memcmp(tool_spec.name.data(), msg.name.data(), msg.name.size()) == 0) {
                allowed_tool = true;
                break;
            }
        }
        if (!allowed_tool) {
            /* Never invoke the handler for a tool outside this run's list. */
            qjs::HostReply reply;
            reply.id = msg.call_id;
            reply.ok = false;
            reply.error_code.assign("UNKNOWN_TOOL");
            reply.error_message.assign("unknown tool '");
            reply.error_message.append(msg.name);
            reply.error_message.push_back('\'');
            {
                std::lock_guard<std::mutex> lock(dispatch.mutex);
                dispatch.completed.push_back(static_cast<qjs::HostReply &&>(reply));
            }
            continue;
        }
        if (limits.max_in_flight_host_calls == 0 ||
            inflight_ids.size() >= static_cast<size_t>(limits.max_in_flight_host_calls)) {
            child.kill_tree();
            return ptc_sup_make_result(qjs::Status::limit, chunk,
                                       "max_in_flight_host_calls exceeded");
        }
        {
            qjs::detail::JsonCaps caps;
            caps.max_bytes = limits.max_host_arg_bytes;
            caps.max_string = limits.max_string_bytes;
            caps.max_depth = limits.max_result_depth;
            caps.max_nodes = limits.max_result_nodes;
            kimix::string arg_detail;
            if (msg.args.size() > limits.max_host_arg_bytes ||
                !qjs::detail::validate_strict_json(msg.args, caps, &arg_detail)) {
                child.kill_tree();
                return ptc_sup_make_result(qjs::Status::worker, chunk,
                                           "worker sent invalid tool arguments");
            }
        }
        inflight_ids.insert(msg.call_id);
        {
            const uint64_t call_id = msg.call_id;
            const uint64_t ordinal = msg.ordinal;
            dispatch.threads.emplace_back(
                [&dispatch, &handler, call_id, ordinal,
                 name = static_cast<kimix::string &&>(msg.name),
                 args = static_cast<kimix::string &&>(msg.args)]() mutable {
                    qjs::HostCall call;
                    call.id = call_id;
                    call.ordinal = ordinal;
                    call.name = kimix::string_view(name.data(), name.size());
                    call.args_json = kimix::string_view(args.data(), args.size());
                    qjs::HostReply reply;
                    if (dispatch.cancel_token.cancelled()) {
                        reply.id = call_id;
                        reply.ok = false;
                        reply.error_code.assign("CANCELLED");
                        reply.error_message.assign("the host cancelled this call");
                    } else {
                        reply = handler(call, dispatch.cancel_token);
                        reply.id = call_id;
                    }
                    std::lock_guard<std::mutex> lock(dispatch.mutex);
                    dispatch.completed.push_back(static_cast<qjs::HostReply &&>(reply));
                });
        }
    }

    if (have_result) {
        reaper.graceful = true;
        if (cancel_sent) {
            worker_result.status = qjs::Status::cancelled;
            worker_result.value.clear();
            worker_result.message =
                ptc_sup_compose(chunk, qjs::Status::cancelled, "the host cancelled this run");
        }
        if (worker_result.status != qjs::Status::ok && worker_result.message.empty()) {
            worker_result.message = ptc_sup_compose(chunk, worker_result.status, "run failed");
        }
        return worker_result;
    }
    return ptc_sup_make_result(qjs::Status::worker, chunk, "worker returned no result");
}

/* ---- public facade ------------------------------------------------------ */

PtcSupervisor::PtcSupervisor(const SupervisorConfig &cfg) {
    _impl.reset(new Impl());
    _impl->cfg = cfg;
    if (_impl->cfg.max_frame_bytes == 0) {
        _impl->cfg.max_frame_bytes = qjs::kDefaultMaxFrameBytes;
    }
    if (_impl->cfg.max_frame_bytes > qjs::kHardMaxFrameBytes) {
        _impl->cfg.max_frame_bytes = qjs::kHardMaxFrameBytes;
    }
}

PtcSupervisor::~PtcSupervisor() { shutdown(); }

kimix::string PtcSupervisor::locate_worker_executable(kimix::string_view explicit_path) {
    if (!explicit_path.empty()) {
        return kimix::string(explicit_path.data(), explicit_path.size());
    }
    const kimix::string exe = kimix::current_executable_path();
    const size_t slash = exe.find_last_of("\\/");
    if (slash != kimix::string::npos) {
        kimix::string candidate = exe.substr(0, slash + 1);
#ifdef KIMIX_PLATFORM_WINDOWS
        candidate.append("kimix_qjs_worker.exe");
#else
        candidate.append("kimix_qjs_worker");
#endif
        if (ptc_sup_regular_file(kimix::string_view(candidate.data(), candidate.size()))) {
            return candidate;
        }
    }
    const char *env_value = std::getenv("KIMIX_QJS_WORKER_PATH");
    if (env_value != nullptr) {
        const kimix::string value = ptc_sup_trim(kimix::string_view(env_value));
        if (!value.empty() &&
            ptc_sup_regular_file(kimix::string_view(value.data(), value.size()))) {
            return value;
        }
    }
    return {};
}

bool PtcSupervisor::warm_up(kimix::string *err) {
    if (_impl == nullptr) {
        if (err != nullptr) {
            err->assign("supervisor is not initialized");
        }
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(_impl->mutex);
        if (_impl->shutting_down) {
            if (err != nullptr) {
                err->assign("supervisor is shutting down");
            }
            return false;
        }
    }
    if (_impl->effective_idle_target() == 0) {
        return true;
    }
    return _impl->fill_idle(err, false);
}

qjs::Result PtcSupervisor::run(const qjs::RunSpec &spec,
                               const kimix::vector<qjs::ToolSpec> &tools,
                               const qjs::Limits &limits, ToolHandler handler,
                               const qjs::CancelToken *cancel) {
    if (_impl == nullptr) {
        qjs::Result result;
        result.status = qjs::Status::internal;
        result.message.assign("INTERNAL: run on an uninitialized PtcSupervisor");
        return result;
    }
    return _impl->run(spec, tools, limits, handler, cancel);
}

size_t PtcSupervisor::active_workers() const {
    if (_impl == nullptr) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(_impl->mutex);
    return _impl->active;
}

size_t PtcSupervisor::idle_workers() const {
    if (_impl == nullptr) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(_impl->mutex);
    return _impl->idle.size();
}

uint64_t PtcSupervisor::total_workers_spawned() const {
    if (_impl == nullptr) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(_impl->mutex);
    return _impl->total_spawned;
}

void PtcSupervisor::shutdown() {
    if (_impl == nullptr) {
        return;
    }
    kimix::vector<kimix::unique_ptr<framed_child>> to_close;
    {
        std::lock_guard<std::mutex> lock(_impl->mutex);
        _impl->shutting_down = true;
        for (kimix::unique_ptr<framed_child> &worker : _impl->idle) {
            to_close.push_back(static_cast<kimix::unique_ptr<framed_child> &&>(worker));
        }
        _impl->idle.clear();
    }
    for (kimix::unique_ptr<framed_child> &worker : to_close) {
        if (worker != nullptr) {
            _impl->shutdown_worker(*worker);
        }
    }
}

} // namespace kimix::ptc
