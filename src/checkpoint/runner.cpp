#include "runner.hpp"
#include <iostream>
#include <string>
#include <vector>
#include <ctime>
#include <cstdlib>
#include <sstream>
#include <fstream>
#include <filesystem>
#include <algorithm>
#include <set>
#include <stdexcept>
#include "checkpoint_store.hpp"
#include "hook_event.hpp"
#include "snapshot.hpp"
#include "session.hpp"
#include "session_json.hpp"
#include "git/engine.hpp"
#include "config/ghost_config.hpp"
#include "config/ignore_matcher.hpp"
#include "persist/db.hpp"
#include "util/files.hpp"

namespace fs = std::filesystem;

namespace ghost {
namespace checkpoint {

static std::string getArg(int argc, char* argv[], const std::string& flag) {
    for (int i = 0; i < argc - 1; ++i) {
        if (std::string(argv[i]) == flag && i + 1 < argc) {
            return argv[i + 1];
        }
    }
    return "";
}

static bool hasFlag(int argc, char* argv[], const std::string& flag) {
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == flag) return true;
    }
    return false;
}

static std::string findRepoRootForPath(const std::string& path) {
    if (path.empty()) return "";
    fs::path p(path);
    std::error_code ec;
    if (!p.is_absolute()) {
        p = fs::absolute(p, ec);
        if (ec) return "";
    }
    fs::path dir = fs::is_directory(p, ec) ? p : p.parent_path();
    while (!dir.empty()) {
        if (fs::exists(dir / ".git", ec)) {
            return dir.string();
        }
        fs::path parent = dir.parent_path();
        if (parent == dir) break;
        dir = parent;
    }
    return "";
}

// Opt in by creating ~/.ghost/hook-debug.log. Never write the input, paths,
// tool arguments or exception text. A logging failure must not block edits.
static void traceHook(const std::string& phase, const char* result) noexcept {
    try {
        auto home = util::Files::homeDir();
        if (home.empty()) return;
        auto log = fs::path(home) / ".ghost/hook-debug.log";
        if (!fs::is_regular_file(fs::symlink_status(log)) || fs::file_size(log) >= 1024 * 1024) return;
        std::ofstream(log, std::ios::app) << std::time(nullptr) << " codex " << phase << " " << result << "\n";
    } catch (...) {}
}

static std::string readStdinAll() {
    std::ostringstream ss;
    ss << std::cin.rdbuf();
    return ss.str();
}

using persist::Database;

// Capture identity is private directory + row. Paths in the working tree
// are never used for snapshot cleanup. The DB manifest is published only
// when the corresponding transaction commits.
struct Pending {
    persist::Checkpoint row;
    Snapshot snapshot;
};

static std::vector<Pending> loadPending(Database& db, const fs::path& root, const std::string& target) {
    std::vector<persist::Checkpoint> rows;
    if (!db.loadCheckpointsChecked(rows)) throw std::runtime_error(db.lastError());
    std::vector<Pending> pending;
    for (const auto& row : rows) {
        if (target != "*" && row.target_file != "*" && row.target_file != target) continue;
        // Old versions shared one mutable directory, which cannot establish
        // ownership of any one edit. A new pre is needed for such rows.
        if (fs::path(row.snapshot_path) == root) continue;
        if (!CheckpointStore::owns(root, row.snapshot_path)) {
            throw std::runtime_error("Missing or invalid checkpoint directory. Run ghost reset and retry");
        }
        Snapshot snapshot(row.snapshot_path);
        snapshot.load(db);
        pending.push_back({row, std::move(snapshot)});
    }
    std::sort(pending.begin(), pending.end(), [](const Pending& a, const Pending& b) { return a.row.id < b.row.id; });
    return pending;
}

static Pending* matchingCapture(std::vector<Pending>& pending, const std::string& agent,
                                const std::string& target, const std::string& callId) {
    Pending* oldest = nullptr;
    for (auto& capture : pending) {
        if (capture.row.agent != agent) continue;
        const auto& originalId = capture.snapshot.callId;
        if (!callId.empty() && !originalId.empty()) {
            if (callId == originalId) return &capture;
            continue;
        }
        // Without a shared tool invocation ID, consume just one checkpoint
        // in creation order, never a wildcard from a different operation.
        if (capture.row.target_file == target && !oldest) oldest = &capture;
    }
    return oldest;
}

static void requireDb(bool ok, Database& db) {
    if (!ok) throw std::runtime_error("Checkpoint transaction failed: " + db.lastError());
}

