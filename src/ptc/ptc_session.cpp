/*
 * ptc_session.cpp -- PTC session pipeline implementation (see ptc_session.h).
 *
 * TypeScript: precheck -> mandatory TsStaticChecker::check -> strip_typescript
 * -> PtcSupervisor::run.  JavaScript: PtcSupervisor::run only (the checker is
 * never called).  No worker is ever acquired or spawned before the TypeScript
 * stage accepted the source.  qjs::Sandbox is never instantiated here.
 */
#include <ptc/ptc_session.h>

#include <cmath>
#include <utility>

#include <yyjson.h>

#include <llm/common.h>
#include <llm/yyjson_alc.h>

#include <core/clock.h>
#include <core/stl/format.h>

#include <qjs/qjs_ts.h>
#include <qjs/qjs_tscheck.h>
#include <qjs/qjs_value.h>

#include <ptc/ptc_signature.h>

namespace kimix::ptc {

namespace src_ptc_ptc_session {

using kimix::string_view;

string_view ptc_session_sv_of(const kimix::string &s) noexcept {
    return string_view(s.data(), s.size());
}

kimix::string sanitize_session_chunk(string_view chunk_name, string_view fallback) {
    size_t start = 0;
    for (size_t i = 0; i < chunk_name.size(); ++i) {
        const char c = chunk_name[i];
        if (c == '/' || c == '\\' || c == ':') {
            start = i + 1;
        }
    }
    const string_view view = chunk_name.substr(start);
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
        out.assign(fallback.data(), fallback.size());
    }
    return out;
}

kimix::string compose_session_message(const kimix::string &chunk, qjs::Status status,
                                      string_view detail) {
    const string_view prefix = qjs::prefix_for(status);
    kimix::string out;
    out.reserve(chunk.size() + 4 + prefix.size() + detail.size());
    out.append(chunk.data(), chunk.size());
    out.append(":1: ", 4);
    out.append(prefix.data(), prefix.size());
    out.append(detail.data(), detail.size());
    return out;
}

PtcResult make_session_result(qjs::Status status, const kimix::string &chunk, string_view detail) {
    PtcResult out;
    out.run.status = status;
    out.run.message = compose_session_message(chunk, status, detail);
    return out;
}

void cap_message(kimix::string &text, size_t cap) {
    if (text.size() <= cap) {
        return;
    }
    text.resize(cap);
    /* Do not leave a dangling UTF-8 lead byte / partial sequence. */
    while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0) == 0x80) {
        text.pop_back();
    }
    if (!text.empty()) {
        const unsigned char last = static_cast<unsigned char>(text.back());
        size_t need = 1;
        if ((last & 0xE0) == 0xC0) {
            need = 2;
        } else if ((last & 0xF0) == 0xE0) {
            need = 3;
        } else if ((last & 0xF8) == 0xF0) {
            need = 4;
        }
        if (need > 1) {
            /* The lead byte is at the end with no continuation left: drop it. */
            text.pop_back();
        }
    }
}

/* The TYPECHECK failure text of a precheck / checker result: mapped
 * diagnostics when present, else the checker summary (ensured to start with
 * "TYPECHECK: "), else a stable fallback sentence. */
kimix::string typecheck_failure_message(const qjs::TsCheckResult &chk, string_view chunk_name) {
    kimix::string text;
    if (!chk.diagnostics.empty()) {
        text = qjs::format_ts_diagnostics(chk, chunk_name);
    } else if (!chk.summary.empty()) {
        text.assign(chk.summary.data(), chk.summary.size());
        if (text.rfind("TYPECHECK:", 0) != 0) {
            kimix::string prefixed("TYPECHECK: ");
            prefixed += text;
            text = std::move(prefixed);
        }
    } else if (!chk.checker_available) {
        text.assign("TYPECHECK: checker unavailable");
    } else if (chk.timed_out) {
        text.assign("TYPECHECK: TypeScript static check timed out");
    } else {
        text.assign("TYPECHECK: TypeScript static check failed");
    }
    cap_message(text, 32u * 1024u);
    return text;
}

bool ptc_session_parse_json_doc(string_view text, yyjson_doc *&out_doc) {
    out_doc = nullptr;
    kimix::string buffer(text.data() != nullptr ? text.data() : "", text.size());
    yyjson_read_err rerr;
    yyjson_doc *doc = yyjson_read_opts(buffer.data(), buffer.size(), YYJSON_READ_NOFLAG,
                                       &kimix::llm::kYYJsonAlcMi, &rerr);
    if (doc == nullptr) {
        return false;
    }
    out_doc = doc;
    return true;
}

} // namespace src_ptc_ptc_session
using namespace src_ptc_ptc_session;

