// agent/verification_gate.cpp - VerificationGate implementation
// (see verification_gate.h).

#include "agent/verification_gate.h"

#include "agent/dynamic_injection.h" // G9 framework's is_system_reminder_message
#include "agent/tool_taxonomy.h"
#include <charconv>
#include <llm/yyjson_alc.h>
#include "yyjson.h"
namespace kimix::agent {
namespace src_agent_verification_gate {
using builtin_tools::todo::todo_item;
using builtin_tools::todo::todo_status;

// DFS pre-order over the todo tree (the reference iterates the flat loaded
// list; the native tree is flattened in the same order).
void collect_unfinished(kimix::span<const todo_item> items,
                        kimix::vector<const todo_item *> &out) {
    for (const todo_item &item : items) {
        if (item.status != todo_status::done) {
            out.push_back(&item);
        }
        collect_unfinished(item.children, out);
    }
}

enum class check_kind { ordinary, pytest, unittest, maven, ctest };

// Only a simple invocation whose own exit code is known can verify edits.
// Reject ambiguous compound commands instead of crediting an unexecuted arm.
bool verification_command(kimix::string_view command, check_kind &kind,
                          bool allow_cmd = true) {
    if (command.find_first_of("&|;<>\r\n`$") != kimix::string_view::npos) {
        return false;
    }
    kimix::vector<kimix::string> words;
    kimix::string word;
    char quote = 0;
    for (char c : command) {
        if (quote != 0 && quote == c) {
            quote = 0;
        } else if (!quote && (c == '"' || c == '\'')) {
            quote = c;
        } else if (!quote && (c == ' ' || c == '\t')) {
            if (!word.empty()) {
                words.push_back(std::move(word));
                word.clear();
            }
        } else {
            word += c >= 'A' && c <= 'Z' ? static_cast<char>(c + 'a' - 'A') : c;
        }
    }
    if (quote) {
        return false;
    }
    if (!word.empty()) {
        words.push_back(std::move(word));
    }
    const auto arg = [&](size_t index) -> kimix::string_view {
        return index < words.size() ? kimix::string_view(words[index]) : kimix::string_view{};
    };
    const auto program = [&](size_t index) {
        auto name = arg(index);
        name.remove_prefix(name.find_last_of("/\\") + 1);
        if (name.ends_with(".exe") || name.ends_with(".cmd") || name.ends_with(".bat")) {
            name.remove_suffix(4);
        }
        return name;
    };
    size_t i = 0;
    if (allow_cmd && program(i) == "cmd") {
        ++i;
        while (arg(i) == "/d" || arg(i) == "/s") {
            ++i;
        }
        if (arg(i) != "/c" && arg(i) != "//c") {
            return false;
        }
        ++i;
        if (arg(i) == "call") {
            ++i;
        }
        // A quoted cmd /c payload arrives as one word. Tokenize the inner
        // command exactly once. Never recurse through nested wrappers.
        if (i + 1 == words.size() && arg(i).find_first_of(" \t") != kimix::string_view::npos) {
            return verification_command(arg(i), kind, false);
        }
    }
    if (program(i) == "rtk") {
        ++i;
    }
    if (program(i) == "uv" && arg(i + 1) == "run") {
        i += 2;
    }
    const auto exe = program(i);
    const auto next = arg(i + 1);
    const bool gradle = exe == "gradle" || exe == "gradlew";
    for (size_t j = i + 1; j < words.size(); ++j) {
        const auto s = arg(j);
        if (s == "--version" || s == "--help" || s == "--collect-only" ||
            s == "--dry-run" || s == "--no-run" ||
            (gradle && (s == "-x" || s == "--exclude-task") && arg(j + 1) == "test") ||
            (gradle && (s == "--exclude-task=test" || s == "-xtest")) ||
            s == "-dskiptests" || s == "-dskiptests=true" ||
            s == "-dmaven.test.skip=true") {
            return false;
        }
    }
    if (exe == "python" || exe == "python3" || exe == "py") {
        const auto module = arg(i + 2);
        if (module == "pytest") {
            kind = check_kind::pytest;
        } else if (module == "unittest") {
            kind = check_kind::unittest;
        }
        return next == "-m" && (module == "pytest" || module == "unittest" ||
                                module == "py_compile" || module == "compileall");
    }
    if (exe == "mvn" || exe == "mvnw" || gradle) {
        const bool maven = exe == "mvn" || exe == "mvnw";
        if (maven) {
            kind = check_kind::maven;
        }
        for (++i; i < words.size(); ++i) {
            if (arg(i) == "-f" || arg(i) == "-pl" || arg(i) == "--file") {
                ++i;
            } else if (arg(i) == "test" || (maven && arg(i) == "verify")) {
                return true;
            }
        }
        return false;
    }
    if (exe == "pytest" || exe == "py.test") {
        kind = check_kind::pytest;
        return true;
    }
    if (exe == "ctest") {
        kind = check_kind::ctest;
        return true;
    }
    return exe == "mypy" || exe == "pyright" || exe == "flake8" ||
           (exe == "ruff" && next == "check") ||
           ((exe == "make" || exe == "xmake" || exe == "cargo" || exe == "go" ||
             exe == "npm" || exe == "pnpm" || exe == "yarn" || exe == "dotnet") &&
            next == "test");
}

// Framework summaries have stable integer fields. Missing or malformed
// counters are never interpreted as a known zero.
int count_after(kimix::string_view text, kimix::string_view label) {
    const auto pos = text.find(label);
    if (pos == kimix::string_view::npos) {
        return -1;
    }
    text.remove_prefix(pos + label.size());
    int count = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), count);
    return parsed.ec == std::errc{} ? count : -1;
}

