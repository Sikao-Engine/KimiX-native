// mem_git.cpp — Git probe, snapshots, and diff helpers over vendored reproc.

#include <runtime/memory/mem_git.h>
#include <runtime/memory/mem_hash.h>
#include <runtime/memory/mem_paths.h>

#include <reproc/reproc.h>
#include <xxhash.h>

#include <atomic>
#include <mutex>
#include <chrono>
#include <fstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#include <sys/stat.h>
#endif

namespace src_runtime_memory_mem_git {
using namespace kimix::runtime::memory;

static fs::path u8_to_path_f_git_git2(KStrView s) {
#ifdef _WIN32
    if (s.empty()) return fs::path();
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) {
        return fs::path(KStr(s.data(), s.size()).c_str());
    }
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), w.data(), n);
    return fs::path(w);
#else
    return fs::path(KStr(s.data(), s.size()));
#endif
}

static KStr path_to_u8_f_git_git2(const fs::path &p) {
#ifdef _WIN32
    const std::wstring &w = p.native();
    if (w.empty()) return KStr();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return KStr();
    KStr out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
#else
    const std::string &s = p.native();
    return KStr(s.data(), s.size());
#endif
}

static KStr native_path_str_f_git_git2(const fs::path &p) {
#ifdef _WIN32
    // Python str(Path) uses backslashes on Windows.
    fs::path q = p;
    return path_to_u8_f_git_git2(q);
#else
    return path_to_u8_f_git_git2(p);
#endif
}

static fs::path canonical_dir_f_git_git2(const fs::path &p, bool *ok_flag = nullptr) {
    std::error_code ec;
    fs::path c = fs::weakly_canonical(p, ec);
    if (ec) {
        c = fs::absolute(p, ec).lexically_normal();
    }
    if (ok_flag) *ok_flag = !ec;
    return c;
}

static bool is_ascii_word_f_git_git2(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

static bool ends_with_f_git_git2(KStrView s, KStrView suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

static KStr lower_ascii_f_git_git2(KStrView s) {
    KStr out(s.data(), s.size());
    for (size_t i = 0; i < out.size(); ++i) {
        if (out[i] >= 'A' && out[i] <= 'Z') out[i] = static_cast<char>(out[i] - 'A' + 'a');
    }
    return out;
}

static KStr trim_ws_f_git_git2(KStrView s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\n' || s[a] == '\r' || s[a] == '\f' || s[a] == '\v')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\n' || s[b - 1] == '\r' || s[b - 1] == '\f' || s[b - 1] == '\v')) --b;
    return KStr(s.data() + a, b - a);
}

static int64_t file_mtime_ns_f_git_git2(const fs::path &p) {
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA data;
    std::wstring w = u8_to_path_f_git_git2(path_to_u8_f_git_git2(p)).native();
    if (!GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &data)) return 0;
    unsigned long long ft = (static_cast<unsigned long long>(data.ftLastWriteTime.dwHighDateTime) << 32) |
                            static_cast<unsigned long long>(data.ftLastWriteTime.dwLowDateTime);
    long long win_ticks = static_cast<long long>(ft) - 116444736000000000LL; // Unix epoch in 100ns units
    return win_ticks * 100;
#else
    struct stat st;
    std::string sp = path_to_u8_f_git_git2(p).c_str();
    if (::stat(sp.c_str(), &st) != 0) return 0;
#if defined(__linux__)
    return static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL + static_cast<int64_t>(st.st_mtim.tv_nsec);
#else
    return static_cast<int64_t>(st.st_mtimespec.tv_sec) * 1000000000LL + static_cast<int64_t>(st.st_mtimespec.tv_nsec);
#endif
#endif
}

static bool read_whole_file_f_git_git2(const fs::path &p, KStr &out) {
    std::ifstream f(p, std::ios::binary);
    if (!f.is_open()) return false;
    f.seekg(0, std::ios::end);
    std::streamoff sz = f.tellg();
    if (sz < 0) { f.seekg(0); sz = 0; }
    f.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(sz));
    if (sz > 0) {
        f.read(out.data(), sz);
        std::streamsize got = f.gcount();
        out.resize(static_cast<size_t>(got > 0 ? got : 0));
    }
    return true;
}

static KStr ms_to_str_f_git_git2(const std::vector<char> &argv_storage_unused) = delete;

static std::vector<char *> make_argv_ptrs_f_git_git2(kimix::vector<KStr> &store, std::vector<char *> &ptrs) = delete;

static void build_char_argv_f_git_git2(const kimix::vector<KStr> &args, kimix::vector<KStr> &keep, kimix::vector<const char *> &out) {
    keep = args;
    out.clear();
    out.reserve(keep.size() + 1);
    for (size_t i = 0; i < keep.size(); ++i) {
        out.push_back(keep[i].c_str());
    }
    out.push_back(nullptr);
}

} // namespace src_runtime_memory_mem_git

using namespace src_runtime_memory_mem_git;

