// Test for the native C++ built-in tools' locked atomic I/O (Phase 3).
// This test covers:
// - Write overwrite concurrency (N threads, 256 KiB payloads -> whole-file result)
// - Write append concurrency (existing + missing target, every chunk once)
// - Write injected-old_text regression through the new kernel path
// - Edit + Write serialization (complete valid final state, no torn mix)
// - Plan tools concurrency (WritePlan append + EditPlan replace + ReadPlan)
// - Read vs Write torn-read check (readers see only whole payload A or B)
// - Workflow apply (copy mode + git worktree mode, ignored dirs, no temp leftovers)
// - Output-path writer (job_output export_to_file) concurrent with readers
// - Read tool native_io statuses + lock release

#include "ut/ut.hpp"

#include "builtin_tools/edit_tool.h"
#include "builtin_tools/job_output_tool.h"
#include "builtin_tools/plan_tool.h"
#include "builtin_tools/process_runner.h"
#include "builtin_tools/read_tool.h"
#include "builtin_tools/tool.h"
#include "builtin_tools/workflow_tool.h"
#include "builtin_tools/write_tool.h"

#include <runtime/fs/atomic_file.h>
#include <runtime/fs/fs_types.h>
#include <runtime/fs/path_util.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <initializer_list>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <system_error>

using namespace boost::ut;
using namespace boost::ut::literals;
using namespace kimix::builtin_tools;

namespace tests_unit_builtin_tools_test_fs_tool_io {

using kimix::filesystem::path;
namespace fs = kimix::runtime::fs;

inline path make_root(const char *tag) {
    static std::atomic<uint64_t> counter{0};
    const uint64_t n = counter.fetch_add(1u) + 1u;
    const uint64_t stamp = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    std::error_code ec;
    path base = kimix::filesystem::temp_directory_path(ec);
    if (ec || base.empty()) {
        base = path(".");
    }
    path dir = base / (std::string("kimix_fs_tool_") + tag + "_" +
                       std::to_string(stamp) + "_" + std::to_string(n));
    kimix::filesystem::remove_all(dir, ec);
    ec.clear();
    kimix::filesystem::create_directories(dir, ec);
    return dir;
}

struct temp_root {
    path dir;
    explicit temp_root(const char *tag) : dir(make_root(tag)) {}
    ~temp_root() {
        std::error_code ec;
        kimix::filesystem::remove_all(dir, ec);
    }
    temp_root(const temp_root &) = delete;
    temp_root &operator=(const temp_root &) = delete;
};

inline std::string to_std(const kimix::string &s) {
    return std::string(s.data(), s.size());
}

inline kimix::string kstr(const std::string &s) {
    return kimix::string(s.data(), s.size());
}

inline std::string path_utf8(const path &p) {
    return to_std(fs::path_to_utf8(p));
}

inline void put_file(const path &p, const std::string &content) {
    std::error_code ec;
    if (!p.parent_path().empty()) {
        kimix::filesystem::create_directories(p.parent_path(), ec);
    }
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!content.empty()) {
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
}

inline std::string get_file(const path &p) {
    fs::read_file_result r = fs::read_file_bytes_path(p);
    if (!r.ok()) {
        return {};
    }
    return std::string(reinterpret_cast<const char *>(r.data.data()),
                       r.data.size());
}

inline int count_tmp_recursive(const path &dir) {
    int n = 0;
    std::error_code ec;
    for (auto it = kimix::filesystem::recursive_directory_iterator(dir, ec);
         !ec && it != kimix::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
        const kimix::string name = fs::path_to_utf8(it->path().filename());
        if (name.size() >= 4 && name.compare(name.size() - 4, 4, ".tmp") == 0) {
            ++n;
        }
    }
    return n;
}

template <typename ToolT>
ToolParams result_of(ToolT &tool) {
    if constexpr (requires { tool.last_result(); }) {
        return tool.last_result();
    } else {
        ToolParams result;
        const kimix::vector<char> &raw = tool.serialized_result();
        (void)result.deserialize(kimix::span<char const>(raw.data(), raw.size()));
        return result;
    }
}

template <typename ToolT>
std::string status_of(ToolT &tool) {
    ToolParams r = result_of(tool);
    const ValueElement *el = r.get("status");
    if (el == nullptr || !el->is_string()) {
        return {};
    }
    return to_std(el->as_string());
}

template <typename ToolT>
std::string message_of(ToolT &tool) {
    ToolParams r = result_of(tool);
    const ValueElement *el = r.get("message");
    if (el == nullptr || !el->is_string()) {
        return {};
    }
    return to_std(el->as_string());
}

template <typename Fn>
bool run_with_timeout(Fn &&fn, int timeout_ms) {
    std::atomic<bool> done{false};
    std::thread t([&] {
        fn();
        done.store(true, std::memory_order_release);
    });
    constexpr int step = 5;
    for (int waited = 0; waited <= timeout_ms; waited += step) {
        if (done.load(std::memory_order_acquire)) {
            t.join();
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(step));
    }
    if (done.load(std::memory_order_acquire)) {
        t.join();
        return true;
    }
    t.detach();
    return false;
}

inline std::string repeat_char(char c, size_t n) {
    return std::string(n, c);
}

inline bool git_run(const path &cwd, std::initializer_list<const char *> args) {
    proc::run_options opts;
    opts.argv.push_back("git");
    for (const char *a : args) {
        opts.argv.push_back(a);
    }
    opts.working_directory = kstr(path_utf8(cwd));
    opts.timeout_ms = 30000;
    const proc::run_result rr = proc::run_process(opts);
    return rr.exit_code.has_value() && *rr.exit_code == 0;
}

} // namespace tests_unit_builtin_tools_test_fs_tool_io
using namespace tests_unit_builtin_tools_test_fs_tool_io;

