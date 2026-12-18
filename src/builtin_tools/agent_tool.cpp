// agent_tool.cpp - C++ port of the kimi-agent sub-agent tools (see
// agent_tool.h for the reference line map).
//
// Unity-build rules: every TU-local helper lives in this file's own named
// namespace (src_builtin_tools_agent_tool, unique per translation unit) inside
// kimix::builtin_tools::agents and carries the `ag_` prefix. Anonymous
// namespaces are forbidden here — they collide when TUs are unity-merged.
#include "builtin_tools/agent_tool.h"
#include <runtime/fs/atomic_file.h>
#include <runtime/fs/fs_types.h>
#include <runtime/fs/keyed_lock.h>
#include <runtime/fs/path_key.h>

#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <core/clock.h>
#include <core/fiber.h> // schedule_background: the background run is a fiber

#include "builtin_tools/tool_registry.h"
#include "builtin_tools/utf8_util.h"

namespace kimix::builtin_tools::agents {

namespace src_builtin_tools_agent_tool {

  // ---------------------------------------------------------------------------
  // Small utilities (ag_ prefix - unity build safety)
  // ---------------------------------------------------------------------------

  // Fast-math-immune finite test: the GCC release build passes -ffast-math
  // (xmake optimize=aggressive), under which std::isfinite() folds to true.
  // Inf and NaN both have the IEEE-754 exponent bits all set; the bit test
  // cannot be optimized away.
  bool ag_is_finite(double v) noexcept {
      uint64_t bits = 0;
      static_assert(sizeof(bits) == sizeof(v), "double must be 64-bit");
      std::memcpy(&bits, &v, sizeof(v));
      return (bits & 0x7FF0000000000000ULL) != 0x7FF0000000000000ULL;
  }

  const char *ag_status_string(tool_status status) noexcept {
    switch (status) {
    case tool_status::ok:
        return "ok";
    case tool_status::invalid_input:
        return "invalid_input";
    case tool_status::not_found:
        return "not_found";
    case tool_status::no_change:
        return "no_change";
    case tool_status::ambiguous:
        return "ambiguous";
    case tool_status::blocked:
        return "blocked";
    case tool_status::too_large:
        return "too_large";
    case tool_status::unsupported:
        return "unsupported";
    case tool_status::external_library:
        return "external_library";
    }
    return "unknown";
}

double ag_wall_clock() {
    return std::chrono::duration<double>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// str(uuid.uuid4()) - 8-4-4-4-12 lowercase hex with the version/variant bits
// of a v4 uuid. Seeded from the monotonic clock, the address of a local and a
// process-wide counter: good enough for session ids, which only have to be
// unique inside one process tree.
kimix::string ag_new_session_id() {
    static std::atomic<uint64_t> counter{0};
    const uint64_t seq = counter.fetch_add(1) + 1;
    const uint64_t tick = static_cast<uint64_t>(kimix::Clock::now_ms());
    const uint64_t addr =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&counter));
    uint8_t bytes[16];
    uint64_t a = tick ^ (seq * 0x9E3779B97F4A7C15ull);
    uint64_t b = addr ^ (seq * 0xC2B2AE3D27D4EB4Full) ^ (tick << 7);
    // A tiny xorshift-multiply mix so neighbouring ids differ in every group.
    auto mix = [](uint64_t &x) {
        x ^= x >> 30;
        x *= 0xBF58476D1CE4E5B9ull;
        x ^= x >> 27;
        x *= 0x94D049BB133111EBull;
        x ^= x >> 31;
    };
    mix(a);
    mix(b);
    for (int i = 0; i < 8; ++i) {
        bytes[i] = static_cast<uint8_t>((a >> (8 * i)) & 0xFF);
        bytes[8 + i] = static_cast<uint8_t>((b >> (8 * i)) & 0xFF);
    }
    bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0F) | 0x40); // version 4
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3F) | 0x80); // variant
    static const char *kHex = "0123456789abcdef";
    kimix::string out;
    out.reserve(36);
    for (int i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            out.push_back('-');
        }
        out.push_back(kHex[(bytes[i] >> 4) & 0x0F]);
        out.push_back(kHex[bytes[i] & 0x0F]);
    }
    return out;
}

// Minimal JSON string escaping (orjson escapes exactly these).
void ag_json_escape(kimix::string_view text, kimix::string &out) {
    out.push_back('"');
    for (const char c : text) {
        switch (c) {
        case '"':
            out.append("\\\"");
            break;
        case '\\':
            out.append("\\\\");
            break;
        case '\n':
            out.append("\\n");
            break;
        case '\r':
            out.append("\\r");
            break;
        case '\t':
            out.append("\\t");
            break;
        case '\b':
            out.append("\\b"); // orjson uses the short escape for 0x08
            break;
        case '\f':
            out.append("\\f"); // ... and for 0x0c
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x",
                              static_cast<unsigned>(static_cast<unsigned char>(c)));
                out.append(buf);
            } else {
                out.push_back(c);
            }
        }
    }
    out.push_back('"');
}

// Split a finite double into its shortest round-trip decimal digits plus the
// decimal exponent of the leading digit: value == 0.<digits> * 10^dec_exp.
// `std::to_chars` (general, shortest) already performs the round-trip
// minimisation; this only re-lays the digits out.
struct ag_decimal {
    bool negative = false;
    kimix::string digits; // no leading zeros ("0" for zero)
    int32_t dec_exp = 1;
};

bool ag_shortest_decimal(double value, ag_decimal &out) {
    char buf[64];
    const std::to_chars_result res =
        std::to_chars(buf, buf + sizeof(buf), value);
    if (res.ec != std::errc()) {
        return false;
    }
    kimix::string_view text(buf, static_cast<size_t>(res.ptr - buf));
    out = ag_decimal{};
    if (!text.empty() && text.front() == '-') {
        out.negative = true;
        text.remove_prefix(1);
    }
    // int_exp: the exponent applied to the digit string when it is read as
    // d[0].d[1]... (i.e. value == d[0].d[1..] * 10^int_exp).
    int32_t int_exp = 0;
    const size_t epos = text.find('e');
    if (epos != kimix::string_view::npos) {
        const kimix::string_view exp_text = text.substr(epos + 1);
        text = text.substr(0, epos);
        int32_t sign = 1;
        size_t i = 0;
        if (!exp_text.empty() && (exp_text[0] == '+' || exp_text[0] == '-')) {
            if (exp_text[0] == '-') {
                sign = -1;
            }
            i = 1;
        }
        int32_t magnitude = 0;
        for (; i < exp_text.size(); ++i) {
            magnitude = magnitude * 10 + (exp_text[i] - '0');
        }
        int_exp = sign * magnitude;
    }
    kimix::string digits;
    digits.reserve(text.size());
    int32_t point = -1; // index of the '.' inside text, -1 when absent
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '.') {
            point = static_cast<int32_t>(i);
            continue;
        }
        digits.push_back(text[i]);
    }
    if (digits.empty()) {
        return false;
    }
    // Drop leading zeros so the digit string starts at the first significant
    // digit; the exponent has to move with it.
    size_t lead = 0;
    while (lead + 1 < digits.size() && digits[lead] == '0') {
        ++lead;
    }
    out.digits = digits.substr(lead);
    const int32_t leading_zeros = static_cast<int32_t>(lead);
    // value == 0.<out.digits> * 10^dec_exp
    if (point >= 0) {
        out.dec_exp = point - leading_zeros + int_exp;
    } else {
        out.dec_exp = static_cast<int32_t>(digits.size()) - leading_zeros +
                      int_exp;
    }
    return true;
}

// Plain "ddd.ddd" rendering (always at least one fractional digit).
kimix::string ag_plain_decimal(const ag_decimal &d) {
    kimix::string out;
    if (d.negative) {
        out.push_back('-');
    }
    const int32_t exp = d.dec_exp;
    const int32_t len = static_cast<int32_t>(d.digits.size());
    if (exp <= 0) {
        out.append("0.");
        for (int32_t i = 0; i < -exp; ++i) {
            out.push_back('0');
        }
        out += d.digits;
    } else if (exp >= len) {
        out += d.digits;
        for (int32_t i = len; i < exp; ++i) {
            out.push_back('0');
        }
        out.append(".0");
    } else {
        out.append(d.digits.data(), static_cast<size_t>(exp));
        out.push_back('.');
        out.append(d.digits.data() + exp,
                   static_cast<size_t>(len - exp));
    }
    return out;
}

// Scientific rendering: `pad` == 0 keeps the exponent unpadded (orjson:
// "1e-6"), `pad` == 2 pads it to two digits (Python repr: "1e-05").
kimix::string ag_scientific_decimal(const ag_decimal &d, int32_t pad) {
    kimix::string out;
    if (d.negative) {
        out.push_back('-');
    }
    out.push_back(d.digits.front());
    if (d.digits.size() > 1) {
        out.push_back('.');
        out.append(d.digits.data() + 1, d.digits.size() - 1);
    }
    out.push_back('e');
    const int32_t exponent = d.dec_exp - 1;
    if (exponent < 0) {
        out.push_back('-');
    } else {
        out.push_back('+');
    }
    kimix::string mag = kimix::format("{}", exponent < 0 ? -exponent : exponent);
    for (int32_t i = static_cast<int32_t>(mag.size()); i < pad; ++i) {
        out.push_back('0');
    }
    out += mag;
    return out;
}

// orjson.dumps(float) / orjson OPT_INDENT_2 rendering: shortest round-trip
// decimal, plain notation while the decimal exponent stays in [-4, 16],
// scientific outside it (unpadded exponent, "+" for positive exponents), and
// always at least one fractional digit. Non-finite values serialize as null.
kimix::string ag_json_number(double value) {
    if (!ag_is_finite(value)) {
        return "null"; // orjson writes null for inf/nan
    }
    ag_decimal d;
    if (!ag_shortest_decimal(value, d)) {
        return kimix::format("{}", value);
    }
    if (d.dec_exp >= -4 && d.dec_exp <= 16) {
        return ag_plain_decimal(d);
    }
    return ag_scientific_decimal(d, 0);
}