/* ---- PtcSession ---------------------------------------------------------- */

PtcSession::PtcSession(const PtcSessionConfig &config)
    : _config(config), _toolset(), _supervisor(config.supervisor) {}

PtcSession::~PtcSession() = default;

kimix::string PtcSession::prompt_contract() const {
    const kimix::string &declaration = _toolset.tools_declaration();
    return ptc_prompt_contract(ptc_session_sv_of(declaration));
}

bool PtcSession::warm_up(kimix::string *err) { return _supervisor.warm_up(err); }

void PtcSession::shutdown() { _supervisor.shutdown(); }

PtcResult PtcSession::run(const qjs::RunSpec &spec, const qjs::CancelToken *cancel) {
    return run(spec, _config.limits, cancel);
}

PtcResult PtcSession::run(const qjs::RunSpec &spec, const qjs::Limits &limits,
                          const qjs::CancelToken *cancel) {
    const string_view chunk_name =
        string_view(spec.chunk_name.data() != nullptr ? spec.chunk_name.data() : "",
                    spec.chunk_name.size());
    const string_view default_chunk =
        (spec.language == qjs::Language::typescript) ? "script.ts" : "script.js";
    const kimix::string chunk = sanitize_session_chunk(chunk_name, default_chunk);

    if (cancel != nullptr && cancel->cancelled()) {
        return make_session_result(qjs::Status::cancelled, chunk, "the host cancelled this run");
    }

    if (spec.language == qjs::Language::javascript) {
        /* JavaScript never invokes the TypeScript checker. */
        qjs::RunSpec js_spec = spec;
        js_spec.language = qjs::Language::javascript;
        PtcResult out;
        out.run = _supervisor.run(js_spec, _toolset.specs(), limits, _toolset.dispatcher(),
                                  cancel);
        return out;
    }

    /* ---- TypeScript: mandatory check -> strip -> worker ---------------- */
    PtcResult out;
    kimix::Clock typecheck_clock;

    qjs::TsCheckResult pre;
    if (!qjs::precheck_typescript_source(spec.source, chunk_name, limits.max_source_bytes,
                                         pre)) {
        out.typecheck_ms = typecheck_clock.toc();
        out.typecheck_diagnostics = pre.diagnostics.size();
        out.run.status = qjs::Status::typecheck;
        out.run.message = typecheck_failure_message(pre, chunk_name);
        return out;
    }

    if (_config.checker == nullptr) {
        /* Fail closed: no checker means TypeScript cannot be checked, so it
         * must not run.  No worker is acquired or spawned. */
        out.typecheck_ms = typecheck_clock.toc();
        out.run.status = qjs::Status::typecheck;
        out.run.message.assign("TYPECHECK: checker unavailable");
        return out;
    }

    qjs::TsCheckRequest req;
    req.mode = spec.mode;
    req.source = spec.source;
    req.chunk_name = chunk_name;
    req.tools_declaration = ptc_session_sv_of(_toolset.tools_declaration());
    req.max_source_bytes = limits.max_source_bytes;
    req.timeout_ms = _config.typecheck_timeout_ms;
    req.max_diagnostics = _config.typecheck_max_diagnostics;
    req.max_output_bytes = _config.typecheck_max_output_bytes;
    req.cancel = cancel;

    qjs::TsCheckResult chk = _config.checker->check(req);
    out.typecheck_ms = typecheck_clock.toc();
    out.typecheck_diagnostics = chk.diagnostics.size();

    if (chk.cancelled || (cancel != nullptr && cancel->cancelled())) {
        out.run.status = qjs::Status::cancelled;
        out.run.message =
            compose_session_message(chunk, qjs::Status::cancelled, "the host cancelled this run");
        return out;
    }
    if (!chk.ok || !chk.checker_available || chk.timed_out) {
        out.run.status = qjs::Status::typecheck;
        out.run.message = typecheck_failure_message(chk, chunk_name);
        return out;
    }

    out.typechecked = true;

    kimix::Clock strip_clock;
    qjs::TsStripOptions strip_opts;
    strip_opts.mode = spec.mode;
    strip_opts.chunk_name = chunk_name;
    strip_opts.max_source_bytes = limits.max_source_bytes;
    qjs::TsStripResult stripped = qjs::strip_typescript(spec.source, strip_opts);
    out.strip_ms = strip_clock.toc();
    if (!stripped.ok) {
        out.run.status = stripped.error.status;
        out.run.message = stripped.error.message;
        return out;
    }

    qjs::RunSpec js_spec;
    js_spec.language = qjs::Language::javascript;
    js_spec.mode = spec.mode;
    js_spec.source = ptc_session_sv_of(stripped.js);
    js_spec.chunk_name = chunk_name;
    out.run = _supervisor.run(js_spec, _toolset.specs(), limits, _toolset.dispatcher(), cancel);
    return out;
}