namespace kimix::runtime::memory {

GitRunResult run_git(const fs::path &cwd, const kimix::vector<KStr> &args, int timeout_ms) {
    GitRunResult res;
    kimix::vector<KStr> full;
    fs::path abs_cwd = fs::absolute(cwd);
    full.push_back("git");
    full.push_back("-C");
    full.push_back(path_to_u8_f_git_git2(abs_cwd));
    full.push_back("-c");
    full.push_back("core.quotepath=false");
    for (const auto &a : args) full.push_back(a);

    kimix::vector<const char *> argv;
    kimix::vector<KStr> argv_keep;
    build_char_argv_f_git_git2(full, argv_keep, argv);

    static std::atomic<uint64_t> counter{0};
    uint64_t nonce = counter.fetch_add(1);
    uint64_t tstamp = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#ifdef _WIN32
    unsigned long pid = static_cast<unsigned long>(_getpid());
#else
    unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    KStr tag = "repomem_git_" + int_to_kstr(static_cast<int64_t>(pid)) + "_" +
               int_to_kstr(static_cast<int64_t>(tstamp)) + "_" +
               int_to_kstr(static_cast<int64_t>(nonce));
    fs::path tmpdir = fs::temp_directory_path();
    fs::path out_path = tmpdir / u8_to_path_f_git_git2(KStr(tag + ".out"));
    fs::path err_path = tmpdir / u8_to_path_f_git_git2(KStr(tag + ".err"));
    fs::path in_path = tmpdir / u8_to_path_f_git_git2(KStr(tag + ".in"));

    KStr out_p_str = path_to_u8_f_git_git2(out_path);
    KStr err_p_str = path_to_u8_f_git_git2(err_path);
    KStr in_p_str = path_to_u8_f_git_git2(in_path);
    {
        std::ofstream empty_in(in_path, std::ios::binary | std::ios::trunc);
    }

    reproc_options opts{};
    KStr cwd_u8 = path_to_u8_f_git_git2(abs_cwd);
    opts.working_directory = cwd_u8.c_str();
    opts.env.behavior = REPROC_ENV_EXTEND;
    const char *env_extra[] = {
        "GIT_OPTIONAL_LOCKS=0",
        "GIT_TERMINAL_PROMPT=0",
        "LC_ALL=C",
        nullptr,
    };
    opts.env.extra = env_extra;
    opts.redirect.in.type = REPROC_REDIRECT_PATH;
    opts.redirect.in.path = in_p_str.c_str();
    opts.redirect.out.type = REPROC_REDIRECT_PATH;
    opts.redirect.out.path = out_p_str.c_str();
    opts.redirect.err.type = REPROC_REDIRECT_PATH;
    opts.redirect.err.path = err_p_str.c_str();
    opts.stop.first.action = REPROC_STOP_TERMINATE;
    opts.stop.first.timeout = 2000;
    opts.stop.second.action = REPROC_STOP_KILL;
    opts.stop.second.timeout = 1000;
    opts.stop.third.action = REPROC_STOP_NOOP;
    opts.stop.third.timeout = 0;

    reproc_t *proc = reproc_new();
    int r = reproc_start(proc, argv.data(), opts);
    if (r < 0) {
        res.code = -1;
        res.err = reproc_strerror(r);
        proc = reproc_destroy(proc);
        std::error_code ec;
        fs::remove(out_path, ec);
        fs::remove(err_path, ec);
        fs::remove(in_path, ec);
        return res;
    }
    int w = reproc_wait(proc, timeout_ms);
    if (w == REPROC_ETIMEDOUT || w < 0) {
        // Distinguish real negative exit status from error via wait_status if available; treat <= REPROC_ETIMEDOUT timeout carefully.
        if (w == REPROC_ETIMEDOUT) {
            res.code = -1;
            res.err = "git timed out";
        } else {
            // Query actual exit code via reproc_wait_status if process already exited; otherwise error code.
            int st_code = 0;
            int rws = reproc_wait_status(proc, 0, &st_code);
            if (rws == 0) {
                res.code = st_code;
            } else {
                res.code = -1;
                const char *es = reproc_strerror(w);
                if (es) res.err = es;
            }
        }
    } else {
        res.code = w;
    }
    proc = reproc_destroy(proc);

    KStr out_bytes, err_bytes;
    if (read_whole_file_f_git_git2(out_path, out_bytes)) res.out = out_bytes;
    if (read_whole_file_f_git_git2(err_path, err_bytes)) res.err.append(err_bytes);
    std::error_code ec;
    fs::remove(out_path, ec);
    fs::remove(err_path, ec);
    fs::remove(in_path, ec);
    return res;
}

} // namespace kimix::runtime::memory

namespace src_runtime_memory_mem_git2 {
using namespace kimix::runtime::memory;

static Res<GitRepo> probe_git_repo_inner_f_git_git2(const fs::path &work_dir);

} // namespace src_runtime_memory_mem_git2

using namespace src_runtime_memory_mem_git2;

