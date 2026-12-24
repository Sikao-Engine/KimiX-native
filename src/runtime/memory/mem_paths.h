/* mem_paths.h — POSIX repo-relative path normalization and glob matching. */

#pragma once

#include <runtime/memory/mem_common.h>

namespace kimix::runtime::memory {

Res<KStr> normalize_repo_path(KStrView path, bool allow_glob = false);
bool path_glob_match(KStrView pattern, KStrView path);

} // namespace kimix::runtime::memory