bool has_positive_count(kimix::string_view text, kimix::string_view suffix) {
    size_t pos;
    while ((pos = text.find(suffix)) != kimix::string_view::npos) {
        size_t i = pos;
        while (i && text[i - 1] >= '0' && text[i - 1] <= '9') {
            if (text[--i] != '0') {
                return true;
            }
        }
        text.remove_prefix(pos + suffix.size());
    }
    return false;
}

bool passed_check(kimix::string_view result, check_kind kind) {
    if (result.starts_with("<system>ERROR:") || result.starts_with("ERROR:")) {
        return false;
    }
    // The process envelope precedes the indented command output. An echoed
    // exit_code inside stdout must never override the real value.
    const auto header = result.substr(0, result.find("output: |"));
    const auto status = header.find("status: ");
    if (status != kimix::string_view::npos) {
        const auto value = header.substr(status + 8);
        if (value.substr(0, value.find_first_of("\r\n")) != "completed") {
            return false;
        }
    }
    const auto start = header.find("exit_code: ");
    if (start == kimix::string_view::npos || (start && header[start - 1] != '\n')) {
        return false;
    }
    const auto code = header.substr(start + 11);
    if (code.substr(0, code.find_first_of("\r\n")) != "0") {
        return false;
    }
    for (kimix::string_view marker : {"Ran 0 tests", "no tests ran", "no tests collected",
                                     "FAILED (", "No tests were found", "BUILD FAILURE",
                                     ":test NO-SOURCE", ":test SKIPPED", ":test UP-TO-DATE",
                                     "Traceback (most recent call last)"}) {
        if (result.find(marker) != kimix::string_view::npos) {
            return false;
        }
    }
    if (has_positive_count(result, " failed") || has_positive_count(result, " error")) {
        return false;
    }
    if (kind == check_kind::pytest) {
        return has_positive_count(result, " passed");
    }
    if (kind == check_kind::ctest) {
        // CTest can return 0 for usage, discovery-only runs and an empty directory.
        return count_after(result, "100% tests passed, 0 tests failed out of ") > 0;
    }
    if (kind == check_kind::unittest) {
        const int ran = count_after(result, "Ran ");
        const int skipped = count_after(result, "skipped=");
        return ran > 0 && ran > skipped;
    }
    if (kind == check_kind::maven) {
        bool ran_tests = false;
        size_t pos;
        while ((pos = result.find("Tests run: ")) != kimix::string_view::npos) {
            result.remove_prefix(pos);
            const auto line = result.substr(0, result.find_first_of("\r\n"));
            const int ran = count_after(line, "Tests run: ");
            const int skipped = count_after(line, "Skipped: ");
            if (count_after(line, "Failures: ") != 0 || count_after(line, "Errors: ") != 0 ||
                skipped < 0 || skipped > ran) {
                return false;
            }
            ran_tests = ran > skipped;
            result.remove_prefix(line.size());
        }
        return ran_tests;
    }
    return true;
}

std::pair<bool, bool>
classify_turn_tool_calls(kimix::span<const kimix::llm::Message> turn_history) {
    bool has_edits = false;
    bool has_verification = false;
    kimix::set<kimix::string> failed;
    for (size_t index = 0; index < turn_history.size(); ++index) {
        const auto &msg = turn_history[index];
        if (msg.role != "assistant" || msg.tool_calls.empty()) {
            continue;
        }
        // Concurrent tools in one assistant step have no guaranteed ordering.
        bool edited = false;
        for (const auto &tc : msg.tool_calls) {
            if (is_edit_tool(tc.name) || tc.name == "apply_patch") {
                edited = true;
                break;
            }
        }
        if (edited) {
            has_edits = true;
            has_verification = false;
            failed.clear();
            continue;
        }
        for (const auto &tc : msg.tool_calls) {
            if (!has_edits || !is_shell_tool(tc.name) || tc.id.empty()) {
                continue;
            }
            auto command = taxonomy_first_string(tc.arguments, taxonomy_span(kCommandParamKeys));
            if (!command) {
                continue;
            }
            kimix::string_view result;
            for (size_t j = index + 1; j < turn_history.size() && turn_history[j].role == "tool"; ++j) {
                if (turn_history[j].tool_call_id == tc.id) {
                    result = turn_history[j].content;
                    break;
                }
            }
            check_kind kind = check_kind::ordinary;
            if (!verification_command(*command, kind)) {
                continue;
            }
            if (passed_check(result, kind)) {
                has_verification = true;
                failed.erase(*command);
            } else {
                failed.insert(*command);
            }
        }
    }
    return {has_edits, has_verification && failed.empty()};
}

} // namespace src_agent_verification_gate
using namespace src_agent_verification_gate;