// Python's str(float) / repr(float): same shortest digits, but the plain range
// is [-3, 16] and the exponent is padded to two digits. Used where the port
// stringifies a numeric tool argument (kosong's _coerce_value).
kimix::string ag_python_number(double value) {
    if (!ag_is_finite(value)) {
        return value < 0 ? kimix::string("-inf") : kimix::string("inf");
    }
    ag_decimal d;
    if (!ag_shortest_decimal(value, d)) {
        return kimix::format("{}", value);
    }
    if (d.dec_exp >= -3 && d.dec_exp <= 16) {
        return ag_plain_decimal(d);
    }
    return ag_scientific_decimal(d, 2);
}

void ag_indent(kimix::string &out, int32_t depth) {
    for (int32_t i = 0; i < depth; ++i) {
        out.append("  ");
    }
}

// orjson.dumps(value, option=OPT_INDENT_2) for one ValueElement.
void ag_pretty_value(const ValueElement &v, int32_t depth, kimix::string &out);

void ag_pretty_object(const ToolParams &obj, int32_t depth, kimix::string &out) {
    if (obj.values.empty()) {
        out.append("{}");
        return;
    }
    out.append("{\n");
    // Deterministic key order: sorted, so the rendering is reproducible.
    kimix::vector<kimix::string> keys;
    keys.reserve(obj.values.size());
    for (const auto &kv : obj.values) {
        keys.push_back(kv.first);
    }
    kimix::sort(keys.begin(), keys.end());
    for (size_t i = 0; i < keys.size(); ++i) {
        ag_indent(out, depth + 1);
        ag_json_escape(keys[i], out);
        out.append(": ");
        const ValueElement *child = obj.get(keys[i]);
        if (child != nullptr) {
            ag_pretty_value(*child, depth + 1, out);
        } else {
            out.append("null");
        }
        if (i + 1 < keys.size()) {
            out.push_back(',');
        }
        out.push_back('\n');
    }
    ag_indent(out, depth);
    out.push_back('}');
}

void ag_pretty_value(const ValueElement &v, int32_t depth, kimix::string &out) {
    if (v.is_null()) {
        out.append("null");
        return;
    }
    if (v.is_bool()) {
        out.append(v.as_bool() ? "true" : "false");
        return;
    }
    if (v.is_int()) {
        out += kimix::format("{}", v.as_int());
        return;
    }
    if (v.is_uint()) {
        out += kimix::format("{}", v.as_uint());
        return;
    }
    if (v.is_real()) {
        out += ag_json_number(v.as_real());
        return;
    }
    if (v.is_string()) {
        ag_json_escape(v.as_string(), out);
        return;
    }
    if (v.is_array()) {
        const ValueElement::Array &arr = v.as_array();
        if (arr.empty()) {
            out.append("[]");
            return;
        }
        out.append("[\n");
        for (size_t i = 0; i < arr.size(); ++i) {
            ag_indent(out, depth + 1);
            ag_pretty_value(arr[i], depth + 1, out);
            if (i + 1 < arr.size()) {
                out.push_back(',');
            }
            out.push_back('\n');
        }
        ag_indent(out, depth);
        out.push_back(']');
        return;
    }
    const ToolParams *obj = v.as_object();
    if (obj == nullptr) {
        out.append("null");
        return;
    }
    ag_pretty_object(*obj, depth, out);
}

// Default file readers/writers used when the host does not inject any.
bool ag_default_read_file(kimix::string_view path, kimix::string &out) {
    std::FILE *f = std::fopen(kimix::string(path).c_str(), "rb");
    if (f == nullptr) {
        return false;
    }
    out.clear();
    char buf[65536];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        out.append(buf, n);
    }
    std::fclose(f);
    return true;
}

// Save `text` under .kimix_cache/tmp_<pid>/ (common.py _create_script_file).
kimix::string ag_default_save_prompt(kimix::string_view text,
                                     kimix::string_view ext) {
    namespace fs = kimix::filesystem;
    std::error_code ec;
    const fs::path dir = fs::path(".kimix_cache") /
                         kimix::format("tmp_{}", static_cast<int64_t>(
                                                     ag_wall_clock() * 1000.0));
    fs::create_directories(dir, ec);
    static std::atomic<uint64_t> index{0};
    const uint64_t n = index.fetch_add(1);
    kimix::string name = kimix::format("{}.{}", n, ext);
    const fs::path full = dir / fs::path(name);
    kimix::runtime::fs::keyed_lock_guard prompt_lock(
        kimix::runtime::fs::view_of(kimix::runtime::fs::canonical_key_path(full)));
    const kimix::runtime::fs::fs_result sw =
        kimix::runtime::fs::atomic_write_bytes_path(
            full,
            kimix::span<const std::byte>(
                reinterpret_cast<const std::byte *>(text.data()), text.size()),
            true);
    if (!sw.ok()) {
        return {};
    }
    kimix::string out = kimix::to_string(full);
    for (char &c : out) {
        if (c == '\\') {
            c = '/';
        }
    }
    return out;
}

// Portable absolute-path test. std::filesystem::path::is_absolute() answers
// false for "/abs/path" on Windows (no root name), which would send an
// absolute @path reference through the base_dir join - so the shape is tested
// directly instead (POSIX leading separator, or a Windows drive prefix).
bool ag_is_absolute(kimix::string_view path) {
    if (path.empty()) {
        return false;
    }
    if (path.front() == '/' || path.front() == '\\') {
        return true;
    }
    if (path.size() >= 2 && path[1] == ':') {
        const char c = path[0];
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    }
    return false;
}

// Join a base directory and a relative path (Python `base / path`). Forward
// slashes are used on every platform: Win32 accepts them, and it keeps the
// result byte-stable for the injected-reader tests.
kimix::string ag_join(kimix::string_view base, kimix::string_view rel) {
    if (base.empty()) {
        return kimix::string(rel);
    }
    kimix::string out(base);
    const char last = out.back();
    if (last != '/' && last != '\\') {
        out += '/';
    }
    out.append(rel.data(), rel.size());
    return out;
}

void ag_error(ToolParams &result, tool_status status, kimix::string_view message,
              kimix::string_view output, kimix::string_view brief) {
    result.values["ok"] = ValueElement::make_bool(false);
    result.values["status"] =
        ValueElement::make_string(kimix::string(ag_status_string(status)));
    result.values["message"] = ValueElement::make_string(kimix::string(message));
    result.values["output"] = ValueElement::make_string(kimix::string(output));
    result.values["brief"] = ValueElement::make_string(kimix::string(brief));
}

void ag_ok(ToolParams &result, kimix::string_view message,
           kimix::string_view output, kimix::string_view brief) {
    result.values["ok"] = ValueElement::make_bool(true);
    result.values["status"] = ValueElement::make_string(kimix::string("ok"));
    result.values["message"] = ValueElement::make_string(kimix::string(message));
    result.values["output"] = ValueElement::make_string(kimix::string(output));
    result.values["brief"] = ValueElement::make_string(kimix::string(brief));
}

// Agent._build_extras (701-724).
void ag_build_extras(ToolParams &result, kimix::string_view session_id,
                     kimix::string_view status, size_t turn_count,
                     kimix::string_view question, bool has_question,
                     bool return_history, kimix::string_view history_format,
                     kimix::span<const conversation_turn> turns) {
    kimix::shared_ptr<ToolParams> extras(new ToolParams());
    extras->values["session_id"] =
        ValueElement::make_string(kimix::string(session_id));
    extras->values["status"] = ValueElement::make_string(kimix::string(status));
    extras->values["turn_count"] =
        ValueElement::make_int(static_cast<int64_t>(turn_count));
    if (has_question) {
        extras->values["question"] =
            ValueElement::make_string(kimix::string(question));
    }
    if (return_history) {
        if (history_format == "json") {
            ValueElement::Array arr;
            arr.reserve(turns.size());
            for (const conversation_turn &t : turns) {
                arr.push_back(turn_to_value(t));
            }
            extras->values["conversation_history"] =
                ValueElement::make_array(std::move(arr));
        } else if (history_format == "markdown") {
            extras->values["conversation_history"] =
                ValueElement::make_string(format_history_markdown(turns));
        } else if (history_format == "summary") {
            extras->values["conversation_history"] =
                ValueElement::make_string(format_history_summary(turns));
        } else {
            extras->values["conversation_history"] =
                ValueElement::make_array(ValueElement::Array{});
        }
    }
    result.values["extras"] = ValueElement::make_object(std::move(extras));
}

// Resolve the effective work dir for prompt/@path resolution.
kimix::string ag_work_dir(const kimix::builtin_tools::Session *session) {
    if (session != nullptr && !session->work_dir.empty()) {
        return session->work_dir;
    }
    return ".";
}

} // namespace src_builtin_tools_agent_tool
using namespace src_builtin_tools_agent_tool;

// ---------------------------------------------------------------------------
// agent_registry
// ---------------------------------------------------------------------------

agent_registry::~agent_registry() {
    // Cancel every live run, then wait for each fiber outside the lock (a run
    // may still be inside runner(); its final section takes _mutex before
    // signalling done, so waiting under the lock would deadlock). The done
    // handles are copied under the lock: the slots die with this destructor,
    // and a copied handle keeps the shared event state alive until the wait
    // returns, however the slots are destroyed meanwhile.
    kimix::vector<kimix::fiber::event> dones;
    {
        std::lock_guard<kimix::spin_mutex> g(_mutex);
        dones.reserve(_slots.size());
        for (auto &kv : _slots) {
            if (kv.second.run != nullptr) {
                kv.second.run->cancel.store(true);
                dones.push_back(kv.second.run->done);
            }
        }
    }
    for (kimix::fiber::event &done : dones) {
        done.wait();
    }
}

agent_registry::slot *
agent_registry::find_locked(kimix::string_view session_id) {
    const auto it = _slots.find(kimix::string(session_id));
    return (it == _slots.end()) ? nullptr : const_cast<slot *>(&it->second);
}

const agent_registry::slot *
agent_registry::find_locked(kimix::string_view session_id) const {
    const auto it = _slots.find(kimix::string(session_id));
    return (it == _slots.end()) ? nullptr : &it->second;
}

double agent_registry::clock_now() const {
    return now_seconds();
}

