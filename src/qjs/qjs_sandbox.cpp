/*
 * qjs_sandbox.cpp -- the public C++ surface of the QuickJS sandbox
 * (kimix-qjs): Status/Value/Stats/Result vocabulary and the Sandbox facade.
 *
 * The actual run lives in qjs_run.cpp (single evaluation/event-pump boundary),
 * behind the internal entry point declared by qjs_engine.h.  Nothing in this
 * file leaks a QuickJS type into a public header.
 */
#include <atomic>
#include <cstring>
#include <utility>

#include <core/memory.h>
#include <core/stl/string.h>

#include <qjs/qjs_engine.h>
#include <qjs/qjs_sandbox.h>
#include <qjs/qjs_status.h>

namespace kimix::qjs {

namespace src_qjs_qjs_sandbox {

kimix::string prefixed_message(Status status, kimix::string_view detail) {
    const kimix::string_view prefix = prefix_for(status);
    kimix::string out;
    out.reserve(prefix.size() + detail.size());
    out.append(prefix.data(), prefix.size());
    out.append(detail.data(), detail.size());
    return out;
}

/* Tool names that must never become properties of the `tools` namespace: they
 * would collide with Object.prototype / Promise thenable probing (prototype &
 * thenable poisoning). */
bool tool_segment_reserved(kimix::string_view segment) {
    static const kimix::string_view kReserved[] = {
        "__proto__", "constructor", "prototype", "toString", "valueOf", "hasOwnProperty", "then",
    };
    for (const kimix::string_view reserved : kReserved) {
        if (segment == reserved) {
            return true;
        }
    }
    return false;
}

/* A tool name is a dotted identifier path: each segment matches
 * [A-Za-z_$][A-Za-z0-9_$]*, at most kToolMaxSegments segments, at most
 * kToolNameMaxBytes bytes, no reserved segment. */
bool tool_name_valid(kimix::string_view name) {
    if (name.empty() || name.size() > kToolNameMaxBytes) {
        return false;
    }
    uint32_t segment_depth = 0;
    size_t segment_start = 0;
    for (size_t i = 0; i <= name.size(); ++i) {
        const bool end = (i == name.size());
        const bool dot = (!end && name[i] == '.');
        if (!end && !dot) {
            continue;
        }
        const size_t len = i - segment_start;
        if (len == 0) {
            return false;
        }
        ++segment_depth;
        if (segment_depth > kToolMaxSegments) {
            return false;
        }
        const char first = name[segment_start];
        const bool first_ok = (first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') ||
                              first == '_' || first == '$';
        if (!first_ok) {
            return false;
        }
        for (size_t j = segment_start + 1; j < i; ++j) {
            const char c = name[j];
            const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                            (c >= '0' && c <= '9') || c == '_' || c == '$';
            if (!ok) {
                return false;
            }
        }
        if (tool_segment_reserved(kimix::string_view(name.data() + segment_start, len))) {
            return false;
        }
        segment_start = i + 1;
    }
    return segment_depth > 0;
}

/* true when `full` lives strictly underneath the namespace `prefix`:
 * full == prefix + "." + something. */
bool tool_name_is_under(kimix::string_view prefix, kimix::string_view full) {
    return full.size() > prefix.size() + 1 && full[prefix.size()] == '.' &&
           full.substr(0, prefix.size()) == prefix;
}

} // namespace src_qjs_qjs_sandbox
using namespace src_qjs_qjs_sandbox;

/* ---- status vocabulary ------------------------------------------------- */

kimix::string_view prefix_for(Status status) noexcept {
    switch (status) {
    case Status::ok: return {};
    case Status::syntax: return kSyntaxPrefix;
    case Status::typecheck: return kTypecheckPrefix;
    case Status::runtime: return kRuntimePrefix;
    case Status::memory: return kMemoryPrefix;
    case Status::timeout: return kTimeoutPrefix;
    case Status::cancelled: return kCancelPrefix;
    case Status::limit: return kLimitPrefix;
    case Status::worker: return kWorkerPrefix;
    case Status::internal: return kInternalPrefix;
    }
    return {};
}

const char *status_name(Status status) noexcept {
    switch (status) {
    case Status::ok: return "ok";
    case Status::syntax: return "syntax";
    case Status::typecheck: return "typecheck";
    case Status::runtime: return "runtime";
    case Status::memory: return "memory";
    case Status::timeout: return "timeout";
    case Status::cancelled: return "cancelled";
    case Status::limit: return "limit";
    case Status::worker: return "worker";
    case Status::internal: return "internal";
    }
    return "unknown";
}

const char *Value::kind_name(Kind k) noexcept {
    switch (k) {
    case Kind::null: return "null";
    case Kind::boolean: return "boolean";
    case Kind::number: return "number";
    case Kind::string: return "string";
    case Kind::json: return "json";
    }
    return "unknown";
}

void Value::clear() noexcept {
    kind = Kind::null;
    b = false;
    d = 0.0;
    s.clear();
}

void Stats::clear() noexcept {
    memory_peak = 0;
    memory_leaked = 0;
    host_calls = 0;
    microtasks = 0;
    js_ms = 0.0;
    wall_ms = 0.0;
}

void Result::clear() noexcept {
    status = Status::ok;
    message.clear();
    value.clear();
    output.clear();
    stats.clear();
}

/* ---- Sandbox ----------------------------------------------------------- */

struct Sandbox::Impl : kimix::IOperatorNewBase {
    Limits limits;
    CancelToken cancel_token;
    std::atomic<bool> running{false};
    kimix::vector<ToolSpec> tools;
    /* Monotonic HostCall id source shared across runs so a late reply from an
     * earlier run can never match a call of a later run. */
    uint64_t next_host_call_id = 1;
};

Sandbox::Sandbox(const Limits &limits) {
    _impl.reset(new Impl());
    _impl->limits = limits;
}

Sandbox::~Sandbox() = default;

Sandbox::Sandbox(Sandbox &&other) noexcept : _impl(std::move(other._impl)) {}

Sandbox &Sandbox::operator=(Sandbox &&other) noexcept {
    if (this == &other) {
        return *this;
    }
    _impl = std::move(other._impl);
    return *this;
}

bool Sandbox::bind_tool(const ToolSpec &spec) {
    if (_impl == nullptr || !tool_name_valid(spec.name)) {
        return false;
    }
    if (spec.params_schema.size() > kToolSchemaMaxBytes || spec.result_schema.size() > kToolSchemaMaxBytes ||
        spec.description.size() > kToolDescriptionMaxBytes) {
        return false;
    }
    for (const ToolSpec &existing : _impl->tools) {
        if (existing.name == spec.name) {
            return false;
        }
        if (tool_name_is_under(existing.name, spec.name) || tool_name_is_under(spec.name, existing.name)) {
            return false;
        }
    }
    _impl->tools.push_back(spec);
    return true;
}

Result Sandbox::run(const RunSpec &spec, HostDispatcher &dispatcher) {
    Result result;
    if (_impl == nullptr) {
        result.status = Status::internal;
        result.message = prefixed_message(Status::internal, "run on a moved-from Sandbox");
        return result;
    }
    bool expected = false;
    if (!_impl->running.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        result.status = Status::internal;
        result.message = prefixed_message(Status::internal, "concurrent run on one Sandbox");
        return result;
    }
    _impl->cancel_token.reset();
    result = detail::run_script(_impl->limits, spec, _impl->tools, _impl->cancel_token,
                                &_impl->next_host_call_id, dispatcher);
    _impl->running.store(false, std::memory_order_release);
    return result;
}

void Sandbox::cancel() noexcept {
    if (_impl != nullptr) {
        _impl->cancel_token.cancel();
    }
}

bool Sandbox::busy() const noexcept {
    return _impl != nullptr && _impl->running.load(std::memory_order_acquire);
}

const Limits &Sandbox::limits() const noexcept {
    static const Limits kDefaultLimits{};
    if (_impl == nullptr) {
        return kDefaultLimits;
    }
    return _impl->limits;
}

} // namespace kimix::qjs