namespace kimix::runtime::memory {

KStr canonical_remote_url(KStrView url) {
    KStr s = trim_ws_f_git_git2(url);
    if (s.empty()) return "";
    bool has_scheme = s.find("://") != KStr::npos;
    size_t at_pos = s.find('@');
    KStr host;
    KStr path;
    if (!has_scheme && at_pos != KStr::npos) {
        size_t colon_after_at = s.find(':', at_pos + 1);
        if (colon_after_at != KStr::npos) {
            KStr host_part = s.substr(at_pos + 1, colon_after_at - (at_pos + 1));
            path = s.substr(colon_after_at + 1);
            if (!host_part.empty() && host_part[0] == '[') {
                size_t rb = host_part.find(']');
                host = lower_ascii_f_git_git2(host_part.substr(0, rb == KStr::npos ? host_part.size() : rb + 1));
                KStr rest_port = rb != KStr::npos ? host_part.substr(rb + 1) : KStr();
                if (!rest_port.empty() && rest_port[0] == ':') {
                    KStr pv = rest_port.substr(1);
                    if (pv != "22" && !pv.empty()) host = host + ":" + pv;
                }
            } else {
                KStr hp = lower_ascii_f_git_git2(host_part);
                if (ends_with_f_git_git2(hp, ":22")) hp = hp.substr(0, hp.size() - 3);
                host = hp;
            }
        }
    } else if (has_scheme) {
        size_t sp = s.find("://");
        KStr rest = s.substr(sp + 3);
        size_t slash = rest.find('/');
        KStr host_port;
        if (slash == KStr::npos) { host_port = rest; path = ""; }
        else { host_port = rest.substr(0, slash); path = rest.substr(slash + 1); }
        size_t last_at = host_port.rfind('@');
        if (last_at != KStr::npos) host_port = host_port.substr(last_at + 1);
        host = lower_ascii_f_git_git2(host_port);
        if (ends_with_f_git_git2(host, ":22")) host = host.substr(0, host.size() - 3);
        else if (ends_with_f_git_git2(host, ":443")) host = host.substr(0, host.size() - 4);
    } else {
        KStr t = s;
        if (ends_with_f_git_git2(t, ".git")) t = t.substr(0, t.size() - 4);
        // strip('/') then lower
        size_t a = 0, b = t.size();
        while (a < b && t[a] == '/') ++a;
        while (b > a && t[b - 1] == '/') --b;
        return lower_ascii_f_git_git2(t.substr(a, b - a));
    }
    path = trim_ws_f_git_git2(path);
    if (ends_with_f_git_git2(path, "/")) path = path.substr(0, path.size() - 1);
    if (ends_with_f_git_git2(path, ".git")) path = path.substr(0, path.size() - 4);
    size_t pa = 0, pb = path.size();
    while (pa < pb && path[pa] == '/') ++pa;
    while (pb > pa && path[pb - 1] == '/') --pb;
    path = path.substr(pa, pb - pa);
    KStr pl = lower_ascii_f_git_git2(path);
    return pl.empty() ? host : (host + "/" + pl);
}

KStr path_utf8(const fs::path &p) { return path_to_u8_f_git_git2(p); }
fs::path fs_path_from_utf8(KStrView s) { return u8_to_path_f_git_git2(s); }

fs::path db_path_for_repo(const GitRepo &repo) {
    return repo.git_common_dir / "repomem" / "memory.db";
}

KStr tree_hash_for_commit(const fs::path &root, const KStr &sha) {
    // Commit tree hashes are immutable content-addressed facts -> cache by (root, sha).
    KStr key = path_to_u8_f_git_git2(root) + "\n" + sha;
    static std::mutex mu;
    static std::map<KStr, KStr> cache;
    {
        std::lock_guard<std::mutex> lk(mu);
        auto it = cache.find(key);
        if (it != cache.end()) return it->second;
    }
    GitRunResult r = run_git(root, {"rev-parse", sha + "^{tree}"});
    if (r.code != 0) return "";
    KStr s = trim_ws_f_git_git2(r.out);
    {
        std::lock_guard<std::mutex> lk(mu);
        if (cache.size() >= 8192) cache.clear();
        cache[key] = s;
    }
    return s;
}

Res<GitRepo> probe_git_repo(const fs::path &work_dir) {
    std::error_code ec;
    if (!fs::exists(work_dir, ec) || !fs::is_directory(work_dir, ec)) {
        return err_val<GitRepo>("not_a_git_repo", "Directory does not exist: " + path_to_u8_f_git_git2(work_dir));
    }
    fs::path wd = canonical_dir_f_git_git2(work_dir);
    KStr wd_str = native_path_str_f_git_git2(wd);
    GitRunResult r = run_git(wd, {
        "-C", wd_str, "rev-parse", "--is-inside-work-tree", "--is-bare-repository",
        "--path-format=absolute", "--show-toplevel", "--git-dir", "--git-common-dir"
    });
    kimix::vector<KStr> lines;
    if (r.code == 0) {
        size_t start = 0;
        for (size_t i = 0; i <= r.out.size(); ++i) {
            if (i == r.out.size() || r.out[i] == '\n') {
                KStr ln = trim_ws_f_git_git2(r.out.substr(start, i - start));
                if (!ln.empty()) lines.push_back(ln);
                start = i + 1;
            }
        }
    }
    bool used_fallback = false;
    if (r.code != 0 || lines.size() < 6) {
        GitRunResult r2 = run_git(wd, {
            "-C", wd_str, "rev-parse", "--is-inside-work-tree", "--is-bare-repository",
            "--show-toplevel", "--git-dir", "--git-common-dir"
        });
        if (r2.code != 0) {
            KStr msg = "RepoMem is only supported inside an initialized Git repository: " + wd_str;
            return err_val<GitRepo>("not_a_git_repo", msg, "{\"directory\":" + json_escape_string(wd_str) + "}");
        }
        lines.clear();
        size_t start = 0;
        for (size_t i = 0; i <= r2.out.size(); ++i) {
            if (i == r2.out.size() || r2.out[i] == '\n') {
                KStr ln = trim_ws_f_git_git2(r2.out.substr(start, i - start));
                if (!ln.empty()) lines.push_back(ln);
                start = i + 1;
            }
        }
        if (lines.size() < 5) {
            return err_val<GitRepo>("not_a_git_repo", "Could not read git repository metadata");
        }
        used_fallback = true;
    }
    KStr inside = lines[0];
    KStr bare = lines[1];
    // Note: lines[2] is show-toplevel; find indices depending on fallback (both have 5 non-rev lines).
    KStr top_s, gd_s, gcd_s;
    if (used_fallback || lines.size() >= 5) {
        // Non --path-format output order: is-inside, is-bare, show-toplevel, git-dir, git-common-dir.
        // With --path-format=absolute git also prints exactly these 5 path/bool lines -> total 5 or 6? Handle safely.
        if (lines.size() >= 5) {
            top_s = lines[2]; gd_s = lines[3]; gcd_s = lines[4];
        }
    }
    // Python reference checked len(lines) < 6 for --path-format branch then used lines[:5];
    // --path-format=absolute prints 5 values (bool, bool, top, gitdir, common) — handle both 5 and 6 safely.
    if (inside != "true" || bare == "true") {
        return err_val<GitRepo>("not_a_git_repo", bare == "true" ? "Bare repositories are not supported" : "Not inside a Git work tree");
    }
    auto parse_git_path = [&](const KStr &raw) -> fs::path {
        KStr s = trim_ws_f_git_git2(raw);
        if (s.size() >= 3 && s[0] == '/' && s[2] == '/' && ((s[1] >= 'A' && s[1] <= 'Z') || (s[1] >= 'a' && s[1] <= 'z'))) {
            s = KStr(1, s[1]) + ":/" + s.substr(3);
            if (s[0] >= 'a' && s[0] <= 'z') s[0] = static_cast<char>(s[0] - 'a' + 'A');
        }
        fs::path p = u8_to_path_f_git_git2(s);
        if (p.is_relative()) p = wd / p;
        return canonical_dir_f_git_git2(p);
    };
    fs::path root = parse_git_path(top_s);
    fs::path git_dir = parse_git_path(gd_s);
    fs::path git_common = parse_git_path(gcd_s);
    if (!fs::is_directory(root, ec) || !fs::exists(git_common, ec)) {
        return err_val<GitRepo>("not_a_git_repo", "Git repository metadata is missing or corrupt");
    }

    GitRepo repo;
    repo.work_dir = wd;
    repo.root = root;
    repo.git_dir = git_dir;
    repo.git_common_dir = git_common;

    // Remote URL & repo_id.
    GitRunResult rr = run_git(root, {"remote", "get-url", "origin"});
    KStr remote_url;
    if (rr.code == 0 && !trim_ws_f_git_git2(rr.out).empty()) {
        KStr t = trim_ws_f_git_git2(rr.out);
        size_t nl = t.find('\n');
        remote_url = nl == KStr::npos ? t : t.substr(0, nl);
    } else {
        GitRunResult r2 = run_git(root, {"remote"});
        if (r2.code == 0 && !trim_ws_f_git_git2(r2.out).empty()) {
            kimix::vector<KStr> names;
            size_t st = 0;
            for (size_t i = 0; i <= r2.out.size(); ++i) {
                if (i == r2.out.size() || r2.out[i] == '\n') {
                    KStr nm = trim_ws_f_git_git2(r2.out.substr(st, i - st));
                    if (!nm.empty()) names.push_back(nm);
                    st = i + 1;
                }
            }
            std::sort(names.begin(), names.end());
            if (!names.empty()) {
                GitRunResult r3 = run_git(root, {"remote", "get-url", names[0]});
                if (r3.code == 0 && !trim_ws_f_git_git2(r3.out).empty()) {
                    KStr t = trim_ws_f_git_git2(r3.out);
                    size_t nl = t.find('\n');
                    remote_url = nl == KStr::npos ? t : t.substr(0, nl);
                }
            }
        }
    }
    if (!remote_url.empty()) {
        repo.remote_url = remote_url;
        repo.has_remote_url = true;
        KStr canon = canonical_remote_url(remote_url);
        if (!canon.empty()) {
            repo.repo_id = "repo_" + xxh128_hex(canon);
        }
    }
    if (repo.repo_id.empty()) {
        GitRunResult r4 = run_git(root, {"rev-list", "--max-parents=0", "HEAD"});
        if (r4.code == 0 && !trim_ws_f_git_git2(r4.out).empty()) {
            kimix::vector<KStr> shas;
            size_t st = 0;
            for (size_t i = 0; i <= r4.out.size(); ++i) {
                if (i == r4.out.size() || r4.out[i] == '\n' || r4.out[i] == ' ' || r4.out[i] == '\t' || r4.out[i] == '\r') {
                    if (i > st) shas.push_back(r4.out.substr(st, i - st));
                    st = i + 1;
                }
            }
            if (!shas.empty()) {
                std::sort(shas.begin(), shas.end());
                KStr joined = "root:";
                for (size_t i = 0; i < shas.size(); ++i) {
                    if (i) joined.push_back('\n');
                    joined.append(shas[i]);
                }
                repo.repo_id = "repo_" + xxh128_hex(joined);
            }
        }
    }
    if (repo.repo_id.empty()) repo.repo_id = "repo_unborn_pending";

    GitRunResult sb = run_git(root, {"symbolic-ref", "--quiet", "--short", "HEAD"});
    if (sb.code == 0 && !trim_ws_f_git_git2(sb.out).empty()) {
        repo.branch = trim_ws_f_git_git2(sb.out);
        repo.has_branch = true;
    }
    GitRunResult hs = run_git(root, {"rev-parse", "--verify", "HEAD"});
    if (hs.code == 0 && !trim_ws_f_git_git2(hs.out).empty()) {
        repo.head_sha = trim_ws_f_git_git2(hs.out);
        repo.has_head_sha = true;
    }
    repo.worktree_id = "wt_" + xxh128_hex(native_path_str_f_git_git2(git_dir));
    return ok_val(std::move(repo));
}

Res<KStr> read_worktree_file_bytes(const fs::path &root, KStrView rel_path) {
    Res<KStr> nr = normalize_repo_path(rel_path, false);
    if (!nr.ok) return err_val<KStr>("validation_error", nr.err.message);
    fs::path p = root / u8_to_path_f_git_git2(nr.value);
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) {
        return err_val<KStr>("not_found", "File not found in worktree");
    }
    fs::path canon = canonical_dir_f_git_git2(p);
    fs::path root_c = canonical_dir_f_git_git2(root);
    KStr rel_native = native_path_str_f_git_git2(canon);
    KStr root_native = native_path_str_f_git_git2(root_c);
    // Ensure inside root (path prefix check on normalized separators).
    KStr rel_low = rel_native, root_low = root_native;
    for (size_t i = 0; i < rel_low.size(); ++i) if (rel_low[i] == '\\') rel_low[i] = '/';
    for (size_t i = 0; i < root_low.size(); ++i) if (root_low[i] == '\\') root_low[i] = '/';
#ifdef _WIN32
    for (size_t i = 0; i < rel_low.size(); ++i) if (rel_low[i] >= 'A' && rel_low[i] <= 'Z') rel_low[i] += 32;
    for (size_t i = 0; i < root_low.size(); ++i) if (root_low[i] >= 'A' && root_low[i] <= 'Z') root_low[i] += 32;
#endif
    if (root_low.empty() || rel_low.compare(0, root_low.size(), root_low) != 0) {
        return err_val<KStr>("validation_error", "Path escapes repository root");
    }

#ifdef _WIN32
    struct _stat64i32 st_dummy;
    (void)st_dummy;
    struct __stat64 st;
    if (_wstat64(p.native().c_str(), &st) != 0) return err_val<KStr>("not_found", "stat failed");
    uint64_t fsize = static_cast<uint64_t>(st.st_size);
    if (fsize > 8ULL * 1024ULL * 1024ULL) {
        int64_t mt = file_mtime_ns_f_git_git2(p);
        KStr fp = "stat:" + int_to_kstr(static_cast<int64_t>(fsize)) + ":" + int_to_kstr(mt);
        return ok_val(std::move(fp));
    }
#else
    struct stat st;
    if (::stat(path_to_u8_f_git_git2(p).c_str(), &st) != 0) return err_val<KStr>("not_found", "stat failed");
    uint64_t fsize = static_cast<uint64_t>(st.st_size);
    if (fsize > 8ULL * 1024ULL * 1024ULL) {
        int64_t mt = file_mtime_ns_f_git_git2(p);
        KStr fp = "stat:" + int_to_kstr(static_cast<int64_t>(fsize)) + ":" + int_to_kstr(mt);
        return ok_val(std::move(fp));
    }
#endif
    KStr data;
    if (!read_whole_file_f_git_git2(p, data)) return err_val<KStr>("not_found", "Cannot read file");
    return ok_val(std::move(data));
}