double agent_registry::now_seconds() const {
    if (now) {
        return now();
    }
    return ag_wall_clock();
}

const agent_entry *agent_registry::get(kimix::string_view session_id) const {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    const slot *s = find_locked(session_id);
    return (s == nullptr) ? nullptr : s->entry.get();
}

agent_entry *agent_registry::get(kimix::string_view session_id) {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    slot *s = find_locked(session_id);
    return (s == nullptr) ? nullptr : s->entry.get();
}

void agent_registry::put(agent_entry entry) {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    const kimix::string id = entry.session_id;
    slot *existing = find_locked(id);
    if (existing != nullptr) {
        existing->entry = kimix::unique_ptr<agent_entry>(
            new agent_entry(std::move(entry)));
        return;
    }
    slot fresh;
    fresh.entry =
        kimix::unique_ptr<agent_entry>(new agent_entry(std::move(entry)));
    _slots.emplace(id, std::move(fresh));
    _order.push_back(id);
}

bool agent_registry::close(kimix::string_view session_id) {
    const kimix::string id(session_id);
    kimix::fiber::event done;
    bool have_run = false;
    {
        std::lock_guard<kimix::spin_mutex> g(_mutex);
        slot *s = find_locked(id);
        if (s == nullptr) {
            return false;
        }
        if (s->run != nullptr) {
            s->run->cancel.store(true);
            // Copy the completion handle only: the agent_run object must stay
            // in the slot while the fiber lives, because the fiber
            // dereferences it (req.cancel, finished) until it signals done.
            done = s->run->done;
            have_run = true;
        }
    }
    // Wait AFTER releasing the lock. A real runner polls the steer queue
    // (drain_steer) between steps, so waiting while holding the lock
    // deadlocks the fiber against this thread (found by the old new_tools_e2e
    // demo: interrupt_agent froze forever the moment close() joined under _mutex).
    if (have_run) {
        done.wait();
    }
    {
        std::lock_guard<kimix::spin_mutex> g(_mutex);
        slot *s = find_locked(id);
        if (s == nullptr) {
            return true; // evicted while we were joining
        }
        if (s->run != nullptr) {
            // Park the settled result so join_run()/run_finished() can still
            // report the outcome (e.g. the cancelled flag) after the session
            // bookkeeping is dropped. Cleared by join_run/clear_run. A run
            // that already settled keeps noticed=false: the outcome has not
            // reached the parent's settle-notice queue yet (drain only runs
            // at the next soul turn start) - take_unnoticed_finished()
            // delivers it there. A still-running run stores its outcome only
            // after cancel+join above, so the same flag applies.
            _finished[id] =
                finished_record{std::move(s->run->result), /*noticed=*/false};
        }
        _slots.erase(id);
        for (size_t i = 0; i < _order.size(); ++i) {
            if (_order[i] == id) {
                _order.erase(_order.begin() + static_cast<ptrdiff_t>(i));
                break;
            }
        }
        _live_sessions.erase(id);
    }
    return true;
}

kimix::vector<agent_list_item> agent_registry::list_active() const {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    kimix::vector<agent_list_item> out;
    out.reserve(_order.size());
    for (const kimix::string &id : _order) {
        const slot *s = find_locked(id);
        if (s == nullptr || s->entry == nullptr || !s->entry->is_active) {
            continue;
        }
        const agent_entry &e = *s->entry;
        agent_list_item item;
        item.session_id = e.session_id;
        item.created_at = e.created_at;
        item.last_accessed = e.last_accessed;
        item.total_turns = e.total_turns;
        item.state = e.state;
        item.is_active = e.is_active;
        out.push_back(std::move(item));
    }
    return out;
}

size_t agent_registry::size() const {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    return _slots.size();
}

kimix::vector<kimix::string> agent_registry::evict_lru_if_needed() {
    kimix::vector<kimix::string> evicted;
    while (true) {
        kimix::string lru_id;
        {
            std::lock_guard<kimix::spin_mutex> g(_mutex);
            if (static_cast<int32_t>(_slots.size()) < k_max_sessions) {
                break;
            }
            double oldest = 0.0;
            for (const auto &kv : _slots) {
                if (kv.second.entry == nullptr) {
                    continue;
                }
                const double accessed = kv.second.entry->last_accessed;
                if (lru_id.empty() || accessed < oldest) {
                    oldest = accessed;
                    lru_id = kv.first;
                }
            }
            if (lru_id.empty()) {
                break;
            }
            slot *s = find_locked(lru_id);
            if (s != nullptr && s->entry != nullptr) {
                s->entry->is_active = false;
            }
        }
        // close() re-locks; call it outside the scope above.
        close(lru_id);
        evicted.push_back(lru_id);
    }
    return evicted;
}

void agent_registry::register_session(kimix::string_view session_id) {
    if (session_id.empty()) {
        return;
    }
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    _live_sessions.emplace(kimix::string(session_id));
}

void agent_registry::unregister_session(kimix::string_view session_id) {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    _live_sessions.erase(kimix::string(session_id));
}

bool agent_registry::has_session(kimix::string_view session_id) const {
    if (session_id.empty()) {
        return false;
    }
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    return _live_sessions.find(kimix::string(session_id)) != _live_sessions.end();
}

void agent_registry::queue_pending_message(kimix::string_view target_id,
                                           kimix::string_view message) {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    kimix::vector<kimix::string> &pending =
        _pending[kimix::string(target_id)];
    if (pending.size() >= k_max_pending_messages) {
        return;
    }
    pending.emplace_back(message);
}

kimix::vector<kimix::string>
agent_registry::drain_pending_messages(kimix::string_view session_id) {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    const auto it = _pending.find(kimix::string(session_id));
    if (it == _pending.end()) {
        return {};
    }
    kimix::vector<kimix::string> out = std::move(it->second);
    _pending.erase(it);
    return out;
}

size_t agent_registry::pending_message_count(
    kimix::string_view session_id) const {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    const auto it = _pending.find(kimix::string(session_id));
    return (it == _pending.end()) ? 0 : it->second.size();
}

bool agent_registry::start_background(kimix::string_view session_id,
                                      const subagent_request &request) {
    if (!runner) {
        return false;
    }
    const kimix::string id(session_id);
    // A previous run of this session may still be in flight, and that drain is
    // LAZY (soul turn starts / job_output) - a `subagent(session_id=...)`
    // resume dispatched mid-turn therefore used to race the old run. The old
    // run also dereferences its agent_run until it exits (its final
    // `run->finished.store(true)`), so the resume must wait for the old run's
    // completion event before the run object is replaced. The event handle is
    // copied out under the lock: the slot may legally be erased (close(),
    // eviction) while we wait, and the copy keeps the shared event state alive
    // even if the agent_run object itself is freed meanwhile.
    kimix::fiber::event stale_done;
    bool have_stale = false;
    {
        std::lock_guard<kimix::spin_mutex> g(_mutex);
        slot *s = find_locked(id);
        if (s == nullptr) {
            return false;
        }
        if (s->run != nullptr) {
            stale_done = s->run->done;
            have_stale = true;
        }
    }
    // Wait AFTER releasing the lock (the old run's final section takes _mutex
    // and a live runner polls drain_steer - close() learned the same lesson).
    // A still-running previous run settles first: the resume waits for it
    // instead of racing it.
    if (have_stale) {
        stale_done.wait();
    }
    agent_run *run = nullptr;
    {
        std::lock_guard<kimix::spin_mutex> g(_mutex);
        slot *s = find_locked(id);
        if (s == nullptr) {
            // The slot was closed/evicted while we waited for the stale run
            // (drain_settled_runs applies the old run's close choice): there
            // is no session left to attach the new run to.
            return false;
        }
        // The stale run has signalled done, so replacing the run object is safe.
        // Its result is superseded by the new one - run_finished/join_run
        // must observe the NEW run, never a stale settled one.
        s->run = kimix::unique_ptr<agent_run>(new agent_run());
        s->run->prompt = request.prompt;
        s->run->started_at = now_seconds();
        s->run->close_requested = request.close_session;
        run = s->run.get();
    }
    subagent_request req = request;
    req.session_id = id;
    req.background = true;
    req.cancel = &run->cancel;
    subagent_runner active = runner;
    // Fire-and-forget on a fiber: schedule_background lands the run on the
    // caller's pool, or on the process-wide shared pool when the caller is a
    // foreign thread - either way tools that fan out over the ambient pool
    // (the grep engine never creates a scheduler itself) run in parallel here
    // too. `done` (copied: a handle, shares the run's event) is signalled as
    // the VERY LAST action, after `finished`, so a waiter that observed the
    // signal sees the whole result store and never touches the run again.
    kimix::fiber::event done = run->done;
    kimix::fiber::schedule_background(
        [this, id, req, active, run, done]() mutable noexcept {
            // No exceptions (kimix_enable_exception=false): the sub-agent
            // runner must report failures through subagent_run_result::ok /
            // ::error (subagent_runner is a no-throw callable now); the
            // former try/catch -> outcome.ok = false boundary is gone.
            subagent_run_result outcome = active(req);
            {
                std::lock_guard<kimix::spin_mutex> g(_mutex);
                slot *s = find_locked(id);
                if (s != nullptr && s->run.get() == run) {
                    s->run->result = std::move(outcome);
                }
            }
            run->finished.store(true);
            done.signal();
        });
    return true;
}

bool agent_registry::is_running(kimix::string_view session_id) const {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    const slot *s = find_locked(session_id);
    if (s == nullptr || s->run == nullptr) {
        return false;
    }
    return !s->run->finished.load();
}

bool agent_registry::push_steer(kimix::string_view session_id,
                                kimix::string_view message) {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    slot *s = find_locked(session_id);
    if (s == nullptr || s->run == nullptr || s->run->finished.load()) {
        return false;
    }
    s->steer.emplace_back(message);
    return true;
}

kimix::vector<kimix::string>
agent_registry::drain_steer(kimix::string_view session_id) {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    slot *s = find_locked(session_id);
    if (s == nullptr) {
        return {};
    }
    kimix::vector<kimix::string> out = std::move(s->steer);
    s->steer.clear();
    return out;
}

