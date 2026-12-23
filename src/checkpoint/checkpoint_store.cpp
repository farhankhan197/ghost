#include "checkpoint_store.hpp"
#include "session.hpp"

#include <iostream>
#include <stdexcept>

namespace fs = std::filesystem;

namespace ghost::checkpoint {

std::string CheckpointStore::getGhostDir(const std::string& repoRoot) {
    return (fs::path(repoRoot) / ".git" / "ghost").string();
}

fs::path CheckpointStore::snapshotRoot(const std::string& repoRoot) {
    const auto repo = fs::canonical(repoRoot);
    auto path = repo;
    for (const auto* component : {".git", "ghost", "snapshot"}) {
        path /= component;
        if (fs::is_symlink(fs::symlink_status(path)) || fs::weakly_canonical(path) != path) {
            throw std::runtime_error("Unsafe Ghost snapshot directory: " + path.string());
        }
        if (path != repo / ".git") fs::create_directory(path);
        if (!fs::is_directory(path)) throw std::runtime_error("Invalid Ghost storage: " + path.string());
    }
    return path;
}

bool CheckpointStore::owns(const fs::path& root, const fs::path& directory) {
    // A path from the checkpoint DB is never a deletion target on its own.
    const auto id = directory.filename().string();
    std::error_code ec;
    return directory.parent_path() == root && id.size() == 17 &&
           id.rfind("sess_", 0) == 0 && id.find_first_not_of("0123456789abcdef", 5) == std::string::npos &&
           fs::canonical(directory, ec) == directory && !ec && fs::is_directory(directory, ec);
}

SnapshotDirectory::SnapshotDirectory(const fs::path& root) : root_(root), path_(root / Session::generateId()) {
    if (!fs::create_directory(path_)) throw std::runtime_error("Could not reserve a snapshot directory");
}

SnapshotDirectory::~SnapshotDirectory() {
    if (!path_.empty()) discard(root_, path_);
}

void SnapshotDirectory::discard(const fs::path& root, const fs::path& directory) {
    if (!CheckpointStore::owns(root, directory)) return;
    std::error_code ec;
    fs::remove_all(directory, ec);
    if (ec) std::cerr << "Could not remove snapshot " << directory.string() << ": " << ec.message() << "\n";
}

} // namespace ghost::checkpoint