bool file_exists_in_worktree(const fs::path &root, KStrView rel_path) {
    Res<KStr> nr = normalize_repo_path(rel_path, false);
    if (!nr.ok) return false;
    std::error_code ec;
    return fs::is_regular_file(root / u8_to_path_f_git_git2(nr.value), ec);
}

KStr file_text_from_bytes(KStrView raw, bool &is_binary) {
    size_t probe = raw.size() < 8192 ? raw.size() : 8192;
    for (size_t i = 0; i < probe; ++i) {
        if (raw[i] == '\0') { is_binary = true; return ""; }
    }
    is_binary = false;
    // Fast path: valid UTF-8 (ASCII + valid multibyte sequences) returns raw bytes unchanged.
    KStr out;
    out.reserve(raw.size());
    size_t i = 0;
    bool any_invalid = false;
    while (i < raw.size()) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c < 0x80) { out.push_back(static_cast<char>(c)); ++i; continue; }
        size_t need = (c >= 0xF0 && c <= 0xF4) ? 4 : ((c >= 0xE0 && c <= 0xEF) ? 3 : ((c >= 0xC2 && c <= 0xDF) ? 2 : 0));
        bool ok_seq = need > 0 && (i + need <= raw.size());
        if (ok_seq) {
            for (size_t k = 1; k < need; ++k) {
                if ((static_cast<unsigned char>(raw[i + k]) & 0xC0) != 0x80) { ok_seq = false; break; }
            }
            if (ok_seq && need == 3 && c == 0xE0 && static_cast<unsigned char>(raw[i + 1]) < 0xA0) ok_seq = false;
            if (ok_seq && need == 3 && c == 0xED && static_cast<unsigned char>(raw[i + 1]) >= 0xA0) ok_seq = false;
            if (ok_seq && need == 4 && c == 0xF0 && static_cast<unsigned char>(raw[i + 1]) < 0x90) ok_seq = false;
            if (ok_seq && need == 4 && c == 0xF4 && static_cast<unsigned char>(raw[i + 1]) >= 0x90) ok_seq = false;
        }
        if (ok_seq) {
            out.append(raw.data() + i, need);
            i += need;
        } else {
            out.append("\xEF\xBF\xBD", 3);
            ++i;
            any_invalid = true;
        }
    }
    return out;
}