static void resetCheckpoints(Database& db, const fs::path& root) {
    Database::Transaction txn(db);
    requireDb(txn.ok(), db);
    std::vector<persist::Checkpoint> pending;
    requireDb(db.loadCheckpointsChecked(pending), db);
    for (const auto& row : pending) {
        if (CheckpointStore::owns(root, row.snapshot_path)) Snapshot(row.snapshot_path).forget(db);
    }
    requireDb(db.clearCheckpoints(), db);
    requireDb(txn.commit(), db);
    for (const auto& row : pending) SnapshotDirectory::discard(root, row.snapshot_path);
}

static void recordPre(Database& db, const fs::path& root, const std::string& repoRoot,
                      const std::string& agent, const std::string& target, const std::string& callId,
                      const std::set<std::string>& files, bool quiet) {
    SnapshotDirectory directory(root);
    Snapshot snapshot(directory.path());
    snapshot.callId = callId;
    snapshot.capture(repoRoot, files);

    Database::Transaction txn(db);
    requireDb(txn.ok(), db);
    auto pending = loadPending(db, root, target);
    auto* prior = matchingCapture(pending, agent, target, callId);
    if (prior && !callId.empty() && callId == prior->snapshot.callId) return;
    for (auto& earlier : pending) {
        auto count = earlier.snapshot.until.size();
        snapshot.shareBoundary(target, earlier.snapshot, earlier.row.target_file);
        if (count != earlier.snapshot.until.size()) earlier.snapshot.save(db);
    }

    persist::Checkpoint row{};
    row.agent = agent;
    row.target_file = target;
    row.model = "unknown";
    row.snapshot_path = directory.path().string();
    row.ts_start = std::time(nullptr);
    snapshot.save(db);
    requireDb(db.saveCheckpoint(row) > 0, db);
    requireDb(txn.commit(), db);
    directory.release();

    if (!quiet) {
        std::cout << "Snapshot captured: " << files.size() << " file(s)\n";
        for (const auto& file : files) std::cout << "  " << file << "\n";
    }
}

static bool duplicateEdit(Database& db, const CapturedSession& captured) {
    std::vector<persist::Session> rows;
    requireDb(db.loadSessionsChecked(rows), db);
    for (const auto& row : rows) {
        if (row.agent != captured.agent || row.model != captured.model || row.author != captured.author) continue;
        auto previous = SessionJson::parse(row.json_data);
        if (previous && previous->edit_hash == captured.edit_hash && previous->entries.size() == captured.entries.size()) {
            return true;
        }
    }
    return false;
}