kimix::string verification_gate_unfinished_todos_reason(
    kimix::span<const todo_item> todos) {
    kimix::vector<const todo_item *> unfinished;
    collect_unfinished(todos, unfinished);
    kimix::string out = "Unfinished todo_list tasks remain:";
    for (size_t i = 0; i < unfinished.size(); ++i) {
        if (i == static_cast<size_t>(kVerificationGateMaxUnfinishedListed)) {
            out += "\n- … and ";
            out += std::to_string(unfinished.size() -
                                  kVerificationGateMaxUnfinishedListed);
            out += " more";
            break;
        }
        out += "\n- [";
        out.append(builtin_tools::todo::status_name(unfinished[i]->status));
        out += "] ";
        out += unfinished[i]->content;
    }
    return out;
}

kimix::string_view verification_gate_unverified_edits_reason() noexcept {
    return "You modified code this turn but ran no verification "
           "(no tests/check commands). "
           "Run the project's tests or a verification command before finishing.";
}

kimix::string verification_gate_nudge_text(kimix::span<const kimix::string> reasons,
                                           int32_t nudge, int32_t max_nudges) {
    kimix::string out =
        "The turn cannot finish yet — verification gate findings:\n\n";
    for (size_t i = 0; i < reasons.size(); ++i) {
        if (i != 0) {
            out += "\n\n";
        }
        out += reasons[i];
    }
    out += "\n\nAddress the findings above, then finish. (nudge ";
    out += std::to_string(nudge);
    out += "/";
    out += std::to_string(max_nudges);
    out += " this turn)";
    return out;
}

bool VerificationGate::todolist_marks_done(kimix::string_view arguments_json) {
    // verification_gate.py:88-105.
    if (arguments_json.empty()) {
        return false;
    }
    kimix::string buf(arguments_json);
    yyjson_doc *doc = yyjson_read_opts(buf.data(), buf.size(), 0,
                                       &kimix::llm::kYYJsonAlcMi, nullptr);
    if (doc == nullptr) {
        return false;
    }
    bool marks_done = false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (root != nullptr && yyjson_is_obj(root)) {
        yyjson_val *todos = yyjson_obj_get(root, "todos");
        if (todos == nullptr) {
            todos = yyjson_obj_get(root, "items");
        }
        if (todos != nullptr) {
            // A single dict is treated as a one-element list.
            auto marks = [](yyjson_val *t) {
                if (!yyjson_is_obj(t)) {
                    return false;
                }
                yyjson_val *status = yyjson_obj_get(t, "status");
                if (status == nullptr || !yyjson_is_str(status)) {
                    return false;
                }
                const kimix::string_view v(yyjson_get_str(status),
                                           yyjson_get_len(status));
                return v == "done" || v == "completed";
            };
            if (yyjson_is_arr(todos)) {
                size_t idx = 0;
                size_t max = 0;
                yyjson_val *t = nullptr;
                yyjson_arr_foreach(todos, idx, max, t) {
                    if (marks(t)) {
                        marks_done = true;
                        break;
                    }
                }
            } else if (yyjson_is_obj(todos)) {
                marks_done = marks(todos);
            }
        }
    }
    yyjson_doc_free(doc);
    return marks_done;
}

kimix::optional<kimix::string>
VerificationGate::check(const kimix::vector<kimix::llm::Message> &history,
                        kimix::span<const todo_item> todos) {
    // verification_gate.py:111-152.
    if (_nudges >= _max_nudges) {
        return kimix::optional<kimix::string>();
    }

    kimix::vector<kimix::string> reasons;

    // Condition 1: unfinished todos.
    kimix::vector<const todo_item *> unfinished;
    collect_unfinished(todos, unfinished);
    if (!unfinished.empty()) {
        reasons.push_back(
            verification_gate_unfinished_todos_reason(todos));
    }

    // Condition 2: edits this turn but no verification-class call.
    // Turn scope: the suffix after the most recent REAL user message
    // (verification_gate.py:48-63).
    size_t start = 0;
    for (size_t idx = history.size(); idx > 0; --idx) {
        const kimix::llm::Message &msg = history[idx - 1];
        if (msg.role == "user" && !is_system_reminder_message(msg) &&
            !msg.content.starts_with("[loop-recovery]")) {
            start = idx;
            break;
        }
    }
    const auto [has_edits, has_verification] = classify_turn_tool_calls(
        kimix::span<const kimix::llm::Message>(history).subspan(start));
    if (has_edits && !has_verification) {
        reasons.emplace_back(verification_gate_unverified_edits_reason());
    }

    if (reasons.empty()) {
        return kimix::optional<kimix::string>();
    }

    ++_nudges;
    return verification_gate_nudge_text(reasons, _nudges, _max_nudges);
}

} // namespace kimix::agent