kimix::vector<PorcelainEntry> worktree_porcelain_paths(const fs::path &root) {
    kimix::vector<PorcelainEntry> out;
    GitRunResult r = run_git(root, {"status", "--porcelain=v1", "-z", "-uall", "--untracked-files=all"});
    if (r.code != 0) return out;
    kimix::vector<KStr> tokens;
    size_t st = 0;
    for (size_t i = 0; i <= r.out.size(); ++i) {
        if (i == r.out.size() || r.out[i] == '\0') {
            tokens.push_back(r.out.substr(st, i - st));
            st = i + 1;
        }
    }
    // Trailing split after final NUL produces one empty token; Python iterates all tokens and skips empty.
    for (size_t i = 0; i < tokens.size(); ++i) {
        const KStr &tok = tokens[i];
        if (tok.empty()) continue;
        if (tok.size() < 4) continue;
        KStr xy = tok.substr(0, 2);
        KStr p = tok.substr(3);
        for (size_t k = 0; k < p.size(); ++k) if (p[k] == '\\') p[k] = '/';
        if ((!xy.empty() && (xy[0] == 'R' || xy[0] == 'C'))) {
            if (i + 1 < tokens.size() && !tokens[i + 1].empty()) ++i;
        }
        out.push_back(PorcelainEntry{p, xy});
    }
    std::sort(out.begin(), out.end(), [](const PorcelainEntry &a, const PorcelainEntry &b) { return a.path < b.path; });
    return out;
}