bool agent_registry::request_cancel(kimix::string_view session_id) {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    slot *s = find_locked(session_id);
    if (s == nullptr || s->run == nullptr) {
        return false;
    }
    s->run->cancel.store(true);
    return true;
}

bool agent_registry::join_run(kimix::string_view session_id,
                              subagent_run_result &out) {
    const kimix::string id(session_id);
    agent_run *run = nullptr;
    kimix::fiber::event done_copy;
    {
        std::lock_guard<kimix::spin_mutex> g(_mutex);
        slot *s = find_locked(id);
        if (s == nullptr || s->run == nullptr) {
            // No live run: close() may have parked the settled result here
            // (interrupt_agent closes the session before anyone joins).
            const auto it = _finished.find(id);
            if (it == _finished.end()) {
                return false;
            }
            out = std::move(it->second.result);
            _finished.erase(it);
            return true;
        }
        run = s->run.get();
        done_copy = run->done;
    }
    // The fiber calls back into the registry (find_locked, drain_steer),
    // which needs the mutex - so wait WITHOUT holding it.
    done_copy.wait();
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    out = std::move(run->result);
    return true;
}

bool agent_registry::run_finished(kimix::string_view session_id) const {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    const slot *s = find_locked(session_id);
    if (s != nullptr && s->run != nullptr && s->run->finished.load()) {
        return true;
    }
    return _finished.find(kimix::string(session_id)) != _finished.end();
}

void agent_registry::clear_run(kimix::string_view session_id) {
    const kimix::string id(session_id);
    kimix::fiber::event done;
    bool have_run = false;
    {
        std::lock_guard<kimix::spin_mutex> g(_mutex);
        _finished.erase(id);
        slot *s = find_locked(id);
        if (s != nullptr && s->run != nullptr) {
            done = s->run->done;
            have_run = true;
        }
    }
    // Wait outside the lock: the run's final section takes _mutex before
    // signalling (joining under the lock is the deadlock close() documented).
    if (have_run) {
        done.wait();
    }
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    slot *s = find_locked(id);
    if (s != nullptr && s->run != nullptr) {
        s->run.reset();
    }
}

kimix::vector<settled_run> agent_registry::drain_settled_runs() {
    // Collect under the lock; wait outside it (close()'s deadlock lesson: a
    // runner polls the steer queue and must never be joined while this thread
    // holds _mutex).
    kimix::vector<settled_run> settled;
    kimix::vector<kimix::fiber::event> dones;
    {
        std::lock_guard<kimix::spin_mutex> g(_mutex);
        for (size_t i = 0; i < _order.size();) {
            const kimix::string &id = _order[i];
            slot *s = find_locked(id);
            if (s == nullptr || s->run == nullptr || !s->run->finished.load()) {
                ++i;
                continue;
            }
            settled_run item;
            item.session_id = id;
            item.close_requested = s->run->close_requested;
            item.result = std::move(s->run->result);
            dones.push_back(s->run->done);
            s->run.reset();
            // Apply the close choice immediately for bookkeeping purposes
            // (without touching the run fiber): a closed session loses its
            // entry + live-session mark but KEEPS the parked result. Read
            // item BEFORE push_back(std::move(item)) below - the branches
            // need the outcome, not a moved-from shell.
            if (item.close_requested) {
                if (s->entry != nullptr) {
                    // noticed: the settled_run handed to the caller IS the
                    // settle notice - take_unnoticed_finished() must not
                    // deliver this outcome a second time.
                    _finished[id] =
                        finished_record{item.result, /*noticed=*/true};
                }
                _slots.erase(id);
                _order.erase(_order.begin() + static_cast<ptrdiff_t>(i));
                _live_sessions.erase(id);
              } else {
                  // close_session=false: keep the session listed as completed.
                  if (s->entry != nullptr) {
                      s->entry->state = "completed";
                      s->entry->is_active = true;
                      s->entry->conversation_history = item.result.turns;
                      s->entry->total_turns =
                          static_cast<int32_t>(item.result.turns.size());
                      s->entry->last_accessed = now_seconds();
                  }
                  ++i;
              }
            settled.push_back(std::move(item));
        }
    }
    for (kimix::fiber::event &done : dones) {
        done.wait();
    }
    return settled;
}

bool agent_registry::has_finished_result(kimix::string_view session_id) const {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    return _finished.find(kimix::string(session_id)) != _finished.end();
}

bool agent_registry::has_settled_or_unnoticed() const {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    for (const kimix::string &id : _order) {
        const slot *s = find_locked(id);
        if (s != nullptr && s->run != nullptr &&
            s->run->finished.load(std::memory_order_acquire)) {
            return true;
        }
    }
    for (const auto &kv : _finished) {
        if (!kv.second.noticed) {
            return true;
        }
    }
    return false;
}

void agent_registry::reconcile_settled() {
    // Display-only refresh for tools that read the registry between turns
    // (drain_settled_runs runs at the next soul turn start, so a settled run
    // keeps serving its pre-run placeholder here). The result stays with the
    // run: the settle notice and the close choice remain drain_settled_runs'
    // job. The worker stores the result before finished.store(true), so a
    // true finished flag publishes the whole result (done signals last).
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    for (const kimix::string &id : _order) {
        slot *s = find_locked(id);
        if (s == nullptr || s->entry == nullptr || s->run == nullptr ||
            !s->run->finished.load()) {
            continue;
        }
          const subagent_run_result &result = s->run->result;
          s->entry->state = result.pending_question.has_value()
                                ? "awaiting_response"
                                : "completed";
          s->entry->conversation_history = result.turns;
          s->entry->total_turns = static_cast<int32_t>(result.turns.size());
          s->entry->last_accessed = now_seconds();
      }
  }

kimix::vector<settled_run> agent_registry::take_unnoticed_finished() {
    std::lock_guard<kimix::spin_mutex> g(_mutex);
    kimix::vector<settled_run> out;
    for (auto &kv : _finished) {
        if (kv.second.noticed) {
            continue;
        }
        kv.second.noticed = true;
        settled_run item;
        item.session_id = kv.first;
        item.close_requested = true;
        item.result = kv.second.result; // copy: the park stays for
                                        // join_run()/has_finished_result()
        out.push_back(std::move(item));
    }
    return out;
}

agent_registry &session_registry(kimix::builtin_tools::Session *session) {
    // A session always owns its registry; the standalone fallback keeps the
    // tools usable when a caller constructs them with a null Session.
    static agent_registry process_default;
    if (session == nullptr) {
        return process_default;
    }
    if (session->agents == nullptr) {
        session->agents =
            kimix::shared_ptr<agent_registry>(new agent_registry());
        session->agents->owner_session_id = session->session_id;
    }
    return *session->agents;
}

// ---------------------------------------------------------------------------
// Pure kernels
// ---------------------------------------------------------------------------

kimix::string format_pending_messages(
    kimix::span<const kimix::string> messages) {
    if (messages.empty()) {
        return {};
    }
    kimix::vector<kimix::string> lines;
    lines.reserve(messages.size() + 4);
    lines.push_back("<pending-messages>");
    lines.push_back("You have the following queued message(s) from the parent "
                    "agent (sent while you were idle or not running):");
    size_t index = 1;
    for (const kimix::string &m : messages) {
        lines.push_back(kimix::format("{}. {}", index, kimix::string_view(m)));
        ++index;
    }
    lines.push_back("</pending-messages>");
    kimix::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i != 0) {
            out.push_back('\n');
        }
        out += lines[i];
    }
    return out;
}

kimix::string queued_message_output(kimix::string_view target_id,
                                    kimix::string_view reason) {
    kimix::string out = "Agent '";
    out.append(target_id.data(), target_id.size());
    out += "' is not running (";
    out.append(reason.data(), reason.size());
    out += "). Message queued; it will be listed in the target's next prompt "
           "only if you resume the session with subagent(session_id='";
    out.append(target_id.data(), target_id.size());
    out += "', ...). Otherwise it stays queued (no delivery).";
    return out;
}

bool resolve_prompt(kimix::string_view prompt, kimix::string_view base_dir,
                    const read_file_fn &read_file, kimix::string &out,
                    kimix::string &error) {
    out.clear();
    error.clear();
    if (prompt.empty() || prompt.front() != '@') {
        out = kimix::string(prompt);
        return true;
    }
    const kimix::string rel(prompt.substr(1));
    read_file_fn reader = read_file ? read_file : read_file_fn(ag_default_read_file);
    // Python (_resolve_prompt 168-179): a relative reference resolves against
    // base_dir, "falling back to CWD-relative resolution" when the base-dir
    // candidate does not exist. Existence is probed THROUGH the reader so an
    // injected reader (tests, or a host with a virtual file table) is
    // authoritative instead of the process file system.
    if (!ag_is_absolute(rel)) {
        const kimix::string base = base_dir.empty() ? kimix::string(".")
                                                    : kimix::string(base_dir);
        const kimix::string candidate = ag_join(base, rel);
        if (reader(candidate, out)) {
            return true;
        }
        out.clear();
    }
    if (reader(rel, out)) {
        return true;
    }
    out.clear();
    error = "prompt file not found: " + rel;
    return false;
}

kimix::string prompt_saved_message(kimix::string_view prompt,
                                   kimix::string_view saved_display) {
    if (prompt.empty() || saved_display.empty()) {
        return {};
    }
    kimix::string out = "[prompt saved to ";
    out.append(saved_display.data(), saved_display.size());
    out += "] Retry with subagent(prompt=@";
    out.append(saved_display.data(), saved_display.size());
    out += ") to reuse this prompt.";
    return out;
}

