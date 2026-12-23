#include "codex_watch.hpp"
#include "checkpoint_store.hpp"
#include "session_json.hpp"
#include "snapshot.hpp"
#include "config/ghost_config.hpp"
#include "config/ignore_matcher.hpp"
#include "git/engine.hpp"
#include "git/repo.hpp"
#include "util/files.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace ghost::checkpoint {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
constexpr size_t limit = 8 * 1024 * 1024;

std::string field(const Json& object, const char* key) {
    auto value = object.find(key);
    return value != object.end() && value->is_string() ? value->get<std::string>() : "";
}

bool number(std::string_view& input, int& out) {
    auto r = std::from_chars(input.data(), input.data() + input.size(), out);
    if (r.ec != std::errc{} || out < 0 || out > static_cast<int>(limit)) return false;
    input.remove_prefix(r.ptr - input.data());
    return true;
}

bool span(std::string_view& input, char prefix, int& start, int& count) {
    if (!input.starts_with(prefix)) return false;
    input.remove_prefix(1);
    if (!number(input, start)) return false;
    count = 1;
    if (input.starts_with(',')) {
        input.remove_prefix(1);
        if (!number(input, count)) return false;
    }
    if (!input.starts_with(' ')) return false;
    input.remove_prefix(1);
    return true;
}

// A completed edit arrives after the write. Validate the new side of every
// hunk against disk, so nearby human edits never enter the captured ranges.
bool matchDiff(const std::string& diff, const std::string& content,
               std::vector<int>& added, int& deleted) {
    std::istringstream lines(diff), disk(content);
    std::string line, actual;
    int oldLeft = 0, newLeft = 0, position = 0;
    bool started = false;
    while (std::getline(lines, line)) {
        if (line.starts_with("@@ ")) {
            if (oldLeft || newLeft) return false;
            std::string_view header(line);
            header.remove_prefix(3);
            int oldStart, start;
            if (!span(header, '-', oldStart, oldLeft) || !span(header, '+', start, newLeft)
                || !header.starts_with("@@")) return false;
            int skip = start - (newLeft ? 1 : 0);
            if (skip < position) return false;
            while (position < skip) {
                if (!std::getline(disk, actual)) return false;
                ++position;
            }
            started = true;
        } else if (!started || line.empty()) {
            return false;
        } else if (line.front() == '-') {
            if (--oldLeft < 0) return false;
            ++deleted;
        } else if (line.front() == ' ' || line.front() == '+') {
            if (--newLeft < 0 || !std::getline(disk, actual)) return false;
            if (actual.ends_with('\r')) actual.pop_back();
            if (line.ends_with('\r')) line.pop_back();
            if (actual != std::string_view(line).substr(1)) return false;
            ++position;
            if (line.front() == '+') added.push_back(position);
            else if (--oldLeft < 0) return false;
        } else if (line != "\\ No newline at end of file") return false;
    }
    return started && !oldLeft && !newLeft;
}

bool capture(const std::string& repo, const std::string& file, const Json& change) {
    const auto kind = field(change, "type");
    if (kind != "add" && kind != "update" && kind != "delete") return false;
    if (!field(change, "move_path").empty()) return false;
    auto path = Snapshot::workingFile(repo, file);
    if (path.empty() != (kind == "delete")) return false;
    if (!path.empty() && fs::file_size(path) > limit) return false;
    std::string content = path.empty() ? "" : util::Files::readText(path);
    if (!path.empty() && content.size() != fs::file_size(path)) return false;
    if (content.find('\0') != std::string::npos) return false;
    std::vector<int> added;
    int deleted = 0;
    if (kind == "update") {
        if (!matchDiff(field(change, "unified_diff"), content, added, deleted)) return false;
    } else {
        const auto original = field(change, "content");
        if (kind == "add" && original != content) return false;
        int count = static_cast<int>(std::count(original.begin(), original.end(), '\n'));
        if (!original.empty() && original.back() != '\n') ++count;
        if (kind == "delete") deleted = count;
        else for (int i = 1; i <= count; ++i) added.push_back(i);
    }
    if (added.empty() && !deleted) return false;
    CapturedSession session;
    session.session_id = Session::generateId();
    session.agent = "codex";
    session.model = "codex";
    session.author = Session::getGitAuthor(repo);
    session.ts_start = session.ts_end = std::time(nullptr);
    session.additions = static_cast<int>(added.size());
    session.deletions = deleted;
    auto ranges = note::LineRangeSet::fromLines(added).toString();
    session.entries.push_back({file, ranges});
    auto digest = git::Engine::hashObject(repo, file + '\0' + change.dump());
    if (digest.empty()) throw std::runtime_error("Could not identify edit");
    session.edit_hash = "desktop:" + digest;
    auto* db = persist::getRepoDb(repo);
    if (!db) throw std::runtime_error("Cannot open Ghost database");
    persist::Database::Transaction tx(*db);
    std::vector<persist::Checkpoint> pending;
    std::vector<persist::Session> rows;
    if (!tx.ok() || !db->loadCheckpointsChecked(pending) || !db->loadSessionsChecked(rows, true))
        throw std::runtime_error("Cannot check existing captures");
    // Native capture takes precedence if it is running or already recorded.
    for (const auto& cp : pending)
        if (cp.agent == "codex" && (cp.target_file == file || cp.target_file == "*")) return false;
    for (const auto& row : rows) {
        if (row.agent != "codex") continue;
        auto prior = SessionJson::parse(row.json_data);
        if (!prior) continue;
        if (prior->edit_hash == session.edit_hash) return false;
        if (!prior->edit_hash.starts_with("desktop:") && row.ts_end >= session.ts_end - 3 && row.deletions == deleted) {
            for (const auto& entry : prior->entries)
                if (entry.file_path == file && entry.ranges == ranges) return false;
        }
    }
    persist::Session row{};
    row.session_id = session.session_id;
    row.agent = session.agent;
    row.model = session.model;
    row.author = session.author;
    row.ts_start = row.ts_end = session.ts_start;
    row.additions = session.additions;
    row.deletions = session.deletions;
    row.json_data = SessionJson::write(session);
    if (db->saveSession(row) <= 0 || !tx.commit()) throw std::runtime_error("Cannot store edit");
    return true;
}