static bool is_hex40_f_git(const KStr &s) {
    if (s.size() != 40) return false;
    for (char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

static KStr read_small_file_f_git(const fs::path &p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return "";
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (s.size() > 65536) return "";
    return KStr(s.data(), s.size());
}

static KStr head_commit_fast_f_git(const GitRepo &repo) {
    // Resolve HEAD from ref files first (exact live read, no subprocess); fall back to git for reftable/unusual layouts.
    std::error_code ec;
    if (fs::exists(repo.git_common_dir / "reftable", ec) || fs::exists(repo.git_dir / "reftable", ec)) {
        GitRunResult hs = run_git(repo.root, {"rev-parse", "--verify", "HEAD"});
        return (hs.code == 0) ? trim_ws_f_git_git2(hs.out) : KStr();
    }
    KStr head = trim_ws_f_git_git2(read_small_file_f_git(repo.git_dir / "HEAD"));
    if (head.size() > 5 && head.substr(0, 5) == "ref: ") {
        KStr refname = trim_ws_f_git_git2(ksub(head, 5, head.size()));
        fs::path refrel = fs_path_from_utf8(refname);
        KStr cand = trim_ws_f_git_git2(read_small_file_f_git(repo.git_dir / refrel));
        if (is_hex40_f_git(cand)) return cand;
        cand = trim_ws_f_git_git2(read_small_file_f_git(repo.git_common_dir / refrel));
        if (is_hex40_f_git(cand)) return cand;
        std::ifstream pf(repo.git_common_dir / "packed-refs", std::ios::binary);
        std::string line;
        while (std::getline(pf, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            if (line.empty() || line[0] == '#' || line[0] == '^') continue;
            if (line.size() > 41 && line[40] == ' ') {
KStr h(line.data(), 40);
KStr rn(line.data() + 41, line.size() - 41);
                if (rn == refname && is_hex40_f_git(h)) return h;
            }
        }
        GitRunResult hs = run_git(repo.root, {"rev-parse", "--verify", "HEAD"});
        return (hs.code == 0) ? trim_ws_f_git_git2(hs.out) : KStr();
    }
    if (is_hex40_f_git(head)) return head;
    GitRunResult hs = run_git(repo.root, {"rev-parse", "--verify", "HEAD"});
    return (hs.code == 0) ? trim_ws_f_git_git2(hs.out) : KStr();
}

SnapshotData commit_snapshot_for_sha(const GitRepo &repo, const KStr &sha) {
    SnapshotData s;
    s.snapshot_id = "commit:" + sha;
    s.kind = "commit";
    s.commit_sha = sha;
    s.has_commit_sha = true;
    s.base_commit_sha = sha;
    s.has_base_commit_sha = true;
    s.branch = repo.branch;
    s.has_branch = repo.has_branch;
    s.worktree_id = repo.worktree_id;
    s.tree_hash = tree_hash_for_commit(repo.root, sha);
    return s;
}

SnapshotData snapshot_worktree(const GitRepo &repo, bool with_blobs) {
    KStr head_sha = head_commit_fast_f_git(repo);
    KStr branch = repo.branch;
    bool has_branch = repo.has_branch;
    if (!has_branch) {
        GitRunResult sb = run_git(repo.root, {"symbolic-ref", "--quiet", "--short", "HEAD"});
        if (sb.code == 0 && !trim_ws_f_git_git2(sb.out).empty()) { branch = trim_ws_f_git_git2(sb.out); has_branch = true; }
    }
    auto porcelain = worktree_porcelain_paths(repo.root);
    if (porcelain.empty() && !head_sha.empty()) {
        return commit_snapshot_for_sha(repo, head_sha);
    }
    if (head_sha.empty() && porcelain.empty()) {
        KStr th = xxh128_hex("unborn-empty");
        SnapshotData s;
        s.snapshot_id = "ws:" + th;
        s.kind = "worktree";
        s.tree_hash = th;
        s.worktree_id = repo.worktree_id;
        s.branch = branch; s.has_branch = has_branch;
        return s;
    }
    KStr entries_joined;
    SnapshotData s;
    size_t limit = porcelain.size() < 2000 ? porcelain.size() : 2000;
    for (size_t i = 0; i < limit; ++i) {
        const auto &kv = porcelain[i];
        Res<KStr> d = read_worktree_file_bytes(repo.root, kv.path);
        KStr fh = d.ok ? xxh128_hex(d.value) : KStr("deleted");
        if (i) entries_joined.push_back('\n');
        entries_joined.append(kv.path);
        entries_joined.push_back('\t');
        entries_joined.append(kv.flag);
        entries_joined.push_back('\t');
        entries_joined.append(fh);
        if (with_blobs) {
            bool is_del = (kv.flag == "D") || ends_with_f_git_git2(kv.flag, "D");
            FileBlob fb;
            fb.path = kv.path;
            fb.is_null = is_del || !d.ok;
            fb.data = fb.is_null ? KStr() : d.value;
            s.file_blobs.push_back(std::move(fb));
        }
    }
    KStr payload = "base=" + (head_sha.empty() ? KStr("UNBORN") : head_sha) + "|branch=" + (has_branch ? branch : KStr()) + "\n" + entries_joined;
    KStr th = xxh128_hex(payload);
    s.snapshot_id = "ws:" + th;
    s.kind = "worktree";
    s.base_commit_sha = head_sha;
    s.has_base_commit_sha = !head_sha.empty();
    s.branch = branch;
    s.has_branch = has_branch;
    s.worktree_id = repo.worktree_id;
    s.tree_hash = th;
    return s;
}

SnapshotData single_file_worktree_snapshot(const GitRepo &repo, KStrView rel_path) {
    Res<KStr> nr = normalize_repo_path(rel_path, false);
    KStr norm = nr.ok ? nr.value : KStr(rel_path.data(), rel_path.size());
    KStr head_sha = head_commit_fast_f_git(repo);
    Res<KStr> d = read_worktree_file_bytes(repo.root, norm);
    KStr fh = d.ok ? xxh128_hex(d.value) : KStr("deleted");
    KStr raw = "file-snap|base=" + (head_sha.empty() ? KStr("UNBORN") : head_sha) + "|" + norm + "|" + fh;
    KStr th = xxh128_hex(raw);
    SnapshotData s;
    s.snapshot_id = "ws:" + th;
    s.kind = "worktree";
    s.base_commit_sha = head_sha;
    s.has_base_commit_sha = !head_sha.empty();
    s.branch = repo.branch;
    s.has_branch = repo.has_branch;
    s.worktree_id = repo.worktree_id;
    s.tree_hash = th;
    FileBlob fb;
    fb.path = norm;
    fb.is_null = !d.ok;
    fb.data = d.ok ? d.value : KStr();
    s.file_blobs.push_back(std::move(fb));
    return s;
}

Res<KStr> resolve_commit_sha(const fs::path &root, KStrView rev) {
    KStr r(rev.data(), rev.size());
    KStr sha_in = r;
    if (r.size() > 7 && r.substr(0, 7) == "commit:") sha_in = r.substr(7);
    GitRunResult out = run_git(root, {"rev-parse", "--verify", sha_in + "^{commit}"});
    if (out.code != 0 || trim_ws_f_git_git2(out.out).empty()) {
        return err_val<KStr>("not_found", "Git revision not found or unreachable: " + r);
    }
    return ok_val(trim_ws_f_git_git2(out.out));
}

bool git_rev_is_valid_commit(const fs::path &root, KStrView rev) {
    return resolve_commit_sha(root, rev).ok;
}

KStr git_show_file(const fs::path &root, const KStr &commit_sha, KStrView rel_path, bool &found) {
    Res<KStr> nr = normalize_repo_path(rel_path, false);
    KStr norm = nr.ok ? nr.value : KStr(rel_path.data(), rel_path.size());
    GitRunResult r = run_git(root, {"show", commit_sha + ":" + norm});
    found = (r.code == 0);
    if (!found) return "";
    bool is_bin = false;
    return file_text_from_bytes(r.out, is_bin); // binary -> "" with found=true (matches Python file_text_from_bytes)
}

kimix::vector<ChangedFile> changed_files_between(const GitRepo &repo, KStrView base_rev, KStrView target_rev) {
    KStr base_s = trim_ws_f_git_git2(base_rev.empty() ? KStrView("HEAD") : base_rev);
    KStr target_s = trim_ws_f_git_git2(target_rev.empty() ? KStrView("worktree") : target_rev);
    bool target_ws = (target_s == "worktree" || target_s == "WORKTREE");
    bool extra_untracked = false;
    kimix::vector<KStr> args;
    args.push_back("-c");
    args.push_back("core.autocrlf=false");
    args.push_back("diff");
    args.push_back("-M");
    args.push_back("--name-status");
    args.push_back("-z");
    if (target_ws) {
        KStr base_spec = (base_s.size() > 7 && base_s.substr(0, 7) == "commit:") ? base_s.substr(7) : base_s;
        args.push_back(base_spec);
        extra_untracked = true;
    } else {
        KStr bc = (base_s.size() > 7 && base_s.substr(0, 7) == "commit:") ? base_s.substr(7) : base_s;
        KStr tc = (target_s.size() > 7 && target_s.substr(0, 7) == "commit:") ? target_s.substr(7) : target_s;
        args.push_back(bc);
        args.push_back(tc);
    }
    GitRunResult r = run_git(repo.root, args);
    kimix::vector<ChangedFile> results;
    kimix::map<KStr, bool> seen;
    if (r.code == 0) {
        kimix::vector<KStr> toks;
        size_t st = 0;
        for (size_t i = 0; i <= r.out.size(); ++i) {
            if (i == r.out.size() || r.out[i] == '\0') {
                if (i > st) toks.push_back(r.out.substr(st, i - st));
                st = i + 1;
            }
        }
        size_t i = 0;
        while (i < toks.size()) {
            KStr status_tok = toks[i];
            char code = status_tok.empty() ? '\0' : status_tok[0];
            if (code == 'R' || code == 'C') {
                if (i + 2 >= toks.size()) break;
                KStr old_p = toks[i + 1], new_p = toks[i + 2];
                for (size_t k = 0; k < old_p.size(); ++k) if (old_p[k] == '\\') old_p[k] = '/';
                for (size_t k = 0; k < new_p.size(); ++k) if (new_p[k] == '\\') new_p[k] = '/';
                results.push_back(ChangedFile{new_p, old_p, true, "R"});
                seen[new_p] = true;
                i += 3;
                continue;
            }
            if (i + 1 >= toks.size()) break;
            KStr p = toks[i + 1];
            for (size_t k = 0; k < p.size(); ++k) if (p[k] == '\\') p[k] = '/';
            KStr st = (code == 'A' || code == 'M' || code == 'D') ? KStr(1, code) : KStr("M");
            results.push_back(ChangedFile{p, "", false, st});
            seen[p] = true;
            i += 2;
        }
    } else if (base_s.size() > 3 && base_s.substr(0, 3) == "ws:") {
        auto porc = worktree_porcelain_paths(repo.root);
        for (const auto &kv : porc) {
            KStr code = (kv.flag.find('?') != KStr::npos || kv.flag.find('A') != KStr::npos) ? "A" : (kv.flag.find('D') != KStr::npos ? "D" : "M");
            if (!seen.count(kv.path)) {
                results.push_back(ChangedFile{kv.path, "", false, code});
                seen[kv.path] = true;
            }
        }
    }
    if (extra_untracked) {
        GitRunResult u = run_git(repo.root, {"ls-files", "--others", "--exclude-standard", "-z"});
        if (u.code == 0) {
            size_t st = 0;
            for (size_t i = 0; i <= u.out.size(); ++i) {
                if (i == u.out.size() || u.out[i] == '\0') {
                    if (i > st) {
                        KStr p = u.out.substr(st, i - st);
                        for (size_t k = 0; k < p.size(); ++k) if (p[k] == '\\') p[k] = '/';
                        if (!seen.count(p)) {
                            results.push_back(ChangedFile{p, "", false, "A"});
                            seen[p] = true;
                        }
                    }
                    st = i + 1;
                }
            }
        }
    }
    std::sort(results.begin(), results.end(), [](const ChangedFile &a, const ChangedFile &b) { return a.path < b.path; });
    return results;
}

KStr default_base_rev(const GitRepo &repo) {
    if (!repo.has_head_sha) return "UNBORN";
    auto porc = worktree_porcelain_paths(repo.root);
    if (!porc.empty()) return repo.head_sha;
    GitRunResult r = run_git(repo.root, {"rev-parse", "--verify", "HEAD~1"});
    if (r.code == 0) return repo.head_sha + "~1";
    return repo.head_sha;
}

} // namespace kimix::runtime::memory