kimix::string build_context_block(
    kimix::span<const kimix::string> context_files,
    kimix::string_view context_data_json, const read_file_fn &read_file,
    kimix::string_view base_dir) {
    if (context_files.empty() && context_data_json.empty()) {
        return {};
    }
    read_file_fn reader = read_file ? read_file : read_file_fn(ag_default_read_file);
    kimix::vector<kimix::string> parts;
    parts.push_back("<context>");
    for (const kimix::string &fp : context_files) {
        // Agent.__call__ 601-608: `base_dir / fp`, read as UTF-8 with
        // errors="replace"; a failure renders the self-closing error element.
        // An absolute reference is used verbatim; a relative one is tried
        // against base_dir first and then bare (same resolution order as
        // resolve_prompt).
        kimix::string content;
        kimix::string full = fp;
        bool loaded = false;
        if (ag_is_absolute(fp)) {
            loaded = reader(full, content);
        } else {
            const kimix::string joined =
                ag_join(base_dir.empty() ? kimix::string_view(".") : base_dir,
                        fp);
            loaded = reader(joined, content);
            if (loaded) {
                full = joined;
            } else {
                content.clear();
                loaded = reader(fp, content);
            }
        }
        if (loaded) {
            parts.push_back(kimix::format("<file path='{}'>", kimix::string_view(fp)));
            parts.push_back(content);
            parts.push_back("</file>");
        } else {
            // Agent.__call__ 601-608 renders `error='{e}'` with the exception's
            // str(): "[Errno 2] No such file or directory: '<path>'" - the path
            // is quoted inside the message, and the message itself is wrapped in
            // the attribute's single quotes.
            parts.push_back(kimix::format(
                "<file path='{}' error='[Errno 2] No such file or directory: "
                "'{}''/>",
                kimix::string_view(fp), kimix::string_view(full)));
        }
    }
    if (!context_data_json.empty()) {
        parts.push_back("<data>");
        parts.push_back(kimix::string(context_data_json));
        parts.push_back("</data>");
    }
    parts.push_back("</context>");
    kimix::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i != 0) {
            out.push_back('\n');
        }
        out += parts[i];
    }
    return out;
}

kimix::string inject_response(kimix::string_view prompt,
                              kimix::string_view question,
                              kimix::string_view response) {
    kimix::string out = "The parent agent responded to your question (";
    out.append(question.data(), question.size());
    out += "):\n\n";
    out.append(response.data(), response.size());
    out += "\n\nNow, regarding your original task: ";
    out.append(prompt.data(), prompt.size());
    return out;
}

kimix::string offload_long_prompt(kimix::string_view prompt,
                                  kimix::string_view saved_display) {
    if (prompt.size() <= k_prompt_offload_bytes) {
        return kimix::string(prompt);
    }
    return "Please read the task from `" + kimix::string(saved_display) +
           "` and execute it.";
}

ValueElement turn_to_value(const conversation_turn &turn) {
    kimix::shared_ptr<ToolParams> obj(new ToolParams());
    obj->values["role"] = ValueElement::make_string(turn.role);
    obj->values["content"] = ValueElement::make_string(turn.content);
    obj->values["timestamp"] = ValueElement::make_real(turn.timestamp);
    if (!turn.type.empty()) {
        kimix::shared_ptr<ToolParams> meta(new ToolParams());
        meta->values["type"] = ValueElement::make_string(turn.type);
        obj->values["metadata"] = ValueElement::make_object(std::move(meta));
    } else {
        obj->values["metadata"] = ValueElement::make_null();
    }
    return ValueElement::make_object(std::move(obj));
}

kimix::string format_history_markdown(
    kimix::span<const conversation_turn> turns) {
    kimix::vector<kimix::string> lines;
    size_t index = 1;
    for (const conversation_turn &t : turns) {
        const char *icon = "?";
        if (t.role == "user") {
            icon = "\xF0\x9F\x91\xA4"; // U+1F464
        } else if (t.role == "assistant") {
            icon = "\xF0\x9F\xA4\x96"; // U+1F916
        } else if (t.role == "tool") {
            icon = "\xF0\x9F\x94\xA7"; // U+1F527
        } else if (t.role == "error") {
            icon = "\xE2\x9D\x8C"; // U+274C
        } else if (t.role == "system") {
            icon = "\xE2\x9A\x99\xEF\xB8\x8F"; // U+2699 U+FE0F
        }
        const kimix::string label = t.type.empty() ? t.role : t.type;
        lines.push_back(kimix::format("### Turn {}: {} {}", index,
                                      kimix::string_view(icon),
                                      kimix::string_view(label)));
        lines.push_back(t.content);
        lines.push_back("");
        ++index;
    }
    kimix::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i != 0) {
            out.push_back('\n');
        }
        out += lines[i];
    }
    return out;
}

kimix::string format_history_summary(
    kimix::span<const conversation_turn> turns) {
    size_t tool_calls = 0;
    size_t tool_results = 0;
    size_t text_turns = 0;
    size_t total_chars = 0;
    for (const conversation_turn &t : turns) {
        if (t.type == "tool_call") {
            ++tool_calls;
        } else if (t.type == "tool_result") {
            ++tool_results;
        }
        if (t.role == "assistant" && t.type == "text") {
            ++text_turns;
            total_chars += utf8_code_point_count(t.content);
        }
    }
    return kimix::format(
        "Sub-agent made {} tool call(s) with {} result(s), and produced {} "
        "text response(s) ({} total characters).",
        tool_calls, tool_results, text_turns, total_chars);
}

kimix::string list_active_json(kimix::span<const agent_list_item> items) {
    ValueElement::Array arr;
    arr.reserve(items.size());
    for (const agent_list_item &it : items) {
        kimix::shared_ptr<ToolParams> obj(new ToolParams());
        // orjson preserves dict insertion order: session_id, created_at,
        // last_accessed, total_turns, state, is_active.
        obj->values["session_id"] = ValueElement::make_string(it.session_id);
        obj->values["created_at"] = ValueElement::make_real(it.created_at);
        obj->values["last_accessed"] = ValueElement::make_real(it.last_accessed);
        obj->values["total_turns"] =
            ValueElement::make_int(static_cast<int64_t>(it.total_turns));
        obj->values["state"] = ValueElement::make_string(it.state);
        obj->values["is_active"] = ValueElement::make_bool(it.is_active);
        arr.push_back(ValueElement::make_object(std::move(obj)));
    }
    // Hand-rolled to keep orjson's key order (ToolParams is an unordered map).
    if (arr.empty()) {
        return "[]";
    }
    kimix::string out = "[\n";
    for (size_t i = 0; i < items.size(); ++i) {
        const agent_list_item &it = items[i];
        out.append("  {\n");
        out.append("    \"session_id\": ");
        ag_json_escape(it.session_id, out);
        out.append(",\n");
        out.append("    \"created_at\": " + ag_json_number(it.created_at) +
                   ",\n");
        out.append("    \"last_accessed\": " +
                   ag_json_number(it.last_accessed) + ",\n");
        out.append("    \"total_turns\": " +
                   kimix::format("{}", static_cast<int64_t>(it.total_turns)) +
                   ",\n");
        out.append("    \"state\": ");
        ag_json_escape(it.state, out);
        out.append(",\n");
        out.append("    \"is_active\": ");
        out.append(it.is_active ? "true" : "false");
        out.append("\n  }");
        if (i + 1 < items.size()) {
            out.push_back(',');
        }
        out.push_back('\n');
    }
    out.push_back(']');
    return out;
}

send_target resolve_send_target(const agent_registry &registry,
                                bool caller_is_sub_agent,
                                kimix::string_view parent_session_id,
                                kimix::string_view requested_id) {
    send_target t;
    if (caller_is_sub_agent) {
        // Sub-agents always message their parent; `id` is ignored.
        if (parent_session_id.empty()) {
            t.reason = "sub-agent has no recorded parent_session_id";
            return t;
        }
        t.target_id = kimix::string(parent_session_id);
        if (!registry.has_session(parent_session_id)) {
            t.reason = kimix::format("parent agent '{}' is not registered",
                                     parent_session_id);
            return t;
        }
        t.has_live_session = true;
        return t;
    }
    if (!requested_id.empty()) {
        t.target_id = kimix::string(requested_id);
        if (!registry.has_session(requested_id)) {
            t.reason =
                kimix::format("agent '{}' is not registered", requested_id);
            return t;
        }
        t.has_live_session = true;
        return t;
    }
    // Default: the most recently active sub-agent in this session's store.
    const kimix::vector<agent_list_item> active = registry.list_active();
    if (active.empty()) {
        t.reason = "no active sub-agents to message";
        return t;
    }
    const agent_list_item *best = &active[0];
    for (const agent_list_item &item : active) {
        if (item.last_accessed > best->last_accessed) {
            best = &item;
        }
    }
    t.target_id = best->session_id;
    t.has_live_session = registry.has_session(best->session_id);
    return t;
}

kimix::string prefix_sender(kimix::string_view caller_id,
                            kimix::string_view message) {
    if (caller_id.empty()) {
        return kimix::string(message);
    }
    kimix::string out = "Message from agent '";
    out.append(caller_id.data(), caller_id.size());
    out += "':\n";
    out.append(message.data(), message.size());
    return out;
}

bool is_resumable(const agent_registry &registry, kimix::string_view session_id) {
    if (session_id.empty()) {
        return false;
    }
    const agent_entry *entry = registry.get(session_id);
    return (entry != nullptr && entry->is_active);
}

// ---------------------------------------------------------------------------
// Parameter parsing
// ---------------------------------------------------------------------------

namespace src_builtin_tools_agent_tool {

tool_error ag_string(const ToolParams *params, kimix::string_view name,
                     kimix::string_view alias, bool required,
                     kimix::optional<kimix::string> &out) {
    out = kimix::nullopt;
    if (params == nullptr) {
        return required ? tool_error{tool_status::invalid_input,
                                     kimix::format("missing required field: {}",
                                                   name)}
                        : tool_error{tool_status::ok, {}};
    }
    const ValueElement *el = params->get(name);
    if ((el == nullptr || el->is_null()) && !alias.empty()) {
        el = params->get(alias);
    }
    if (el == nullptr || el->is_null()) {
        return required ? tool_error{tool_status::invalid_input,
                                     kimix::format("missing required field: {}",
                                                   name)}
                        : tool_error{tool_status::ok, {}};
    }
    if (!el->is_string()) {
        // kimi-agent's tool-call repair runs before pydantic validation:
        // kosong's _repair_dict_for_model calls _coerce_value, which turns a
        // numeric/bool scalar sent for a `str` field into its Python string
        // form (str(42) == "42", str(True).lower() == "true"). The port folds
        // that repair into its parsers, so it accepts the same calls.
        if (el->is_int()) {
            out = kimix::format("{}", el->as_int());
            return {tool_status::ok, {}};
        }
        if (el->is_uint()) {
            out = kimix::format("{}", el->as_uint());
            return {tool_status::ok, {}};
        }
        if (el->is_real()) {
            out = ag_python_number(el->as_real());
            return {tool_status::ok, {}};
        }
        if (el->is_bool()) {
            out = el->as_bool() ? kimix::string("true") : kimix::string("false");
            return {tool_status::ok, {}};
        }
        return {tool_status::invalid_input,
                kimix::format("{} must be a string", name)};
    }
    out = el->as_string();
    return {tool_status::ok, {}};
}

bool ag_bool(const ToolParams *params, kimix::string_view name, bool fallback) {
    if (params == nullptr) {
        return fallback;
    }
    const ValueElement *el = params->get(name);
    return (el != nullptr && el->is_bool()) ? el->as_bool() : fallback;
}

} // namespace src_builtin_tools_agent_tool
using namespace src_builtin_tools_agent_tool;