fs::path rollout(const std::string& id) {
    if (id.size() != 36 || id.find_first_not_of("0123456789abcdefABCDEF-") != std::string::npos)
        throw std::runtime_error("Supply --thread <uuid> or set CODEX_THREAD_ID");
    const char* custom = std::getenv("CODEX_HOME");
    auto home = custom && *custom ? fs::path(custom) : fs::path(util::Files::homeDir()) / ".codex";
    auto root = home / "sessions";
    for (const auto& entry : fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied)) {
        if (!entry.path().filename().string().ends_with("-" + id + ".jsonl")) continue;
        if (fs::is_regular_file(entry.symlink_status()) && fs::canonical(entry.path()).parent_path() ==
            fs::canonical(root) / entry.path().parent_path().lexically_relative(root)) return entry.path();
    }
    throw std::runtime_error("No local session log found for this thread");
}
} // namespace

int ingestCodexEvent(const std::string& repo, const std::string& line) {
    if (line.size() > limit || line.find("FileChange") == std::string::npos) return 0;
    auto event = Json::parse(line, nullptr, false);
    if (field(event, "type") != "event_msg" || !event.contains("payload")) return 0;
    const auto& payload = event.at("payload");
    if (field(payload, "type") != "item_completed" || !payload.contains("item")) return 0;
    const auto& item = payload.at("item");
    if (field(item, "type") != "FileChange" || field(item, "status") != "completed" ||
        !item.contains("changes") || !item.at("changes").is_object()) return 0;
    const auto ignore = config::GhostConfigReader::load(repo).ignore;
    int count = 0;
    for (const auto& [name, change] : item.at("changes").items()) {
        if (name.find('\0') != std::string::npos) continue;
        auto path = fs::path(name).lexically_normal();
        if (!path.is_absolute()) continue;
        auto rel = path.lexically_relative(repo);
        if (rel.empty() || *rel.begin() == ".." || rel == ".") continue;
        auto file = rel.generic_string();
        if (config::IgnoreMatcher::matches(file, ignore)) continue;
        bool nested = false;
        for (auto dir = rel.parent_path(); !dir.empty(); dir = dir.parent_path())
            if (fs::exists(fs::path(repo) / dir / ".git")) { nested = true; break; }
        if (nested) continue;
        try {
            if (capture(repo, file, change)) ++count;
        } catch (const std::exception&) {
            std::cerr << "Ghost skipped a file after a path, read or storage error" << std::endl;
        }
    }
    return count;
}

int watchCodex(std::string thread, bool stop) try {
    auto repo = git::Repo::getRoot();
    if (repo.empty()) throw std::runtime_error("Run inside the target repository");
    repo = fs::canonical(repo).string();
    auto state = CheckpointStore::snapshotRoot(repo).parent_path() / "codex-watch";
    if (stop) {
        if (fs::is_directory(fs::symlink_status(state))) fs::remove(state);
        return 0;
    }
    if (thread.empty() && std::getenv("CODEX_THREAD_ID")) thread = std::getenv("CODEX_THREAD_ID");
    const auto source = rollout(thread);
    std::ifstream input(source, std::ios::binary | std::ios::ate);
    if (!input) throw std::runtime_error("Cannot open session log");
    if (!fs::create_directory(state)) throw std::runtime_error("Watcher already registered. Use --stop to clear it");
    const auto token = fs::last_write_time(state);
    std::cout << "Watching future Codex file events for this repository" << std::endl;
    std::string line;
    bool overflow = false;
    std::error_code ec;
    while (fs::last_write_time(state, ec) == token && !ec) {
        char byte;
        while (input.get(byte)) {
            if (byte != '\n') {
                if (line.size() < limit) line += byte;
                else overflow = true;
                continue;
            }
            try {
                if (overflow) std::cerr << "Ghost skipped an oversized event" << std::endl;
                else if (ingestCodexEvent(repo, line)) std::cout << "Recorded Codex edit" << std::endl;
            } catch (const std::exception&) {
                std::cerr << "Ghost could not capture a completed file event" << std::endl;
            }
            line.clear();
            overflow = false;
        }
        if (input.bad()) throw std::runtime_error("Session log read failed");
        input.clear();
        std::this_thread::sleep_for(std::chrono::milliseconds(350));
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << "Ghost watch-codex: " << e.what() << "\n";
    return 1;
}
} // namespace ghost::checkpoint
