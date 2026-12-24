/* mem_git.h — Git-only repository probe, identity, snapshots, and git diff helpers.
 * Pure C++20 using vendored reproc with hardened non-interactive env and 10s timeouts.
 */

#pragma once

#include <runtime/memory/mem_common.h>
#include <filesystem>

namespace kimix::runtime::memory {

namespace fs = std::filesystem;

KStr path_utf8(const fs::path &p);
fs::path fs_path_from_utf8(KStrView s);

struct GitRepo {
    fs::path work_dir;
    fs::path root;
    fs::path git_dir;
    fs::path git_common_dir;
    KStr repo_id;
    KStr branch;           // empty when detached HEAD or unborn
    bool has_branch = false;
    KStr head_sha;         // empty when unborn
    bool has_head_sha = false;
    KStr worktree_id;
    KStr remote_url;
    bool has_remote_url = false;
};

struct GitRunResult {
    int code = -1; // exit code or -1 on timeout/spawn failure
    KStr out;
    KStr err;
};

GitRunResult run_git(const fs::path &cwd, const kimix::vector<KStr> &args, int timeout_ms = 10000);

// Hard Git-only gate. Never touches disk. Returns code "not_a_git_repo" on failure.
Res<GitRepo> probe_git_repo(const fs::path &work_dir);

KStr canonical_remote_url(KStrView url);
fs::path db_path_for_repo(const GitRepo &repo);

struct FileBlob {
    KStr path;
    KStr data;      // raw bytes; when is_null==true blob is SQL NULL (deleted)
    bool is_null = false;
};

struct SnapshotData {
    KStr snapshot_id;
    KStr kind; // "commit" | "worktree"
    KStr commit_sha;
    bool has_commit_sha = false;
    KStr base_commit_sha;
    bool has_base_commit_sha = false;
    KStr branch;
    bool has_branch = false;
    KStr worktree_id;
    KStr tree_hash;
    kimix::vector<FileBlob> file_blobs; // dirty/changed files cached for content diffing
};

// Read raw file bytes from worktree (8 MiB cap -> b"stat:<size>:<mtime_ns>" fingerprint).
// Returns {found, bytes} — found=false if missing/symlink escape.
Res<KStr> read_worktree_file_bytes(const fs::path &root, KStrView rel_path);
bool file_exists_in_worktree(const fs::path &root, KStrView rel_path);
// Decodes bytes to UTF-8 text (binary files with NUL in first 8 KiB -> "").
KStr file_text_from_bytes(KStrView raw, bool &is_binary);

SnapshotData snapshot_worktree(const GitRepo &repo, bool with_blobs = true);
SnapshotData single_file_worktree_snapshot(const GitRepo &repo, KStrView rel_path);
SnapshotData commit_snapshot_for_sha(const GitRepo &repo, const KStr &sha);

Res<KStr> resolve_commit_sha(const fs::path &root, KStrView rev);
KStr git_show_file(const fs::path &root, const KStr &commit_sha, KStrView rel_path, bool &found);
bool git_rev_is_valid_commit(const fs::path &root, KStrView rev);

struct ChangedFile {
    KStr path;
    KStr old_path;
    bool has_old_path = false;
    KStr status; // A | M | D | R
};

kimix::vector<ChangedFile> changed_files_between(const GitRepo &repo, KStrView base_rev, KStrView target_rev);
struct PorcelainEntry {
    KStr path;
    KStr flag;
};
kimix::vector<PorcelainEntry> worktree_porcelain_paths(const fs::path &root);
KStr default_base_rev(const GitRepo &repo);
KStr tree_hash_for_commit(const fs::path &root, const KStr &sha);

} // namespace kimix::runtime::memory