// Fuzzy alias matching (tool.h): the alternate argument names the model may
// send instead of the documented one (`task` for `prompt`, ...). The canonical
// name always wins; the explicit fallbacks inside parse_subagent_params stay as
// a second chance.
static const kimix::builtin_tools::param_alias k_subagent_aliases[] = {
    {"description", "desc name summary task_description"},
    {"prompt", "task instruction message question"},
    {"run_in_background", "background async run_async in_background"},
    {"session_id", "session resume_session_id resume"},
    {"close_session", "close close_after"},
    {"return_history", "history with_history return_messages"},
    {"history_format", "format history_mode"},
    {"response", "answer reply"},
    {"context_files", "files context_file file_paths"},
    {"context_data", "data context payload"},
    {"inherit_context", "inherit inherit_session context_inherit"},
};

tool_error parse_subagent_params(const ToolParams *params,
                                 subagent_params &out) {
    // Fuzzy alias matching (tool.h): wrong-but-reasonable argument names
    // ("task" for "prompt") are accepted; the canonical name always wins.
    const ToolParams k_resolved =
        ToolParams::with_aliases(params, k_subagent_aliases);
    if (params != nullptr) {
        params = &k_resolved;
    }
    out = subagent_params{};
    tool_error err = ag_string(params, "description", {}, false, out.description);
    if (err.failed()) {
        return err;
    }
    kimix::optional<kimix::string> prompt;
    err = ag_string(params, "prompt", "task", true, prompt);
    if (err.failed()) {
        return err;
    }
    out.prompt = prompt.value_or(kimix::string());
    out.run_in_background = ag_bool(params, "run_in_background", true);
    err = ag_string(params, "session_id", "session", false, out.session_id);
    if (err.failed()) {
        return err;
    }
    out.close_session = ag_bool(params, "close_session", true);
    out.return_history = ag_bool(params, "return_history", false);
    kimix::optional<kimix::string> history_format;
    err = ag_string(params, "history_format", {}, false, history_format);
    if (err.failed()) {
        return err;
    }
    if (history_format.has_value()) {
        const kimix::string &fmt = *history_format;
        if (fmt != "json" && fmt != "markdown" && fmt != "summary") {
            return {tool_status::invalid_input,
                    kimix::format("Input should be 'json', 'markdown' or "
                                  "'summary' (history_format={})",
                                  kimix::string_view(fmt))};
        }
        out.history_format = fmt;
    }
    err = ag_string(params, "response", {}, false, out.response);
    if (err.failed()) {
        return err;
    }
    if (params != nullptr) {
        if (const ValueElement *files = params->get("context_files");
            files != nullptr && !files->is_null()) {
            if (!files->is_array()) {
                return {tool_status::invalid_input,
                        "context_files must be a list of strings"};
            }
            for (const ValueElement &f : files->as_array()) {
                if (!f.is_string()) {
                    return {tool_status::invalid_input,
                            "context_files must be a list of strings"};
                }
                out.context_files.push_back(f.as_string());
            }
        }
        if (const ValueElement *data = params->get("context_data");
            data != nullptr && !data->is_null()) {
            // Serialize the structured payload with orjson OPT_INDENT_2 shape.
            kimix::string pretty;
            ag_pretty_value(*data, 0, pretty);
            out.context_data_json = std::move(pretty);
        }
    }
    out.inherit_context = ag_bool(params, "inherit_context", false);
    return {tool_status::ok, {}};
}

// Fuzzy alias matching (tool.h): aliases of the send_message parameters.
static const kimix::builtin_tools::param_alias k_send_message_aliases[] = {
    {"message", "question msg text content"},
    {"subagent_id", "id agent_id session_id subagent target"},
};

tool_error parse_send_message_params(const ToolParams *params,
                                     send_message_params &out) {
    // Fuzzy alias matching (tool.h): "question" is accepted for "message".
    const ToolParams k_resolved =
        ToolParams::with_aliases(params, k_send_message_aliases);
    if (params != nullptr) {
        params = &k_resolved;
    }
    out = send_message_params{};
    kimix::optional<kimix::string> message;
    tool_error err = ag_string(params, "message", "question", true, message);
    if (err.failed()) {
        return err;
    }
    out.message = message.value_or(kimix::string());
    err = ag_string(params, "subagent_id", "id", false, out.subagent_id);
    if (err.failed()) {
        return err;
    }
    return {tool_status::ok, {}};
}

// Fuzzy alias matching (tool.h): aliases of the list_agents parameters.
static const kimix::builtin_tools::param_alias k_list_agents_aliases[] = {
    {"scope", "mode filter range"},
};

tool_error parse_list_agents_params(const ToolParams *params,
                                    list_agents_params &out) {
    // Fuzzy alias matching (tool.h): the canonical name always wins.
    const ToolParams k_resolved =
        ToolParams::with_aliases(params, k_list_agents_aliases);
    if (params != nullptr) {
        params = &k_resolved;
    }
    out = list_agents_params{};
    kimix::optional<kimix::string> scope;
    const tool_error err = ag_string(params, "scope", {}, false, scope);
    if (err.failed()) {
        return err;
    }
    if (scope.has_value()) {
        out.scope = *scope;
    }
    return {tool_status::ok, {}};
}

// Fuzzy alias matching (tool.h): aliases of the interrupt_agent parameters.
static const kimix::builtin_tools::param_alias k_interrupt_aliases[] = {
    {"agent_id", "id session session_id subagent_id target"},
};

tool_error parse_interrupt_params(const ToolParams *params,
                                  interrupt_agent_params &out) {
    // Fuzzy alias matching (tool.h): "session"/"session_id" are accepted for
    // "agent_id" (the explicit fallbacks below stay as a second chance).
    const ToolParams k_resolved =
        ToolParams::with_aliases(params, k_interrupt_aliases);
    if (params != nullptr) {
        params = &k_resolved;
    }
    out = interrupt_agent_params{};
    kimix::optional<kimix::string> id;
    tool_error err = ag_string(params, "agent_id", "session", true, id);
    if (err.failed()) {
        // Third alias: session_id.
        err = ag_string(params, "session_id", {}, true, id);
        if (err.failed()) {
            return err;
        }
    }
    out.agent_id = id.value_or(kimix::string());
    return {tool_status::ok, {}};
}

// ---------------------------------------------------------------------------
// Subagent
// ---------------------------------------------------------------------------

Subagent::Subagent(kimix::builtin_tools::Session *session)
    : kimix::builtin_tools::Tool(session) {}

bool Subagent::valid() const {
    // The registry is read, never lazily created here: `valid()` must not
    // mutate the session, and an absent registry means no runner either.
    const bool runner_injected =
        _session != nullptr && _session->agents != nullptr &&
        static_cast<bool>(_session->agents->runner);
    return tool_valid("subagent", runner_injected);
}

