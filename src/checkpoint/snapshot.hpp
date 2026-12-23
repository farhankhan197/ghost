#ifndef GHOST_CHECKPOINT_SNAPSHOT_HPP
#define GHOST_CHECKPOINT_SNAPSHOT_HPP

#include "persist/db.hpp"
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace ghost::checkpoint {

// Each manifest references only immutable, privately stored files. Empty
// tokens represent an absent file. The DB transaction publishes changes
// to the manifest together with the checkpoint and session rows.
struct Snapshot {
    using Files = std::map<std::string, std::string>;
    std::filesystem::path directory;
    std::string callId;
    Files before;
    Files until;

    explicit Snapshot(const std::filesystem::path& path) : directory(path) {}
    void load(persist::Database& db);
    void save(persist::Database& db) const;
    void forget(persist::Database& db) const;

    static std::set<std::string> candidates(const std::string& repoRoot, const std::string& target,
                                            const std::vector<std::string>& ignore, bool standalone = false);
    static std::filesystem::path workingFile(const std::string& repoRoot, const std::string& file);
    std::filesystem::path storedFile(const Files& files, const std::string& file) const;
    void capture(const std::string& repoRoot, const std::set<std::string>& files, bool fromHead = false);
    void shareBoundary(const std::string& target, Snapshot& earlier, const std::string& earlierTarget) const;
    void advance(const std::string& file, const std::filesystem::path& previous,
                 const std::filesystem::path& current);
    static bool same(const std::filesystem::path& left, const std::filesystem::path& right);

private:
    std::string store(const std::filesystem::path& path) const;
    std::string key() const;
};

} // namespace ghost::checkpoint

#endif
