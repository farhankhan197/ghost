#include "snapshot.hpp"
#include "checkpoint_store.hpp"
#include "session.hpp"
#include "config/ignore_matcher.hpp"
#include "git/command.hpp"
#include "git/engine.hpp"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace fs = std::filesystem;

namespace ghost::checkpoint {

std::string Snapshot::key() const {
    return "capture:" + directory.filename().string();
}

void Snapshot::load(persist::Database& db) {
    auto data = db.loadWorkingState(key());
    if (!data) throw std::runtime_error("Checkpoint manifest missing. Run ghost pre again");
    auto manifest = nlohmann::json::parse(*data);
    manifest.at("call").get_to(callId);
    manifest.at("before").get_to(before);
    manifest.at("until").get_to(until);
}

void Snapshot::save(persist::Database& db) const {
    nlohmann::json manifest = {{"call", callId}, {"before", before}, {"until", until}};
    if (!db.saveWorkingState(key(), manifest.dump())) throw std::runtime_error(db.lastError());
}

void Snapshot::forget(persist::Database& db) const {
    if (!db.deleteWorkingState(key())) throw std::runtime_error(db.lastError());
}

fs::path Snapshot::workingFile(const std::string& repoRoot, const std::string& file) {
    auto relative = fs::path(file);
    if (file.empty() || file == "*" || relative.has_root_path() || file.find('\0') != std::string::npos) {
        throw std::runtime_error("Invalid checkpoint target");
    }
    for (const auto& component : relative) {
        auto part = component.string();
        std::transform(part.begin(), part.end(), part.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (part == ".." || part == "." || part == ".git" || part.empty()) {
            throw std::runtime_error("Path outside working tree: " + file);
        }
    }
    auto path = fs::path(repoRoot) / relative;
    if (fs::weakly_canonical(path) != path || fs::is_symlink(fs::symlink_status(path))) {
        throw std::runtime_error("Refusing to snapshot a linked path: " + file);
    }
    if (!fs::exists(path)) return {};
    if (!fs::is_regular_file(path)) throw std::runtime_error("Not a regular file: " + file);
    return path;
}

std::set<std::string> Snapshot::candidates(const std::string& repoRoot, const std::string& target,
                                            const std::vector<std::string>& ignore, bool standalone) {
    std::set<std::string> files;
    auto include = [&](const std::string& file) {
        if (!file.empty() && !config::IgnoreMatcher::matches(file, ignore)) files.insert(file);
    };
    if (!target.empty()) {
        include(target);
        return files;
    }
    auto list = [&](std::vector<std::string> args) {
        auto result = git::Command::run(repoRoot, std::move(args));
        if (!result.ok()) throw std::runtime_error("Cannot list checkpoint files: " + result.stderrText);
        std::istringstream stream(result.stdoutText);
        std::string file;
        while (std::getline(stream, file, '\0')) {
            if (file.empty() || file.back() == '/') continue;
            auto status = fs::symlink_status(fs::path(repoRoot) / file);
            // Ignore links, submodules and nested repositories, as Git does
            // not provide a regular working file for those entries.
            if (fs::is_regular_file(status) || !fs::exists(status)) include(file);
        }
    };
    if (standalone && !git::Engine::headSha(repoRoot).empty()) {
        list({"diff", "--name-only", "--no-renames", "-z", "HEAD", "--"});
        list({"ls-files", "--others", "--exclude-standard", "-z"});
    } else {
        list({"ls-files", "--cached", "--others", "--exclude-standard", "-z"});
    }
    return files;
}

fs::path Snapshot::storedFile(const Files& files, const std::string& file) const {
    auto it = files.find(file);
    if (it == files.end() || it->second.empty()) return {};
    const auto& token = it->second;
    if (token.size() != 17 || token.rfind("sess_", 0) != 0 ||
        token.find_first_not_of("0123456789abcdef", 5) != std::string::npos) {
        throw std::runtime_error("Invalid snapshot entry");
    }
    auto path = directory / token;
    if (!fs::is_regular_file(fs::symlink_status(path))) {
        throw std::runtime_error("Missing snapshot for " + file + ". Run ghost pre again");
    }
    return path;
}

std::string Snapshot::store(const fs::path& path) const {
    if (path.empty()) return {};
    const auto token = Session::generateId();
    fs::copy_file(path, directory / token);
    return token;
}

void Snapshot::capture(const std::string& repoRoot, const std::set<std::string>& files, bool fromHead) {
    for (const auto& file : files) {
        auto path = workingFile(repoRoot, file);
        if (!fromHead) {
            before[file] = store(path);
            continue;
        }
        // Explicit standalone mode compares to HEAD. Never count an entire
        // tracked file as new merely because there was no pre hook.
        const auto blob = git::Engine::showBlobAtRef(repoRoot, "HEAD", file);
        if (blob.empty()) {
            before[file] = "";
        } else {
            auto token = Session::generateId();
            std::ofstream out;
            out.exceptions(std::ios::failbit | std::ios::badbit);
            out.open(directory / token, std::ios::binary);
            out.write(blob.data(), static_cast<std::streamsize>(blob.size()));
            out.close();
            before[file] = token;
        }
    }
}

bool Snapshot::same(const fs::path& left, const fs::path& right) {
    if (left.empty() || right.empty()) return left == right;
    if (fs::file_size(left) != fs::file_size(right)) return false;
    std::ifstream a(left, std::ios::binary), b(right, std::ios::binary);
    if (!a || !b) throw std::runtime_error("Could not open checkpoint files");
    std::array<char, 16384> x, y;
    while (a && b) {
        a.read(x.data(), x.size());
        b.read(y.data(), y.size());
        if (a.bad() || b.bad()) throw std::runtime_error("Could not compare checkpoint files");
        if (a.gcount() != b.gcount() || !std::equal(x.begin(), x.begin() + a.gcount(), y.begin())) return false;
    }
    return true;
}

// If a second edit starts after the first edit changed a file, the second
// pre hook observes exactly where the first edit ended. Preserve that
// boundary even when post hooks arrive in reverse order.
void Snapshot::shareBoundary(const std::string& target, Snapshot& earlier, const std::string& earlierTarget) const {
    auto seal = [&](const std::string& file) {
        if (earlier.until.count(file)) return;
        auto original = earlier.storedFile(earlier.before, file);
        auto next = storedFile(before, file);
        if (!same(original, next)) earlier.until[file] = earlier.store(next);
    };
    if (target != "*") {
        if (earlierTarget == target || earlierTarget == "*") seal(target);
    } else if (earlierTarget != "*") {
        if (before.count(earlierTarget)) seal(earlierTarget);
    } else {
        for (const auto& [file, token] : before) seal(file);
        for (const auto& [file, token] : earlier.before) if (!before.count(file)) seal(file);
    }
}

// When both pre hooks saw identical bytes, the first post establishes
// the baseline for the remaining operation. Don't count its edit twice.
void Snapshot::advance(const std::string& file, const fs::path& previous, const fs::path& current) {
    if (!until.count(file) && same(storedFile(before, file), previous)) before[file] = store(current);
}

} // namespace ghost::checkpoint