void Subagent::operator()(const ToolParams *parameters,
                          kimix::string &display_str) {
    const kimix::builtin_tools::tool_display_scope k_display{
        *this, display_str};
    const kimix::builtin_tools::tool_output_spill_scope k_spill{*this, _result};
    _result.clear();
    ToolParams result;
    agent_registry &registry = session_registry(_session);

    // Agent.__call__ 565-571: recursion guard.
    if (_session != nullptr && _session->is_sub_agent) {
        ag_error(result, tool_status::blocked,
                 "Recursive sub-agent call detected", "",
                 "sub-agent recursively");
        result.serialize(_result);
        return;
    }

    subagent_params params;
    const tool_error perr = parse_subagent_params(parameters, params);
    if (perr.failed()) {
        ag_error(result, perr.status, perr.message, "", "Invalid params");
        result.serialize(_result);
        return;
    }

    if (!registry.runner) {
        ag_error(result, tool_status::unsupported,
                 "native subagent requires an injected runner", "",
                 "Unsupported");
        result.serialize(_result);
        return;
    }

    // ---- resolve the session id (Agent._resolve_session) ----------------
    const bool resume_requested =
        params.session_id.has_value() && !params.session_id->empty();
    const bool reused = resume_requested &&
                        is_resumable(registry, *params.session_id);
    kimix::string session_id =
        reused ? *params.session_id
               : (resume_requested ? *params.session_id : ag_new_session_id());
    const agent_entry *existing = registry.get(session_id);
    const kimix::optional<kimix::string> pending_question =
        (existing != nullptr) ? existing->pending_question : kimix::nullopt;
    // The entry as Agent._update_store will see it at the end of the call: a
    // resume copies the previous state / pending question into the replacement
    // entry, a brand-new session starts from "completed".
    kimix::string previous_state =
        (existing != nullptr) ? existing->state : kimix::string("completed");
    kimix::optional<kimix::string> previous_question = pending_question;

    // ---- prompt resolution ---------------------------------------------
    const kimix::string work_dir = ag_work_dir(_session);
    read_file_fn reader =
        registry.read_file ? registry.read_file : read_file_fn(ag_default_read_file);
    save_prompt_fn saver = registry.save_prompt
                               ? registry.save_prompt
                               : save_prompt_fn(ag_default_save_prompt);

    kimix::string task_text;
    kimix::string prompt_error;
    if (!resolve_prompt(params.prompt, work_dir, reader, task_text,
                        prompt_error)) {
        // Agent.__call__ 690-702: a missing @prompt file raises inside
        // _resolve_prompt and the outer handler returns ToolError(message =
        // str(exc), brief = "Failed to create sub-agent session") with no
        // extras - the prompt is NOT saved to the shared temp folder on this
        // path (only a failing *run* saves it).
        ag_error(result, tool_status::not_found, prompt_error, "",
                 "Failed to create sub-agent session");
        result.serialize(_result);
        return;
    }

    // Long-prompt offload (Agent.__call__ 583-590).
    kimix::string task_prompt = task_text;
    if (task_text.size() > k_prompt_offload_bytes) {
        const kimix::string saved = saver(task_text, ".md");
        task_prompt = offload_long_prompt(task_text, saved);
    }

    // Context block.
    kimix::string prompt = task_prompt;
    if (!params.context_files.empty() || params.context_data_json.has_value()) {
        const kimix::string block = build_context_block(
            kimix::span<const kimix::string>(params.context_files),
            params.context_data_json.value_or(kimix::string()), reader,
            work_dir);
        prompt = block + "\n\n" + prompt;
    }

    // Deprecated `response` injection (Agent.__call__ 727-734).
    if (reused && pending_question.has_value() && params.response.has_value()) {
        prompt = inject_response(prompt, *pending_question, *params.response);
        // The entry keeps the answer: kimi-agent clears pending_question and
        // marks the entry running again before the turn starts, and
        // _update_store then copies that state into the replacement entry.
        if (agent_entry *live_entry = registry.get(session_id);
            live_entry != nullptr) {
            live_entry->pending_question = kimix::nullopt;
            live_entry->state = "running";
        }
        previous_state = "running";
        previous_question = kimix::nullopt;
    }

    // Queued send_message payloads.
    const kimix::vector<kimix::string> queued =
        registry.drain_pending_messages(session_id);
    if (!queued.empty()) {
        prompt = prompt + "\n\n" + format_pending_messages(
                                       kimix::span<const kimix::string>(queued));
    }

    // ---- run ------------------------------------------------------------
    subagent_request request;
    request.session_id = session_id;
    request.prompt = prompt;
    request.work_dir = work_dir;
    request.description = params.description.value_or(kimix::string());
    request.resume = reused;
    request.inherit_context = params.inherit_context && !reused;
    request.close_session = params.close_session;
    request.background = params.run_in_background;

    // Make room in the store before registering (store.evict_lru_if_needed).
    // kimi-agent calls it from Agent._update_store, and only for a
    // close_session=False prompt on a session that is not in the store yet: a
    // resume of a known session and the close_session path never evict a
    // sibling.
    if (!params.close_session && existing == nullptr) {
        registry.evict_lru_if_needed();
    }
    agent_entry entry;
    entry.session_id = session_id;
    // Anonymous scratch session: a fresh session without a caller-chosen id
    // (Agent._resolve_session). A resumed session keeps the mark its original
    // spawn set, so the runner can tell a named session's temp dir apart from
    // an anonymous one when the session closes.
    entry.anonymous = (existing != nullptr) ? existing->anonymous
                                            : !resume_requested;
    request.anonymous = entry.anonymous;
    entry.created_at =
        (existing != nullptr) ? existing->created_at : registry.clock_now();
    entry.last_accessed = registry.clock_now();
    entry.is_active = true;
    // The pre-run placeholder mirrors AgentSessionEntry's default ("running");
    // an entry that already existed keeps its state and pending question until
    // the turn finishes (kimi-agent does not touch it until _update_store).
    entry.state = existing != nullptr ? previous_state : kimix::string("running");
    entry.pending_question = previous_question;
    registry.put(entry);
    registry.register_session(session_id);
    registry.register_session(session_id);

    if (params.run_in_background) {
        if (!registry.start_background(session_id, request)) {
            ag_error(result, tool_status::external_library,
                     "failed to start the sub-agent worker", "",
                     "Failed to create sub-agent session");
            result.serialize(_result);
            return;
        }
        ag_ok(result, "Sub-agent task started in the background",
              "Session ID: " + session_id +
                  "\n\n(sub-agent running in the background; the runtime "
                  "reports its outcome when it settles)",
              "Sub-agent task started");
        ag_build_extras(result, session_id, "running", 0, {}, false,
                        params.return_history, params.history_format, {});
        result.serialize(_result);
        return;
    }

    subagent_run_result outcome = registry.runner(request);
    kimix::string output_text =
        outcome.output.empty() ? "(no text output)" : outcome.output;
    const kimix::string output_prefix = "Session ID: " + session_id + "\n\n";

    if (!outcome.ok) {
        const kimix::string saved = saver(prompt, ".md");
        kimix::string message = outcome.error;
        const kimix::string suffix = prompt_saved_message(prompt, saved);
        if (!suffix.empty()) {
            message = message.empty() ? suffix : (message + " " + suffix);
        }
        ag_error(result, tool_status::external_library, message,
                 output_prefix + output_text, "sub-agent task failed");
        ag_build_extras(result, session_id, "closed", outcome.turns.size(), {},
                        false, params.return_history, params.history_format,
                        kimix::span<const conversation_turn>(outcome.turns));
        if (!saved.empty()) {
            ToolParams *extras = result.values["extras"].as_object();
            if (extras != nullptr) {
                extras->values["prompt_file"] = ValueElement::make_string(saved);
            }
        }
        registry.close(session_id);
        registry.unregister_session(session_id);
        result.serialize(_result);
        return;
    }

    // Awaiting a response from the parent (Agent.__call__ 799-817).
    // The trigger is the *store entry's* state: kimi-agent's sub-agent writes
    // pending_question/state="awaiting_response" into the entry while it runs
    // (AskParent), which the port models as `outcome.pending_question`; an entry
    // that was already awaiting stays awaiting for another turn.
    if (outcome.pending_question.has_value() || previous_state == "awaiting_response") {
        const kimix::string question =
            outcome.pending_question.has_value()
                ? *outcome.pending_question
                : previous_question.value_or(kimix::string());
        agent_entry updated;
        updated.session_id = session_id;
        updated.created_at = entry.created_at;
        updated.last_accessed = registry.clock_now();
        updated.conversation_history = outcome.turns;
        updated.total_turns = static_cast<int32_t>(outcome.turns.size());
        updated.is_active = true;
        updated.anonymous = entry.anonymous;
        updated.pending_question = question;
        updated.state = "awaiting_response";
        registry.put(updated);
        ag_ok(result, "", output_prefix + output_text,
              "Sub-agent is awaiting a response");
        ag_build_extras(result, session_id, "awaiting_response",
                        outcome.turns.size(), question, true,
                        params.return_history, params.history_format,
                        kimix::span<const conversation_turn>(outcome.turns));
        result.serialize(_result);
        return;
    }

    // Agent._update_store (1050-1082).
    if (params.close_session) {
        registry.close(session_id);
        registry.unregister_session(session_id);
    } else {
        agent_entry updated;
        updated.session_id = session_id;
        updated.created_at = entry.created_at;
        updated.last_accessed = registry.clock_now();
        updated.conversation_history = outcome.turns;
        updated.total_turns = static_cast<int32_t>(outcome.turns.size());
        updated.is_active = true;
        updated.anonymous = entry.anonymous;
        // AgentSessionEntry(..., pending_question=existing.pending_question,
        // state=existing.state if existing else "completed").
        updated.pending_question = previous_question;
        updated.state = previous_state;
        registry.put(updated);
    }
    ag_ok(result, "", output_prefix + output_text, "Sub-agent task completed");
    ag_build_extras(result, session_id,
                    params.close_session ? "closed" : "continued",
                    outcome.turns.size(), {}, false, params.return_history,
                    params.history_format,
                    kimix::span<const conversation_turn>(outcome.turns));
    result.serialize(_result);
    // CLI display line: the sub-agent session and what it produced
    // (its final message stays in the payload).
    display_str = tool_display_join(
        {session_id, kimix::format("{} turns", outcome.turns.size()),
         "sub-agent task completed"});
}

// ---------------------------------------------------------------------------
// SendMessageTool (registered as "send_message")
// ---------------------------------------------------------------------------

SendMessageTool::SendMessageTool(kimix::builtin_tools::Session *session)
    : kimix::builtin_tools::Tool(session) {}

bool SendMessageTool::valid() const {
    return tool_valid("send_message", session() != nullptr);
}

void SendMessageTool::operator()(const ToolParams *parameters,
                                 kimix::string &display_str) {
    const kimix::builtin_tools::tool_display_scope k_display{
        *this, display_str};
    const kimix::builtin_tools::tool_output_spill_scope k_spill{*this, _result};
    _result.clear();
    ToolParams result;
    agent_registry &registry = session_registry(_session);

    send_message_params params;
    const tool_error perr = parse_send_message_params(parameters, params);
    if (perr.failed()) {
        ag_error(result, perr.status, perr.message, "", "Invalid params");
        result.serialize(_result);
        return;
    }

    const kimix::string caller_id =
        (_session != nullptr) ? _session->session_id : kimix::string();
    const bool caller_is_sub =
        (_session != nullptr) && _session->is_sub_agent;
    const kimix::string parent_id =
        (_session != nullptr) ? _session->parent_session_id : kimix::string();
    const kimix::string requested =
        params.subagent_id.value_or(kimix::string());

    const send_target target =
        resolve_send_target(registry, caller_is_sub, parent_id, requested);

    if (target.target_id.has_value() && *target.target_id == caller_id) {
        ag_error(result, tool_status::invalid_input,
                 "Cannot message yourself.", "", "Self message rejected");
        result.serialize(_result);
        return;
    }

    const kimix::string message = prefix_sender(caller_id, params.message);

    if (!target.has_live_session) {
        if (target.target_id.has_value()) {
            registry.queue_pending_message(*target.target_id, message);
            ag_ok(result, "",
                  queued_message_output(*target.target_id,
                                        "session closed or idle"),
                  "Message queued");
            result.serialize(_result);
            return;
        }
        const kimix::string reason =
            target.reason.empty() ? "target not found" : target.reason;
        ag_error(result, tool_status::not_found,
                 "Cannot resolve target agent: " + reason, "",
                 "Target agent not found");
        result.serialize(_result);
        return;
    }

    const kimix::string target_id = target.target_id.value_or(kimix::string());
    if (registry.push_steer(target_id, message)) {
        ag_ok(result, "", "Message delivered to agent '" + target_id + "'.",
              "Message sent");
        result.serialize(_result);
        return;
    }
      // The session is live but idle: queue it for the next prompt.
      registry.queue_pending_message(target_id, message);
      ag_ok(result, "", queued_message_output(target_id, "not running"),
            "Message queued");
    result.serialize(_result);
    // CLI display line: the target the message was queued for.
    display_str = tool_display_join({target_id, "Message queued"});
}

