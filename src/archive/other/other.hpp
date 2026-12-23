// Archives that are not Furl's own.
#pragma once

#include <functional>
#include <memory>
#include <stop_token>
#include <unordered_set>

#include "archive/io.hpp"
#include "archive/progress.hpp"
#include "core/pool.hpp"
#include "furl/furl.hpp"

namespace furl::archive::other {

// Throws an Error, or Cancelled, when that does not work.
[[nodiscard]] std::unique_ptr<Archive> open(const fs::path& path, std::wstring_view password,
                                            std::stop_token stop);

// Writes a new archive with these files. `update`: what is already in the archive at `target`, without what
// `is_gone` says, comes first. Returns the size of the file. Replaces the target when everything is there.
struct Task {
    const fs::path& target;
    Format format;
    const CreateOptions& options;
    std::vector<io::Found> found;
    bool update = false;
    std::function<bool(const std::wstring& path, const std::wstring& name)> is_gone;  // name: see Originals
    std::unordered_set<std::wstring> replacing;  // files on disk that take the place of what is gone
    std::optional<std::wstring> comment;         // empty: the old one stays
    Pool& pool;
    Reporter& reporter;
    std::stop_token stop;
    std::vector<Skipped>& skipped;
};
struct Written {
    u64 size = 0, bytes_in = 0;
    u32 files = 0, folders = 0;
};
[[nodiscard]] Written write(Task task);

}  // namespace furl::archive::other