/* ---- output envelope ----------------------------------------------------- */

kimix::string format_ptc_tool_output(const PtcResult &res) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(&kimix::llm::kYYJsonAlcMi);
    if (doc == nullptr) {
        return kimix::string("{}");
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    if (root == nullptr) {
        yyjson_mut_doc_free(doc);
        return kimix::string("{}");
    }
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_obj_add_bool(doc, root, "ok", res.ok());
    kimix::llm::add_json_str(doc, root, "status",
                             string_view(qjs::status_name(res.run.status)));
    kimix::llm::add_json_str(doc, root, "message", ptc_session_sv_of(res.run.message));

    yyjson_mut_val *value_val = nullptr;
    switch (res.run.value.kind) {
    case qjs::Value::Kind::null:
        value_val = yyjson_mut_null(doc);
        break;
    case qjs::Value::Kind::boolean:
        value_val = yyjson_mut_bool(doc, res.run.value.b);
        break;
    case qjs::Value::Kind::number:
        value_val = std::isfinite(res.run.value.d) ? yyjson_mut_real(doc, res.run.value.d)
                                                   : yyjson_mut_null(doc);
        break;
    case qjs::Value::Kind::string: {
        const string_view s = ptc_session_sv_of(res.run.value.s);
        kimix::string fixed;
        const char *data = s.data() != nullptr ? s.data() : "";
        size_t len = s.size();
        if (!qjs::detail::is_valid_utf8(s)) {
            fixed = kimix::llm::utf8_sanitize(s);
            data = fixed.data();
            len = fixed.size();
        }
        value_val = yyjson_mut_strncpy(doc, data, len);
        break;
    }
    case qjs::Value::Kind::json: {
        const string_view text = ptc_session_sv_of(res.run.value.s);
        yyjson_doc *parsed = nullptr;
        if (ptc_session_parse_json_doc(text, parsed)) {
            value_val = yyjson_val_mut_copy(doc, yyjson_doc_get_root(parsed));
            yyjson_doc_free(parsed);
        }
        break;
    }
    }
    if (value_val == nullptr) {
        value_val = yyjson_mut_null(doc);
    }
    yyjson_mut_obj_add_val(doc, root, "value", value_val);

    kimix::llm::add_json_str(doc, root, "output", ptc_session_sv_of(res.run.output));

    yyjson_mut_val *stats = yyjson_mut_obj(doc);
    if (stats == nullptr) {
        yyjson_mut_doc_free(doc);
        return kimix::string("{}");
    }
    yyjson_mut_obj_add_uint(doc, stats, "memory_peak", res.run.stats.memory_peak);
    yyjson_mut_obj_add_uint(doc, stats, "memory_leaked", res.run.stats.memory_leaked);
    yyjson_mut_obj_add_uint(doc, stats, "host_calls", res.run.stats.host_calls);
    yyjson_mut_obj_add_uint(doc, stats, "microtasks", res.run.stats.microtasks);
    yyjson_mut_obj_add_real(doc, stats, "js_ms", res.run.stats.js_ms);
    yyjson_mut_obj_add_real(doc, stats, "wall_ms", res.run.stats.wall_ms);
    yyjson_mut_obj_add_bool(doc, stats, "typechecked", res.typechecked);
    yyjson_mut_obj_add_real(doc, stats, "typecheck_ms", res.typecheck_ms);
    yyjson_mut_obj_add_uint(doc, stats, "typecheck_diagnostics", res.typecheck_diagnostics);
    yyjson_mut_obj_add_real(doc, stats, "strip_ms", res.strip_ms);
    yyjson_mut_obj_add_val(doc, root, "stats", stats);

    kimix::string write_error;
    kimix::string out = kimix::llm::write_json_doc(doc, write_error);
    if (out.empty()) {
        return kimix::string("{}");
    }
    return out;
}

} // namespace kimix::ptc