static void recordPost(Database& db, const fs::path& root, const std::string& repoRoot,
                       const std::string& agent, const std::string& target, const std::string& callId,
                       const std::string& model, const std::vector<std::string>& ignore,
                       bool standalone, bool quiet) {
    const auto author = Session::getGitAuthor(repoRoot);
    SnapshotDirectory scratch(root);
    const auto empty = scratch.path() / "empty";
    if (!std::ofstream(empty, std::ios::binary)) throw std::runtime_error("Could not create empty snapshot");

    // Claim and consume one specific pre. A competing post must observe the
    // claim before it can persist a duplicate or adjust a sibling's baseline.
    Database::Transaction txn(db);
    requireDb(txn.ok(), db);
    auto pending = loadPending(db, root, target);
    auto* match = matchingCapture(pending, agent, target, callId);
    if (!match && (!standalone || !pending.empty())) {
        if (quiet && target != "*" && config::IgnoreMatcher::matches(target, ignore)) return;
        throw std::runtime_error("No matching checkpoint found. Run ghost pre before editing or use --allow-standalone");
    }

    Snapshot fallback(scratch.path());
    Snapshot& snapshot = match ? match->snapshot : fallback;
    std::string scope = target;
    if (match && match->row.target_file != "*") scope = match->row.target_file;
    auto files = Snapshot::candidates(repoRoot, scope == "*" ? "" : scope, ignore, !match);
    if (!match) snapshot.capture(repoRoot, files, true);
    if (scope == "*") {
        // Include removed and staged files too. Git's modified-file list
        // alone cannot tell us what changed since the pre event.
        for (const auto& [file, token] : snapshot.before) {
            if (!config::IgnoreMatcher::matches(file, ignore)) files.insert(file);
        }
    }

    CapturedSession captured;
    captured.agent = agent;
    captured.model = model;
    captured.author = author;
    captured.ts_start = match ? match->row.ts_start : std::time(nullptr);
    captured.ts_end = std::time(nullptr);
    captured.session_id = Session::generateId();
    std::string identity;
    for (const auto& file : files) {
        auto before = snapshot.storedFile(snapshot.before, file);
        const bool sealed = snapshot.until.count(file) != 0;
        auto after = sealed ? snapshot.storedFile(snapshot.until, file) : Snapshot::workingFile(repoRoot, file);
        if (Snapshot::same(before, after)) continue;

        // Hold the observed post image stable through diffing and through
        // updates to any other checkpoints that shared this baseline.
        if (!sealed && !after.empty()) {
            auto frozen = scratch.path() / Session::generateId();
            fs::copy_file(after, frozen);
            after = frozen;
        }
        auto changes = Session::computeChanges((before.empty() ? empty : before).string(),
                                               (after.empty() ? empty : after).string(), file);
        if (!changes.additions && !changes.deletions) continue;
        captured.entries.push_back({file, changes.added_ranges.toString()});
        captured.additions += changes.additions;
        captured.deletions += changes.deletions;
        // Ordered paths plus Git's full before/after blob IDs distinguish
        // different replacements of the same line without storing source.
        identity.append(file).push_back('\0');
        identity.append(changes.blob_ids).push_back('\0');

        if (!sealed) {
            for (auto& other : pending) {
                if (&other == match || (other.row.target_file != "*" && other.row.target_file != file)) continue;
                other.snapshot.advance(file, before, after);
            }
        }
    }
    for (const auto& other : pending) {
        if (&other != match) other.snapshot.save(db);
    }

    bool duplicate = false;
    if (!captured.entries.empty()) {
        captured.edit_hash = git::Engine::hashObject(repoRoot, identity);
        if (captured.edit_hash.empty()) throw std::runtime_error("Could not fingerprint captured edits");
        duplicate = duplicateEdit(db, captured);
        if (!duplicate) {
            persist::Session row{};
            row.session_id = captured.session_id;
            row.agent = agent;
            row.model = model;
            row.author = author;
            row.ts_start = captured.ts_start;
            row.ts_end = captured.ts_end;
            row.additions = captured.additions;
            row.deletions = captured.deletions;
            row.json_data = SessionJson::write(captured);
            requireDb(db.saveSession(row) > 0, db);
        }
    }
    if (match) {
        requireDb(db.markCheckpointProcessed(match->row.id), db);
        snapshot.forget(db);
    }
    requireDb(txn.commit(), db);
    if (match) SnapshotDirectory::discard(root, snapshot.directory);

    if (quiet) {
        if (agent == "codex") traceHook("post", captured.entries.empty() ? "unchanged" :
                                                   duplicate ? "duplicate" : "recorded");
        return;
    }
    if (captured.entries.empty()) {
        std::cout << "No changes to record\n";
    } else if (duplicate) {
        std::cout << "Duplicate session ignored\n";
    } else {
        std::cout << "Session recorded: " << captured.session_id << "\n"
                  << "  Agent: " << agent << "\n"
                  << "  Model: " << model << "\n"
                  << "  Files changed: " << captured.entries.size() << "\n"
                  << "  Additions: " << captured.additions << "\n"
                  << "  Deletions: " << captured.deletions << "\n";
    }
}

static void printUsage(const std::string& command) {
    if (command == "pre") {
        std::cout << "Usage: ghost pre --agent <name> [--file <path>] [--hook-json]\n";
    } else if (command == "post") {
        std::cout << "Usage: ghost post --agent <name> [--model <model>] [--file <path>] [--hook-json]\n";
    } else if (command == "reset") {
        std::cout << "Usage: ghost reset\n";
    } else {
        std::cout << "Usage: ghost <pre|post|reset> [options]\n";
        std::cout << "  pre    Snapshot the working tree before agent edits\n";
        std::cout << "  post   Record an agent session after agent edits\n";
        std::cout << "  reset  Clear pending checkpoints\n";
    }
    std::cout << "Options:\n";
    std::cout << "  --agent <name>     Agent name (required for pre/post)\n";
    std::cout << "  --model <model>    Model name (optional)\n";
    std::cout << "  --file <path>      Target file for per-edit checkpoint (optional)\n";
    std::cout << "  --call-id <id>     Match overlapping tool invocations\n";
    std::cout << "  --hook-json        Read agent hook JSON from stdin (optional)\n";
    std::cout << "  --codex-hook       Alias for --hook-json\n";
    std::cout << "  --allow-standalone Attribute uncommitted changes with no checkpoint (post only)\n";
}