int main(int argc, char *argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(
        argc, const_cast<const char **>(argv));

    // ------------------------------------------------------------------
    // 1. Write overwrite concurrency
    // ------------------------------------------------------------------
    "write_overwrite_concurrency"_test = [] {
        temp_root rt("write_over");
        Session session;
        session.work_dir = kstr(path_utf8(rt.dir));
        session.native_io = true;
        constexpr int kThreads = 8;
        constexpr size_t kSize = 256 * 1024;
        std::vector<std::string> payloads;
        for (int i = 0; i < kThreads; ++i) {
            payloads.emplace_back(kSize, static_cast<char>('A' + i));
        }
        std::vector<std::string> statuses(kThreads);
        const bool finished = run_with_timeout(
            [&] {
                std::vector<std::thread> threads;
                for (int i = 0; i < kThreads; ++i) {
                    threads.emplace_back([&, i] {
                        write::Write w(&session);
                        ToolParams p;
                        p.values["file_path"] =
                            ValueElement::make_string("shared.bin");
                        p.values["content"] =
                            ValueElement::make_string(kstr(payloads[i]));
                        tool_invoke(w, &p);
                        statuses[i] = status_of(w);
                    });
                }
                for (auto &t : threads) {
                    t.join();
                }
            },
            120000);
        expect(finished);
        for (int i = 0; i < kThreads; ++i) {
            expect(statuses[i] == "ok") << statuses[i];
        }
        const std::string final_content = get_file(rt.dir / "shared.bin");
        expect(final_content.size() == kSize);
        bool matches_one = false;
        for (const std::string &pl : payloads) {
            if (final_content == pl) {
                matches_one = true;
            }
        }
        expect(matches_one);
        expect(count_tmp_recursive(rt.dir) == 0);
    };

    // ------------------------------------------------------------------
    // 2. Write append concurrency (existing + missing target)
    // ------------------------------------------------------------------
    "write_append_concurrency"_test = [] {
        auto run_case = [](temp_root &rt, bool seed_existing) {
            Session session;
            session.work_dir = kstr(path_utf8(rt.dir));
            session.native_io = true;
            const path target = rt.dir / "append.bin";
            if (seed_existing) {
                put_file(target, "base\n");
            }
            constexpr int kThreads = 8;
            constexpr int kChunks = 3;
            std::vector<std::string> statuses(kThreads * kChunks);
            std::vector<uint64_t> written(kThreads * kChunks);
            std::vector<uint64_t> expected(kThreads * kChunks);
            const bool finished = run_with_timeout(
                [&] {
                    std::vector<std::thread> threads;
                    for (int t = 0; t < kThreads; ++t) {
                        threads.emplace_back([&, t] {
                            for (int c = 0; c < kChunks; ++c) {
                                const int idx = t * kChunks + c;
                                std::string chunk =
                                    "BEGIN-" + std::to_string(t) + "-" +
                                    std::to_string(c) + "-" +
                                    repeat_char(static_cast<char>('a' + t), 1024) +
                                    "-END-" + std::to_string(t) + "-" +
                                    std::to_string(c) + "\n";
                                write::Write w(&session);
                                ToolParams p;
                                p.values["file_path"] =
                                    ValueElement::make_string("append.bin");
                                p.values["content"] =
                                    ValueElement::make_string(kstr(chunk));
                                p.values["mode"] = ValueElement::make_string("append");
                                tool_invoke(w, &p);
                                statuses[idx] = status_of(w);
                                ToolParams res = result_of(w);
                                const ValueElement *wb = res.get("written_bytes");
                                const ValueElement *es = res.get("expected_size");
                                written[idx] = wb != nullptr && wb->is_uint()
                                                   ? wb->as_uint()
                                                   : 0u;
                                expected[idx] = es != nullptr && es->is_uint()
                                                    ? es->as_uint()
                                                    : 0u;
                            }
                        });
                    }
                    for (auto &t : threads) {
                        t.join();
                    }
                },
                120000);
            expect(finished);
            for (int i = 0; i < kThreads * kChunks; ++i) {
                expect(statuses[i] == "ok") << statuses[i];
                expect(written[i] == expected[i]);
                expect(written[i] > 0u);
            }
            const std::string content = get_file(target);
            size_t expected_size = seed_existing ? 5u : 0u;
            for (int t = 0; t < kThreads; ++t) {
                for (int c = 0; c < kChunks; ++c) {
                    const std::string begin =
                        "BEGIN-" + std::to_string(t) + "-" + std::to_string(c) + "-";
                    const std::string end =
                        "-END-" + std::to_string(t) + "-" + std::to_string(c) + "\n";
                    const size_t p1 = content.find(begin);
                    expect(p1 != std::string::npos);
                    if (p1 != std::string::npos) {
                        expect(content.find(begin, p1 + 1) == std::string::npos);
                    }
                    const size_t p2 = content.find(end);
                    expect(p2 != std::string::npos);
                    if (p2 != std::string::npos) {
                        expect(content.find(end, p2 + 1) == std::string::npos);
                    }
                    expected_size += begin.size() + 1024u + end.size();
                }
            }
            expect(content.size() == expected_size);
            if (seed_existing) {
                expect(content.rfind("base\n", 0) == 0);
            }
            expect(count_tmp_recursive(rt.dir) == 0);
        };
        temp_root existing("append_existing");
        run_case(existing, true);
        temp_root missing("append_missing");
        run_case(missing, false);
    };

    // ------------------------------------------------------------------
    // 3. Injected old_text regression (existing size-mismatch contract)
    // ------------------------------------------------------------------
    "write_injected_old_text_regression"_test = [] {
        temp_root rt("write_injected");
        put_file(rt.dir / "a.txt", "BB");
        Session session;
        session.work_dir = kstr(path_utf8(rt.dir));
        session.native_io = true;
        write::Write w(&session);
        ToolParams p;
        p.values["file_path"] = ValueElement::make_string("a.txt");
        p.values["content"] = ValueElement::make_string("extra");
        p.values["mode"] = ValueElement::make_string("append");
        p.values["file_existed"] = ValueElement::make_bool(true);
        p.values["old_text"] = ValueElement::make_string("BASE");
        tool_invoke(w, &p);
        expect(status_of(w) == "invalid_input");
        const std::string msg = message_of(w);
        expect(msg.find("Write verification failed (size mismatch): expected 9 "
                        "bytes, got 7 bytes. Path: a.txt") != std::string::npos)
            << msg;
        expect(msg.find("Verified: size matches.") == std::string::npos);
        expect(get_file(rt.dir / "a.txt") == "BBextra");
        expect(count_tmp_recursive(rt.dir) == 0);
    };

    // ------------------------------------------------------------------
    // 4. Edit + Write serialization
    // ------------------------------------------------------------------
    "edit_write_serialization"_test = [] {
        temp_root rt("edit_write");
        const path target = rt.dir / "race.txt";
        constexpr size_t kBody = 2048;
        auto payload = [&](const std::string &token, char fill) {
            return "P:" + token + "\nMARK1" + repeat_char(fill, kBody) +
                   "\nEND:" + token + "\n";
        };
        put_file(target, payload("w0", 'a'));
        Session session;
        session.work_dir = kstr(path_utf8(rt.dir));
        session.native_io = true;

        std::vector<std::string> write_statuses;
        std::vector<std::string> edit_statuses;
        std::mutex status_mutex;
        const bool finished = run_with_timeout(
            [&] {
                std::vector<std::thread> threads;
                for (int t = 0; t < 2; ++t) {
                    threads.emplace_back([&, t] {
                        const std::string token = t == 0 ? "w0" : "w1";
                        const char fill = t == 0 ? 'a' : 'b';
                        const std::string body = payload(token, fill);
                        for (int i = 0; i < 25; ++i) {
                            write::Write w(&session);
                            ToolParams p;
                            p.values["file_path"] =
                                ValueElement::make_string("race.txt");
                            p.values["content"] =
                                ValueElement::make_string(kstr(body));
                            tool_invoke(w, &p);
                            std::lock_guard<std::mutex> lock(status_mutex);
                            write_statuses.push_back(status_of(w));
                        }
                    });
                }
                threads.emplace_back([&] {
                    edit::Edit e(&session);
                    for (int i = 0; i < 30; ++i) {
                        const bool forward = (i % 2) == 0;
                        ToolParams p;
                        p.values["file_path"] =
                            ValueElement::make_string("race.txt");
                        p.values["old_string"] = ValueElement::make_string(
                            forward ? "MARK1" : "MARK2");
                        p.values["new_string"] = ValueElement::make_string(
                            forward ? "MARK2" : "MARK1");
                        p.values["allow_fuzzy"] = ValueElement::make_bool(false);
                        tool_invoke(e, &p);
                        std::string st = status_of(e);
                        if (st == "ok" || st == "invalid_input") {
                            std::lock_guard<std::mutex> lock(status_mutex);
                            edit_statuses.push_back(st);
                        } else {
                            std::lock_guard<std::mutex> lock(status_mutex);
                            edit_statuses.push_back("bad:" + st);
                        }
                    }
                });
                for (auto &t : threads) {
                    t.join();
                }
            },
            120000);
        expect(finished);
        expect(write_statuses.size() == 50u);
        for (const auto &s : write_statuses) {
            expect(s == "ok") << s;
        }
        expect(edit_statuses.size() == 30u);
        for (const auto &s : edit_statuses) {
            expect(s == "ok" || s == "invalid_input") << s;
        }
        const std::string final_content = get_file(target);
        const size_t nl = final_content.find('\n');
        expect(nl != std::string::npos);
        if (nl != std::string::npos) {
            expect(final_content.rfind("P:", 0) == 0);
            const std::string token =
                final_content.substr(2, nl - 2);
            expect(token == "w0" || token == "w1") << token;
            const char fill = token == "w0" ? 'a' : 'b';
            const std::string header = "P:" + token + "\n";
            const std::string footer = "\nEND:" + token + "\n";
            expect(final_content.size() == header.size() + 5 + kBody + footer.size());
            expect(final_content.rfind(header, 0) == 0);
            expect(final_content.size() >= footer.size() &&
                   final_content.compare(final_content.size() - footer.size(),
                                         footer.size(), footer) == 0);
            const std::string middle =
                final_content.substr(header.size(), 5 + kBody);
            expect(middle.rfind("MARK1", 0) == 0 || middle.rfind("MARK2", 0) == 0);
            bool fill_ok = true;
            for (size_t i = 5; i < middle.size(); ++i) {
                if (middle[i] != fill) {
                    fill_ok = false;
                }
            }
            expect(fill_ok);
        }
        expect(count_tmp_recursive(rt.dir) == 0);
    };

    // ------------------------------------------------------------------
    // 5. Plan tools concurrency
    // ------------------------------------------------------------------
    "plan_tools_concurrency"_test = [] {
        temp_root rt("plan_conc");
        const path plan_file = rt.dir / "plan.md";
        put_file(plan_file, "ZZZ\n");
        Session session;
        session.plan_enabled = true;
        session.native_io = true;
        session.plan_path = kstr(path_utf8(plan_file));

        constexpr int kAppendThreads = 3;
        constexpr int kAppends = 8;
        std::vector<std::string> append_statuses;
        std::vector<std::string> edit_statuses;
        std::vector<std::string> read_statuses;
        std::vector<std::string> torn;
        std::mutex out_mutex;
        const bool finished = run_with_timeout(
            [&] {
                std::vector<std::thread> threads;
                for (int t = 0; t < kAppendThreads; ++t) {
                    threads.emplace_back([&, t] {
                        for (int i = 0; i < kAppends; ++i) {
                            plan::WritePlan wp(&session);
                            ToolParams p;
                            const std::string chunk = "CH-" + std::to_string(t) +
                                                      "-" + std::to_string(i) +
                                                      "-END\n";
                            p.values["content"] =
                                ValueElement::make_string(kstr(chunk));
                            p.values["mode"] = ValueElement::make_string("append");
                            tool_invoke(wp, &p);
                            std::lock_guard<std::mutex> lock(out_mutex);
                            append_statuses.push_back(status_of(wp));
                        }
                    });
                }
                threads.emplace_back([&] {
                    plan::EditPlan ep(&session);
                    for (int i = 0; i < 16; ++i) {
                        const bool forward = (i % 2) == 0;
                        ToolParams item;
                        item.values["old"] = ValueElement::make_string(
                            forward ? "ZZZ" : "YYY");
                        item.values["new"] = ValueElement::make_string(
                            forward ? "YYY" : "ZZZ");
                        ToolParams p;
                        p.values["edit"] = ValueElement::make_object(
                            kimix::shared_ptr<ToolParams>(
                                new ToolParams(std::move(item))));
                        tool_invoke(ep, &p);
                        std::lock_guard<std::mutex> lock(out_mutex);
                        edit_statuses.push_back(status_of(ep));
                    }
                });
                for (int r = 0; r < 2; ++r) {
                    threads.emplace_back([&] {
                        for (int i = 0; i < 25; ++i) {
                            plan::ReadPlan rp(&session);
                            ToolParams p;
                            tool_invoke(rp, &p);
                            ToolParams res = result_of(rp);
                            std::string st;
                            std::string problem;
                            if (const ValueElement *el = res.get("status");
                                el != nullptr && el->is_string()) {
                                st = to_std(el->as_string());
                            }
                            if (st == "ok") {
                                const ValueElement *out_el = res.get("output");
                                const std::string out =
                                    out_el != nullptr && out_el->is_string()
                                        ? to_std(out_el->as_string())
                                        : std::string();
                                if (out.find("ZZZ") == std::string::npos &&
                                    out.find("YYY") == std::string::npos) {
                                    problem = "marker missing";
                                }
                                size_t pos = out.find("CH-");
                                while (pos != std::string::npos && problem.empty()) {
                                    // Expect CH-<digit>-<digit>-END\n complete.
                                    size_t q = pos + 3;
                                    if (q >= out.size() ||
                                        out[q] < '0' || out[q] > '9') {
                                        problem = "partial CH token";
                                        break;
                                    }
                                    while (q < out.size() && out[q] >= '0' &&
                                           out[q] <= '9') {
                                        ++q;
                                    }
                                    if (q >= out.size() || out[q] != '-') {
                                        problem = "partial CH token 2";
                                        break;
                                    }
                                    ++q;
                                    if (q >= out.size() ||
                                        out[q] < '0' || out[q] > '9') {
                                        problem = "partial CH token 3";
                                        break;
                                    }
                                    while (q < out.size() && out[q] >= '0' &&
                                           out[q] <= '9') {
                                        ++q;
                                    }
                                    if (q + 5 > out.size() ||
                                        out.compare(q, 5, "-END\n") != 0) {
                                        problem = "partial CH token 4";
                                        break;
                                    }
                                    pos = out.find("CH-", q);
                                }
                            } else {
                                problem = "status " + st;
                            }
                            std::lock_guard<std::mutex> lock(out_mutex);
                            read_statuses.push_back(st);
                            if (!problem.empty()) {
                                torn.push_back(problem);
                            }
                        }
                    });
                }
                for (auto &t : threads) {
                    t.join();
                }
            },
            120000);
        expect(finished);
        for (const auto &s : append_statuses) {
            expect(s == "ok") << s;
        }
        for (const auto &s : edit_statuses) {
            expect(s == "ok" || s == "invalid_input") << s;
        }
        expect(read_statuses.size() == 50u);
        for (const auto &s : read_statuses) {
            expect(s == "ok") << s;
        }
        for (const auto &p : torn) {
            expect(false) << p;
        }
        const std::string plan = get_file(plan_file);
        for (int t = 0; t < kAppendThreads; ++t) {
            for (int i = 0; i < kAppends; ++i) {
                const std::string token =
                    "CH-" + std::to_string(t) + "-" + std::to_string(i) + "-END\n";
                const size_t p = plan.find(token);
                expect(p != std::string::npos) << token;
                if (p != std::string::npos) {
                    expect(plan.find(token, p + 1) == std::string::npos);
                }
            }
        }
        expect(plan.find("ZZZ\n") != std::string::npos ||
               plan.find("YYY\n") != std::string::npos);
        expect(count_tmp_recursive(rt.dir) == 0);
    };

    // ------------------------------------------------------------------
    // 6. Read vs Write torn-read check
    // ------------------------------------------------------------------
    "read_write_torn_read_check"_test = [] {
        temp_root rt("torn_read");
        const path target = rt.dir / "torn.bin";
        const std::string payload_a = repeat_char('A', 65536) + "\nEND-A\n";
        const std::string payload_b = repeat_char('B', 65536) + "\nEND-B\n";
        put_file(target, payload_a);
        Session session;
        session.work_dir = kstr(path_utf8(rt.dir));
        session.native_io = true;

        std::atomic<bool> done{false};
        std::atomic<int> bad_reads{0};
        std::atomic<int> good_reads{0};
        std::vector<std::string> write_statuses(30);
        const bool finished = run_with_timeout(
            [&] {
                std::vector<std::thread> threads;
                threads.emplace_back([&] {
                    for (int i = 0; i < 30; ++i) {
                        write::Write w(&session);
                        ToolParams p;
                        p.values["file_path"] =
                            ValueElement::make_string("torn.bin");
                        p.values["content"] = ValueElement::make_string(
                            kstr(i % 2 == 0 ? payload_b : payload_a));
                        tool_invoke(w, &p);
                        write_statuses[i] = status_of(w);
                        // Small gap between writes so concurrent lock-free
                        // readers are not holding the old target open at every
                        // replace attempt (Windows MoveFileExW semantics).
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(2));
                    }
                    done.store(true, std::memory_order_release);
                });
                for (int r = 0; r < 2; ++r) {
                    threads.emplace_back([&] {
                        while (!done.load(std::memory_order_acquire)) {
                            fs::read_file_result rr =
                                fs::read_file_bytes_path(target);
                            if (!rr.ok()) {
                                bad_reads.fetch_add(1);
                                continue;
                            }
                            const std::string content(
                                reinterpret_cast<const char *>(rr.data.data()),
                                rr.data.size());
                            if (content == payload_a || content == payload_b) {
                                good_reads.fetch_add(1);
                            } else {
                                bad_reads.fetch_add(1);
                            }
                            // Space reads out: a tight open/read/close loop
                            // would hold the old target open at every one of
                            // the 5 replace attempts (MoveFileExW fails with
                            // ERROR_ACCESS_DENIED while any handle is open).
                            std::this_thread::sleep_for(
                                std::chrono::milliseconds(12));
                        }
                    });
                }
                for (auto &t : threads) {
                    t.join();
                }
            },
            120000);
        expect(finished);
        expect(bad_reads.load() == 0);
        expect(good_reads.load() > 0);
        for (const auto &s : write_statuses) {
            expect(s == "ok") << s;
        }
        const std::string final_content = get_file(target);
        expect(final_content == payload_a || final_content == payload_b);
        expect(count_tmp_recursive(rt.dir) == 0);
    };

    // ------------------------------------------------------------------
    // 7. Workflow apply (copy mode + git worktree mode)
    // ------------------------------------------------------------------
    "workflow_apply_copy_mode"_test = [] {
        temp_root rt("wf_copy");
        const path src = rt.dir / "src";
        const path dst = rt.dir / "dst";
        put_file(src / "a.txt", "src-a");
        put_file(src / "sub" / "deep" / "b.txt", "deep-b");
        put_file(src / "node_modules" / "x.js", "ignored");
        put_file(src / ".git" / "config", "ignored");
        put_file(src / "__pycache__" / "z.pyc", "ignored");
        put_file(dst / "a.txt", "old-a");
        put_file(dst / "keep.txt", "keep");

        workflow::workspace_hooks hooks = workflow::native_workspace_hooks();
        expect(static_cast<bool>(hooks.apply));
        workflow::sample_candidate cand;
        cand.index = 0;
        cand.work_dir = kstr(path_utf8(src));
        hooks.apply(cand, kstr(path_utf8(dst)), "copy");
        expect(get_file(dst / "a.txt") == "src-a");
        expect(get_file(dst / "sub" / "deep" / "b.txt") == "deep-b");
        expect(get_file(dst / "keep.txt") == "keep");
        std::error_code ec;
        expect(!kimix::filesystem::exists(dst / "node_modules", ec));
        expect(!kimix::filesystem::exists(dst / ".git", ec));
        expect(!kimix::filesystem::exists(dst / "__pycache__", ec));
        expect(count_tmp_recursive(rt.dir) == 0);
    };

    "workflow_apply_worktree_mode"_test = [] {
        temp_root rt("wf_worktree");
        const path repo = rt.dir / "repo";
        const path main = rt.dir / "main";
        {
            std::error_code ec;
            kimix::filesystem::create_directories(repo, ec);
        }
        put_file(repo / "a.txt", "v1");
        put_file(repo / "del.txt", "bye");
        if (!git_run(repo, {"init"})) {
            return; // git unavailable: documented environment guard
        }
        (void)git_run(repo, {"config", "user.email", "tests@example.com"});
        (void)git_run(repo, {"config", "user.name", "tests"});
        (void)git_run(repo, {"add", "a.txt", "del.txt"});
        if (!git_run(repo, {"commit", "--no-gpg-sign", "-m", "init"})) {
            return;
        }
        put_file(repo / "a.txt", "v2");
        std::error_code ec;
        kimix::filesystem::remove(repo / "del.txt", ec);
        put_file(repo / "new.txt", "new");

        put_file(main / "a.txt", "v1");
        put_file(main / "del.txt", "bye");

        workflow::workspace_hooks hooks = workflow::native_workspace_hooks();
        workflow::sample_candidate cand;
        cand.index = 0;
        cand.work_dir = kstr(path_utf8(repo));
        hooks.apply(cand, kstr(path_utf8(main)), "worktree");
        expect(get_file(main / "a.txt") == "v2");
        expect(!kimix::filesystem::exists(main / "del.txt", ec));
        expect(get_file(main / "new.txt") == "new");
        expect(count_tmp_recursive(rt.dir) == 0);
    };

    // ------------------------------------------------------------------
    // 8. Output-path writer concurrent with readers
    // ------------------------------------------------------------------
    "output_path_writer_torn_read"_test = [] {
        temp_root rt("outpath");
        const path target = rt.dir / "export.txt";
        const std::string payload_a = repeat_char('X', 32768) + "\nEND-X\n";
        const std::string payload_b = repeat_char('Y', 32768) + "\nEND-Y\n";
        put_file(target, payload_a);
        const std::string target_utf8 = path_utf8(target);

        std::atomic<bool> done{false};
        std::atomic<int> bad{0};
        std::atomic<int> good{0};
        std::atomic<int> export_failures{0};
        const bool finished = run_with_timeout(
            [&] {
                std::vector<std::thread> threads;
                threads.emplace_back([&] {
                    for (int i = 0; i < 30; ++i) {
                        const std::string &payload =
                            (i % 2 == 0) ? payload_b : payload_a;
                        if (!job_output::export_to_file(target_utf8,
                                                        kstr(payload))) {
                            export_failures.fetch_add(1);
                        }
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(2));
                    }
                    done.store(true, std::memory_order_release);
                });
                for (int r = 0; r < 2; ++r) {
                    threads.emplace_back([&] {
                        while (!done.load(std::memory_order_acquire)) {
                            fs::read_file_result rr =
                                fs::read_file_bytes_path(target);
                            if (!rr.ok()) {
                                bad.fetch_add(1);
                                continue;
                            }
                            const std::string content(
                                reinterpret_cast<const char *>(rr.data.data()),
                                rr.data.size());
                            if (content == payload_a || content == payload_b) {
                                good.fetch_add(1);
                            } else {
                                bad.fetch_add(1);
                            }
                            std::this_thread::sleep_for(
                                std::chrono::milliseconds(12));
                        }
                    });
                }
                for (auto &t : threads) {
                    t.join();
                }
            },
            120000);
        expect(finished);
        expect(bad.load() == 0);
        expect(good.load() > 0);
        expect(export_failures.load() == 0);
        const std::string final_content = get_file(target);
        expect(final_content == payload_a || final_content == payload_b);
        expect(count_tmp_recursive(rt.dir) == 0);
    };

    // ------------------------------------------------------------------
    // 9. Read tool native_io statuses + lock release
    // ------------------------------------------------------------------
    "read_tool_native_io_and_lock_release"_test = [] {
        temp_root rt("read_tool");
        put_file(rt.dir / "r.txt", "line1\nline2\n");
        std::error_code ec;
        kimix::filesystem::create_directories(rt.dir / "adir", ec);
        Session session;
        session.work_dir = kstr(path_utf8(rt.dir));
        session.native_io = true;

        read::Read tool(&session);
        {
            ToolParams p;
            p.values["file_path"] = ValueElement::make_string("r.txt");
            tool_invoke(tool, &p);
            ToolParams res = result_of(tool);
            expect(status_of(tool) == "ok");
            const ValueElement *out = res.get("output");
            expect(out != nullptr && out->is_string());
            if (out != nullptr && out->is_string()) {
                const std::string text = to_std(out->as_string());
                expect(text.find("line1") != std::string::npos);
                expect(text.find("line2") != std::string::npos);
            }
        }
        {
            ToolParams p;
            p.values["file_path"] = ValueElement::make_string("missing.txt");
            tool_invoke(tool, &p);
            expect(status_of(tool) == "not_found");
            expect(message_of(tool).find("file does not exist: missing.txt") !=
                   std::string::npos);
        }
        {
            ToolParams p;
            p.values["file_path"] = ValueElement::make_string("adir");
            tool_invoke(tool, &p);
            expect(status_of(tool) == "invalid_input");
            expect(message_of(tool).find("path is a directory: adir") !=
                   std::string::npos);
        }
        // The read lock must be released before returning: a subsequent
        // Write on the same path in the same thread must succeed.
        write::Write w(&session);
        ToolParams wp;
        wp.values["file_path"] = ValueElement::make_string("r.txt");
        wp.values["content"] = ValueElement::make_string("updated\n");
        tool_invoke(w, &wp);
        expect(status_of(w) == "ok");
        expect(get_file(rt.dir / "r.txt") == "updated\n");
        expect(count_tmp_recursive(rt.dir) == 0);
    };
}
