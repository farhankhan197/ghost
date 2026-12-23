#ifndef GHOST_CHECKPOINT_CHECKPOINT_STORE_HPP
#define GHOST_CHECKPOINT_CHECKPOINT_STORE_HPP

#include <filesystem>
#include <string>

namespace ghost::checkpoint {

class CheckpointStore {
public:
    static std::string getGhostDir(const std::string& repoRoot);
    static std::filesystem::path snapshotRoot(const std::string& repoRoot);
    static bool owns(const std::filesystem::path& root, const std::filesystem::path& directory);
};

// A unique staging area belongs to one hook call. On success pre transfers
// ownership to the checkpoint row. Failed captures and standalone posts
// automatically discard their own files.
class SnapshotDirectory {
public:
    explicit SnapshotDirectory(const std::filesystem::path& root);
    SnapshotDirectory(const SnapshotDirectory&) = delete;
    SnapshotDirectory& operator=(const SnapshotDirectory&) = delete;
    ~SnapshotDirectory();

    const std::filesystem::path& path() const { return path_; }
    void release() { path_.clear(); }
    static void discard(const std::filesystem::path& root, const std::filesystem::path& directory);

private:
    std::filesystem::path root_;
    std::filesystem::path path_;
};

} // namespace ghost::checkpoint

#endif