// ---------------------------------------------------------------------------
// ListAgents
// ---------------------------------------------------------------------------

ListAgents::ListAgents(kimix::builtin_tools::Session *session)
    : kimix::builtin_tools::Tool(session) {}

bool ListAgents::valid() const {
    return tool_valid("list_agents", session() != nullptr);
}

void ListAgents::operator()(const ToolParams *parameters,
                            kimix::string &display_str) {
    const kimix::builtin_tools::tool_display_scope k_display{
        *this, display_str};
    const kimix::builtin_tools::tool_output_spill_scope k_spill{*this, _result};
    _result.clear();
    ToolParams result;
    list_agents_params params;
    const tool_error perr = parse_list_agents_params(parameters, params);
    if (perr.failed()) {
        ag_error(result, perr.status, perr.message, "", "Invalid params");
        result.serialize(_result);
        return;
    }
    agent_registry &registry = session_registry(_session);
    // A run that settled since the last turn-start drain still serves its
    // pre-run placeholder ("running", 0 turns) here - refresh those entries
    // so list_agents agrees with is_running()/send_message (bug F4).
    registry.reconcile_settled();
    const kimix::vector<agent_list_item> items = registry.list_active();
    ag_ok(result, "",
          list_active_json(kimix::span<const agent_list_item>(items)),
          "Listed active subagents");
    result.values["scope"] = ValueElement::make_string(params.scope);
    result.serialize(_result);
    // CLI display line: how many sub-agents are live (their records
    // stay in the payload).
    display_str = tool_display_join(
        {kimix::format("{} active sub-agents", items.size()), params.scope});
}

// ---------------------------------------------------------------------------
// InterruptAgent
// ---------------------------------------------------------------------------

InterruptAgent::InterruptAgent(kimix::builtin_tools::Session *session)
    : kimix::builtin_tools::Tool(session) {}

bool InterruptAgent::valid() const {
    return tool_valid("interrupt_agent", session() != nullptr);
}

void InterruptAgent::operator()(const ToolParams *parameters,
                                kimix::string &display_str) {
    const kimix::builtin_tools::tool_display_scope k_display{
        *this, display_str};
    const kimix::builtin_tools::tool_output_spill_scope k_spill{*this, _result};
    _result.clear();
    ToolParams result;
    interrupt_agent_params params;
    const tool_error perr = parse_interrupt_params(parameters, params);
    if (perr.failed()) {
        ag_error(result, perr.status, perr.message, "", "Invalid params");
        result.serialize(_result);
        return;
    }
    agent_registry &registry = session_registry(_session);
    if (registry.get(params.agent_id) == nullptr) {
        // Golden parity (agent_goldens.inc spawn_list_send_resume_interrupt
        // step 10): once close() dropped the session there is nothing left
        // to interrupt - the reference answers "Session not found", even
        // though the port keeps the settled result parked (noticed or not)
        // for join_run()/run_finished(). e2e pass 9 P9-new-B reported the
        // old "already finished; nothing to interrupt" wording; the golden
        // pins not_found instead. bug_tool.md item 11 covers the other
        // case: a finished agent whose session is STILL listed closes
        // successfully (the slot exists, so control never reaches here).
        ag_error(result, tool_status::not_found, "Session not found", "",
                 "Session not found");
        result.serialize(_result);
        return;
    }
    registry.request_cancel(params.agent_id);
    registry.close(params.agent_id);
    registry.unregister_session(params.agent_id);
    ag_ok(result, "",
          kimix::format("Session {} closed.",
                        kimix::string_view(params.agent_id)),
          "Session closed");
    result.serialize(_result);
    // CLI display line: which session was closed.
    display_str = tool_display_join({params.agent_id, "Session closed"});
}

// ---------------------------------------------------------------------------
// Static registration
// ---------------------------------------------------------------------------

KIMIX_REGISTER_TOOL_NAMED_ALIASED(
    Subagent, "subagent",
    "Delegate a self-contained task to a subagent (a separate agent that works "
    "in its own context) to offload focused, independent work - research, a "
    "scoped implementation, an analysis - so it does not consume this "
    "conversation's context. The subagent returns its result, not its "
    "intermediate steps. Give it a complete, standalone prompt: it does not see "
    "this conversation. This tool runs in the background by default, "
    "immediately returns a durable subagent id, and keeps the child "
    "conversation available for later turns. When that run settles, the "
    "runtime sends the parent a notice containing its outcome and any final "
    "assistant message; send_message starts a later turn in the same child "
    "conversation. Set run_in_background: false only when your next action "
    "depends on receiving the result. Use send_message to answer a sub-agent's "
    "pending question.",
    R"JSON({"type":"object","properties":{"description":{"type":"string","description":"A short (3-5 word) description of the delegated task, for display."},"prompt":{"type":"string","description":"The complete, self-contained task for the subagent. Inline prompt text, or @path to read the task from a file (saved prompt paths are returned on failure). When using @path the ENTIRE prompt must be the path - extra text on the same or following lines is treated as part of the path and the read fails; attach files to an inline prompt with context_files instead. Accepts `prompt` or `task`."},"run_in_background":{"type":"boolean","description":"Whether to run in the background and return a durable subagent id immediately. Defaults to true. Set false to wait for the result when your next action depends on it."},"session_id":{"type":"string","description":"Optional session ID to resume an existing sub-agent session. Accepts `session_id` or `session`."},"close_session":{"type":"boolean","description":"Close the subagent session after this prompt. Set to False to keep it open for future follow-up."},"return_history":{"type":"boolean","description":"Return the full conversation history in extras."},"history_format":{"type":"string","enum":["json","markdown","summary"],"description":"'json': Raw conversation turns in JSON. 'markdown': Formatted as Markdown with headings. 'summary': Concise summary of what the sub-agent did."},"response":{"type":"string","description":"[Deprecated] Response to the sub-agent's pending question. Use the send_message tool instead."},"context_files":{"type":"array","items":{"type":"string"},"description":"File paths to pre-read into the sub-agent's context before the prompt."},"context_data":{"type":"object","description":"Structured JSON data to pass as context to the sub-agent."},"inherit_context":{"type":"boolean","description":"When True, a NEW sub-agent session is initialized by copying the parent agent's current session context. Ignored when `session_id` resolves to an active sub-agent session."}},"required":["prompt"]})JSON",
    "Subagent SubAgent sub_agent spawn_agent delegate");

  // Registered as "send_message" (the class itself is SendMessageTool
  // because <winuser.h> `#define SendMessage SendMessageW` would rewrite the
  // class name in any unity batch that also contains process_runner.cpp;
  // "SendMessage"/"sendmessage"/"message" are declared aliases).
KIMIX_REGISTER_TOOL_NAMED_ALIASED(
    SendMessageTool, "send_message",
    "Send a message to a background subagent by its subagent id, continuing the "
    "same conversation. If the target is running, the message becomes its next "
    "turn (waiting until the current turn finishes, so it cannot redirect work "
    "already underway). If the target is idle or its session is closed, the "
    "message is queued: it is delivered only when the session is resumed with "
    "subagent(session_id='<id>', ...), so it is NOT delivered automatically to "
    "a closed session. This call returns no answer from the subagent - only "
    "confirmation that the message was delivered or queued - so use it to give "
    "it more work. A failure means the message was NOT delivered.",
    R"JSON({"type":"object","properties":{"message":{"type":"string","description":"The message to deliver to the subagent. Delivered immediately if the target is running; otherwise queued and listed at its next prompt. Accepts `message` or `question`."},"subagent_id":{"type":"string","description":"The subagent id returned when the background subagent was started. Optional: omit to message the most recently active sub-agent. Ignored for sub-agents, which always message their parent. Accepts `subagent_id` or `id`."}},"required":["message"]})JSON",
    "SendMessage sendmessage message");

KIMIX_REGISTER_TOOL_NAMED_ALIASED(
    ListAgents, "list_agents",
    "List your continuable background subagents by durable id and label. Use it "
    "to recall which ones you started, not to poll for completion - you are "
    "told when one finishes. Each entry reports session_id, created_at, "
    "last_accessed, total_turns, state and is_active; sessions closed via "
    "interrupt_agent are removed from the list. A listed child remains a "
    "send_message candidate: send_message starts a new turn on the same "
    "conversation when it is running, or queues a message that is delivered "
    "when the session is resumed with subagent(session_id=..., ...). Scope "
    "`descendants` is accepted for compatibility but currently returns the "
    "same direct-children list.",
    R"JSON({"type":"object","properties":{"scope":{"type":"string","description":"`children` (default) lists direct children only. `descendants` is accepted for compatibility but currently returns the same direct-children list."}}})JSON",
    "ListAgents listagents");

KIMIX_REGISTER_TOOL_NAMED_ALIASED(
    InterruptAgent, "interrupt_agent",
    "Request cancellation of a background agent's current turn by its agent id. "
    "The target may be your direct child or a deeper agent created under you. "
    "The current turn stops (agents it started keep running) and the subagent "
    "session is closed and removed from the active list - messages queued for "
    "it are preserved and will be listed if the same session id is resumed "
      "with subagent(session_id=..., ...). This call returns as soon as the stop "
      "request is accepted, so the target may keep running briefly; interrupting "
      "an agent whose session is still listed (finished or not) closes it "
      "(no error), while an id whose session was already closed is answered "
      "\"Session not found\".",
    R"JSON({"type":"object","properties":{"agent_id":{"type":"string","description":"The agent id of the running agent to interrupt. Accepts `agent_id`, `session` or `session_id`."}},"required":["agent_id"]})JSON",
    "InterruptAgent interruptagent cancel_agent stop_agent");

} // namespace kimix::builtin_tools::agents