int run_checkpoint(const std::string& command, int argc, char* argv[]) try {
    std::error_code pathEc;
    fs::path invocationCwd = fs::current_path(pathEc);
    if (command.empty() || hasFlag(argc, argv, "--help") || hasFlag(argc, argv, "-h")) {
        printUsage(command);
        return command.empty() ? 1 : 0;
    }

    if (command == "show") {
        std::cout << "Checkpoint inspection moved to `ghost status`, which shows pending sessions and checkpoints.\n";
        return 0;
    }
    if (command != "pre" && command != "post" && command != "reset") {
        std::cerr << "Unknown command: " << command << "\n";
        return 1;
    }

    const bool hook = hasFlag(argc, argv, "--hook-json") || hasFlag(argc, argv, "--codex-hook");
    const auto agent = getArg(argc, argv, "--agent");
    const auto trace = [&](const char* reason) {
        if (hook && agent == "codex") traceHook(command, reason);
    };
    trace("entered");
    auto event = hook ? HookEvent::parse(readStdinAll()) : HookEvent{};
    if (hook && (!event.valid_json || !event.isEditTool())) {
        trace(!event.valid_json ? "invalid-input" : event.tool == "exec" ? "skip-exec" : "skip-non-edit");
        return 0;
    }
    trace(event.patch_paths.empty() ? "edit" : "patch");
    if (command != "reset" && agent.empty()) {
        printUsage(command);
        return 1;
    }
    std::string file = getArg(argc, argv, "--file");
    if (file.empty()) file = event.file_path;
    auto callId = getArg(argc, argv, "--call-id");
    if (callId.empty()) callId = event.call_id;

    auto base = event.cwd.empty() ? invocationCwd : fs::absolute(event.cwd);
    auto capture = [&](const std::string& file) {
        std::string repoRoot;
        if (!hook || file.empty()) repoRoot = git::Engine::discoverRoot(base.string());
        std::string target = "*";
        if (!file.empty()) {
            auto absolute = (base / fs::path(file)).lexically_normal();
            // Hook processes may start outside the workspace. Follow an explicit
            // edit to its owning repo, but never redirect manual CLI commands.
            if (hook) {
                repoRoot = findRepoRootForPath(absolute.string());
            }
            if (!repoRoot.empty()) {
                target = absolute.lexically_relative(fs::path(repoRoot)).generic_string();
                Snapshot::workingFile(repoRoot, target);
            }
        }

        if (repoRoot.empty()) {
            if (hook) { trace("outside-repository"); return; }
            throw std::runtime_error("Not in a git repository");
        }
        const auto ignore = config::GhostConfigReader::load(repoRoot).ignore;
        if (command == "pre" && target != "*" && config::IgnoreMatcher::matches(target, ignore)) {
            trace("ignored");
            if (!hook) std::cout << "Skipped banished path (ghost.yml ignore): " << target << "\n";
            return;
        }

        const auto root = CheckpointStore::snapshotRoot(repoRoot);
        auto* db = persist::getRepoDb(repoRoot);
        if (!db) throw std::runtime_error("Failed to open Ghost database");
        if (command == "reset") {
            resetCheckpoints(*db, root);
            std::cout << "Pre-state cleared\n";
        } else if (command == "pre") {
            const auto files = Snapshot::candidates(repoRoot, target == "*" ? "" : target, ignore);
            recordPre(*db, root, repoRoot, agent, target, callId, files, hook);
            trace("checkpoint");
        } else {
            std::string model = event.model.empty() ? getArg(argc, argv, "--model") : event.model;
            if ((model.empty() || model == "unknown") && agent == "opencode") {
                const char* home = std::getenv("USERPROFILE");
                if (!home) home = std::getenv("HOME");
                if (home) {
                    std::ifstream in(fs::path(home) / ".ghost" / ".current_model");
                    if (std::getline(in, model) && !model.empty() && model.back() == '\r') model.pop_back();
                }
            }
            if (model.empty() || model == "unknown") model = agent;
            recordPost(*db, root, repoRoot, agent, target, callId, model, ignore,
                       hasFlag(argc, argv, "--allow-standalone"), hook);
        }
    };

    if (event.patch_paths.empty() || hasFlag(argc, argv, "--file")) {
        capture(file);
    } else {
        // Keep per-file checkpoints even for one call spanning sibling repos.
        std::set<fs::path> seen;
        bool failed = false;
        for (const auto& path : event.patch_paths) {
            try {
                auto absolute = (base / fs::path(path)).lexically_normal();
                if (seen.insert(absolute).second) capture(absolute.string());
            } catch (const std::exception& e) {
                trace("capture-failed");
                std::cerr << "Ghost checkpoint: " << e.what() << "\n";
                failed = true;
            }
        }
        if (failed) return 1;
    }
    return 0;
} catch (const std::exception& e) {
    if ((hasFlag(argc, argv, "--hook-json") || hasFlag(argc, argv, "--codex-hook")) &&
        getArg(argc, argv, "--agent") == "codex") traceHook(command, "failed");
    std::cerr << "Ghost checkpoint: " << e.what() << "\n";
    return 1;
}

} // namespace checkpoint
} // namespace ghost
