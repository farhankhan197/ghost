#include "installer.hpp"
#include "agent_hooks.hpp"
#include "git/command.hpp"
#include "util/files.hpp"
#include <fstream>
#include <sstream>
#include <set>
#include <filesystem>
#include <iostream>
#include <vector>
#include <ctime>
#include <cstdlib>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace ghost {
namespace hooks {

static std::string getBinDir() {
    return util::Files::homeDir() + "/.ghost/bin";
}

static std::string getCurrentExeDir() {
    char path[4096];
#ifdef _WIN32
    DWORD len = GetModuleFileNameA(NULL, path, sizeof(path));
    if (len == 0 || len == sizeof(path)) return "";
#else
    ssize_t len = readlink("/proc/self/exe", path, sizeof(path));
    if (len == -1 || len == static_cast<ssize_t>(sizeof(path))) return "";
    path[len] = '\0';
#endif
    return fs::path(path).parent_path().string();
}

static bool copyFile(const std::string& src, const std::string& dst) {
    std::error_code ec;
    if (fs::exists(src, ec) && fs::exists(dst, ec) && fs::equivalent(src, dst, ec)) {
        return true;
    }
    fs::create_directories(fs::path(dst).parent_path(), ec);
    fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
#ifndef _WIN32
    if (!ec) {
        fs::permissions(
            dst,
            fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
            fs::perm_options::add,
            ec
        );
    }
#endif
    return !ec;
}

static void addExistingNpmPackageBinDir(std::vector<fs::path>& dirs, const fs::path& binDir) {
    std::error_code ec;
    if (!fs::exists(binDir, ec) || !fs::is_directory(binDir, ec)) return;
    if (!fs::exists(binDir / "ghost.js", ec)) return;

    fs::path normalized = fs::weakly_canonical(binDir, ec);
    if (ec) normalized = fs::absolute(binDir, ec);
    if (ec) normalized = binDir;

    for (const auto& existing : dirs) {
        std::error_code eqEc;
        if (fs::equivalent(existing, normalized, eqEc) || existing.string() == normalized.string()) {
            return;
        }
    }
    dirs.push_back(normalized);
}

static std::vector<fs::path> existingNpmPackageBinDirs() {
    std::vector<fs::path> dirs;
    auto addPackageRoot = [&](const fs::path& root) {
        addExistingNpmPackageBinDir(dirs, root / "@musunoa" / "ghost" / "bin");
    };

    if (const char* prefix = std::getenv("NPM_CONFIG_PREFIX")) {
        fs::path prefixPath(prefix);
        addPackageRoot(prefixPath / "node_modules");
        addPackageRoot(prefixPath / "lib" / "node_modules");
    }

    std::string home = util::Files::homeDir();
    if (!home.empty()) {
        fs::path homePath(home);
#ifdef _WIN32
        addPackageRoot(homePath / "AppData" / "Roaming" / "npm" / "node_modules");
#else
        addPackageRoot(homePath / ".npm-global" / "lib" / "node_modules");
#endif
    }

#ifdef _WIN32
    if (const char* appData = std::getenv("APPDATA")) {
        addPackageRoot(fs::path(appData) / "npm" / "node_modules");
    }
#endif

    if (const char* pathEnv = std::getenv("PATH")) {
#ifdef _WIN32
        const char separator = ';';
#else
        const char separator = ':';
#endif
        std::stringstream ss(pathEnv);
        std::string entry;
        while (std::getline(ss, entry, separator)) {
            if (entry.empty()) continue;
            if (entry.size() >= 2 &&
                ((entry.front() == '"' && entry.back() == '"') || (entry.front() == '\'' && entry.back() == '\''))) {
                entry = entry.substr(1, entry.size() - 2);
            }

            fs::path pathEntry(entry);
#ifdef _WIN32
            addPackageRoot(pathEntry / "node_modules");
#else
            if (pathEntry.filename() == "bin") {
                addPackageRoot(pathEntry.parent_path() / "lib" / "node_modules");
            }
#endif
        }
    }

    return dirs;
}

static void syncExistingNpmWrapperBinaries(
    const std::string& ghostSrc,
    const std::string& ghostName
) {
    for (const auto& binDir : existingNpmPackageBinDirs()) {
        if (copyFile(ghostSrc, (binDir / ghostName).string())) {
            std::cout << "  Updated npm wrapper binaries in " << binDir.string() << "\n";
        } else {
            std::cerr << "  Warning: could not update npm wrapper binaries in " << binDir.string() << "\n";
        }
    }
}

static std::vector<fs::path> legacyRepoOpenCodePluginPaths(const fs::path& repoRoot) {
    fs::path opencodeDir = repoRoot / ".opencode";
    return {
        opencodeDir / "plugins" / "ghost.ts",
        opencodeDir / "plugin" / "ghost.ts",
    };
}

static const char* POST_COMMIT_HOOK = R"(#!/bin/sh
GHOST="${GHOST_BIN:+$GHOST_BIN/ghost}"
GHOST="${GHOST:-$HOME/.ghost/bin/ghost}"
"$GHOST" post-commit 2>/dev/null || true
)";

static const char* PRE_PUSH_HOOK = R"HOOK(#!/bin/sh
REPO_ROOT="$(git rev-parse --show-toplevel)"
GHOST="${GHOST_BIN:+$GHOST_BIN/ghost}"
GHOST="${GHOST:-$HOME/.ghost/bin/ghost}"

GHOST_YML="$REPO_ROOT/ghost.yml"
GHOST_REQUIRED="false"
if [ -f "$GHOST_YML" ]; then
    if grep -q '^required: *true' "$GHOST_YML" 2>/dev/null; then
        GHOST_REQUIRED="true"
    fi
fi

if [ "$GHOST_REQUIRED" != "true" ]; then
    exit 0
fi

BASE_REF="$(git symbolic-ref --quiet --short refs/remotes/origin/HEAD 2>/dev/null)"
if [ -n "$BASE_REF" ]; then
    BASE_REF="origin/${BASE_REF#origin/}"
else
    BASE_REF="origin/main"
fi

if ! git rev-parse --verify "$BASE_REF" >/dev/null 2>&1; then
    BASE_REF=""
fi

BLOCKED=""

while read local_ref local_oid remote_ref remote_oid
do
    if [ "$local_oid" = "0000000000000000000000000000000000000000" ]; then
        continue
    fi

    case "$local_ref:$remote_ref" in
        refs/notes/*:*|*:refs/notes/*|refs/tags/*:*|*:refs/tags/*)
            continue
            ;;
    esac

    case "$local_ref:$remote_ref" in
        refs/heads/*:*|*:refs/heads/*)
            ;;
        *)
            continue
            ;;
    esac

    CHECK_BASE="$BASE_REF"
    if [ -z "$CHECK_BASE" ]; then
        if [ "$remote_oid" = "0000000000000000000000000000000000000000" ]; then
            continue
        fi
        CHECK_BASE="$remote_oid"
    fi

    echo ""
    echo "Ghost: verifying final diff against $CHECK_BASE"
    if ! "$GHOST" verify-pr "$CHECK_BASE..$local_oid" --base "$CHECK_BASE" --no-fetch; then
        BLOCKED="1"
    fi
done

if [ -n "$BLOCKED" ]; then
    echo ""
    echo "Ghost blocked this push."
    echo "Run: ghost verify-pr --base ${BASE_REF:-origin/main} for details."
    exit 1
fi

exit 0
)HOOK";

static const char* POST_REWRITE_HOOK = R"HOOK(#!/bin/sh
# Ghost post-rewrite hook: rebase, amend, etc.
GHOST="${GHOST_BIN:+$GHOST_BIN/ghost}"
GHOST="${GHOST:-$HOME/.ghost/bin/ghost}"

# stdin contains old-sha new-sha pairs (one per line)
"$GHOST" rewrite-log --stdin 2>/dev/null || true
)HOOK";

static const char* POST_MERGE_HOOK = R"HOOK(#!/bin/sh
# Ghost post-merge hook
GHOST="${GHOST_BIN:+$GHOST_BIN/ghost}"
GHOST="${GHOST:-$HOME/.ghost/bin/ghost}"

REPO_ROOT="$(git rev-parse --show-toplevel)"

if [ "$GHOST_MERGE_SQUASH" = "1" ]; then
    "$GHOST" working-state --save --key merge_squash --repo "$REPO_ROOT" 2>/dev/null || true
fi

"$GHOST" rewrite-log --event merge --repo "$REPO_ROOT" 2>/dev/null || true
)HOOK";

static const char* POST_CHECKOUT_HOOK = R"HOOK(#!/bin/sh
# Ghost post-checkout hook: detect stash pop, branch switch
GHOST="${GHOST_BIN:+$GHOST_BIN/ghost}"
GHOST="${GHOST:-$HOME/.ghost/bin/ghost}"

REPO_ROOT="$(git rev-parse --show-toplevel)"
PREV_HEAD="$1"
NEW_HEAD="$2"
CHECKOUT_TYPE="$3"

if [ "$CHECKOUT_TYPE" = "0" ]; then
    # File-level checkout (e.g., git checkout -- <file>) -- ignore
    exit 0
fi

"$GHOST" rewrite-log --event checkout --repo "$REPO_ROOT" --prev "$PREV_HEAD" --new "$NEW_HEAD" 2>/dev/null || true
)HOOK";

static const char* PRE_MERGE_COMMIT_HOOK = R"HOOK(#!/bin/sh
# Ghost pre-merge-commit hook: save working state before merge commit
GHOST="${GHOST_BIN:+$GHOST_BIN/ghost}"
GHOST="${GHOST:-$HOME/.ghost/bin/ghost}"

REPO_ROOT="$(git rev-parse --show-toplevel)"
"$GHOST" working-state --save --key merge_commit --repo "$REPO_ROOT" 2>/dev/null || true
)HOOK";

int Installer::installBin() {
    std::string binDir = getBinDir();
    std::error_code ec;
    fs::create_directories(binDir, ec);

    std::string exeDir = getCurrentExeDir();
    if (exeDir.empty()) {
        std::cerr << "Could not determine Ghost binary location\n";
        return 1;
    }

#ifdef _WIN32
    std::string ghostName = "ghost.exe";
    std::string legacyCheckpointName = "ghost-checkpoint.exe";
#else
    std::string ghostName = "ghost";
    std::string legacyCheckpointName = "ghost-checkpoint";
#endif
    std::string ghostSrc = (fs::path(exeDir) / ghostName).string();

    bool ok = true;

    if (fs::exists(ghostSrc, ec)) {
        if (copyFile(ghostSrc, (fs::path(binDir) / ghostName).string())) {
            std::cout << "  Installed " << ghostName << " to " << binDir << "\n";
        } else {
            std::cerr << "  Failed to copy " << ghostName << "\n";
            ok = false;
        }
    } else {
        std::cerr << "  " << ghostName << " not found at " << ghostSrc << "\n";
        ok = false;
    }

    // Remove the legacy second binary if a previous install left it behind.
    // Capture is now `ghost pre` / `ghost post` in the single binary.
    std::error_code rmEc;
    if (ok) fs::remove(fs::path(binDir) / legacyCheckpointName, rmEc);

    if (ok) {
        syncExistingNpmWrapperBinaries(ghostSrc, ghostName);
    }

    return ok ? 0 : 1;
}

namespace {
struct RepoHook {
    const char* name;
    const char* script;
};

const RepoHook repoHooks[] = {
    {"post-commit", POST_COMMIT_HOOK}, {"pre-push", PRE_PUSH_HOOK},
    {"post-rewrite", POST_REWRITE_HOOK}, {"post-merge", POST_MERGE_HOOK},
    {"post-checkout", POST_CHECKOUT_HOOK}, {"pre-merge-commit", PRE_MERGE_COMMIT_HOOK}
};

bool matchesHook(const fs::path& path, const RepoHook& hook) {
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(path, ec)) || ec) return false;
    return util::Files::readText(path) == hook.script;
}

const char* noteRefs[] = {"refs/notes/ghost", "refs/notes/ghost-verified", "refs/notes/ghost-signatures"};

bool ensureNoteRefs(const std::string& root, bool install) {
    auto config = git::Command::run(root, {"config", "--get-all", "remote.origin.push"});
    if (!config.ok() && config.exitCode != 1) return false;
    std::istringstream lines(config.stdoutText);
    std::set<std::string> refs;
    std::string line;
    bool hasBranch = false;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line.front() == '+') line.erase(0, 1);
        if (line.empty()) continue;
        if (line.rfind("refs/notes/", 0) != 0) hasBranch = true;
        const auto colon = line.find(':');
        if (colon == std::string::npos || line.substr(0, colon) == line.substr(colon + 1))
            refs.insert(line.substr(0, colon));
    }
    auto add = [&](const std::string& ref) {
        return install && git::Command::run(root, {"config", "--add", "remote.origin.push", ref}).ok();
    };
    // Adding only note refspecs suppresses the normal branch push.
    if (!hasBranch && !add("HEAD")) return false;
    for (const auto* ref : noteRefs)
        if (!refs.count(ref) && !add(ref)) return false;
    return true;
}
}

bool Installer::hasNotesRefs(const std::string& root) { return ensureNoteRefs(root, false); }
bool Installer::configureNotesRefs(const std::string& root) { return ensureNoteRefs(root, true); }

bool Installer::hasRepoHook(const std::string& root, const std::string& name) {
    const auto path = fs::path(root) / ".git" / "hooks" / name;
    for (const auto& hook : repoHooks) {
        if (name != hook.name || !matchesHook(path, hook)) continue;
#ifndef _WIN32
        return access(path.c_str(), X_OK) == 0;
#else
        return true;
#endif
    }
    return false;
}

bool Installer::canInstallRepo(const std::string& repoRoot) {
    fs::path root(repoRoot);
    const auto hooksDir = root / ".git" / "hooks";
    std::error_code ec;
    auto custom = git::Command::run(repoRoot, {"config", "--get", "core.hooksPath"});
    if (custom.exitCode != 1) {
        std::cerr << "Custom core.hooksPath configured. Integrate Ghost with your existing Git hooks first.\n";
        return false;
    }
    if (!fs::is_directory(root / ".git", ec) || fs::is_symlink(hooksDir, ec)) {
        std::cerr << "Expected a repository with a local .git/hooks directory.\n";
        return false;
    }
    // Check the entire set before writing. Never overwrite a user's hook.
    for (const auto& hook : repoHooks) {
        auto path = hooksDir / hook.name;
        if (fs::symlink_status(path, ec).type() != fs::file_type::not_found && !matchesHook(path, hook)) {
            std::cerr << "Existing custom hook preserved: " << path.string()
                      << ". Resolve this conflict before installing Ghost.\n";
            return false;
        }
    }
    return true;
}

int Installer::installRepo(const std::string& repoRoot) {
    if (!canInstallRepo(repoRoot)) return 1;
    fs::path root(repoRoot);
    std::cout << "Installing Ghost in " << repoRoot << "\n";
    const auto hooksDir = root / ".git" / "hooks";
    std::error_code ec;
    fs::create_directories(hooksDir, ec);
    if (ec) return 1;
    for (const auto& hook : repoHooks) {
        auto path = hooksDir / hook.name;
        if (!util::Files::writeTextIfMissing(path, hook.script, false) ||
            !util::Files::makeExecutable(path) || !matchesHook(path, hook)) {
            std::cerr << "Failed to install " << hook.name << " hook\n";
            return 1;
        }
        std::cout << "  Configured .git/hooks/" << hook.name << "\n";
    }
    if (!configureNotesRefs(repoRoot)) {
        std::cerr << "Could not configure Ghost notes push refs\n";
        return 1;
    }
    std::cout << "  Configured notes push\n";

    // Bootstrap step: detect unpushed commits without ghost notes
    {
        std::string unpushed = git::Command::capture(repoRoot, {"log", "--branches", "--not", "--remotes", "--format=%H"}, "", true);
        if (!unpushed.empty()) {
            std::istringstream commits(unpushed);
            std::string sha;
            std::vector<std::string> missingNotes;
            int totalUnpushed = 0;
            
            while (std::getline(commits, sha)) {
                if (sha.empty()) continue;
                totalUnpushed++;
                std::string note = git::Command::capture(repoRoot, {"notes", "--ref=refs/notes/ghost", "show", sha}, "", true);
                if (note.empty()) {
                    missingNotes.push_back(sha);
                }
            }
            
            if (!missingNotes.empty()) {
                std::cout << "\n  Bootstrap: " << missingNotes.size() << " of " << totalUnpushed
                          << " unpushed commit(s) have no ghost notes.\n";
                std::cout << "  These commits will be permanently recorded as human-authored.\n";
                
                // Ask for confirmation in interactive mode
                bool confirmed = true;
                if (
#ifdef _WIN32
                    _isatty(_fileno(stdin)) && _isatty(_fileno(stdout))
#else
                    isatty(fileno(stdin)) && isatty(fileno(stdout))
#endif
                ) {
                    std::cout << "\n  Confirm and continue? [y/N]: ";
                    std::string response;
                    std::getline(std::cin, response);
                    confirmed = (response == "y" || response == "Y" || response == "yes");
                }
                
                if (confirmed) {
                    std::string ghostDir = (root / ".git" / "ghost").string();
                    fs::create_directories(ghostDir, ec);
                    std::string logPath = ghostDir + "/bootstrap.log";
                    std::ofstream log(logPath, std::ios::app);
                    if (log.is_open()) {
                        time_t now = std::time(nullptr);
                        log << "[" << now << "] Bootstrap confirmed. "
                            << missingNotes.size() << " commits without ghost notes:\n";
                        for (const auto& s : missingNotes) {
                            log << "  " << s << "\n";
                        }
                        log.close();
                        std::cout << "  Bootstrap log written to .git/ghost/bootstrap.log\n";
                    }
                } else {
                    std::cout << "  Bootstrap cancelled.\n";
                }
            }
        }
    }

    std::cout << "Done. Ghost repo policy and Git hooks are installed.\n";
    return 0;
}

int Installer::installGlobal() {
    if (installBin() != 0) return 1;
    bool ok = true;
    for (const auto& agent : AgentHooks::defaultCaptureAgents()) {
        if (!AgentHooks::installForAgent("", agent, true)) {
            ok = false;
        }
    }

    if (ok) {
        std::cout << "Done. Ghost will track AI edits for supported agents globally.\n";
    }

    return ok ? 0 : 1;
}

int Installer::uninstallRepo(const std::string& repoRoot) {
    fs::path root(repoRoot);
    std::error_code ec;

    for (const auto& pluginPath : legacyRepoOpenCodePluginPaths(root)) {
        if (fs::remove(pluginPath, ec)) {
            std::cout << "  Removed " << fs::relative(pluginPath, root).string() << "\n";
        }
    }
    fs::remove((root / ".opencode" / "plugin"), ec);

    for (const auto& hook : repoHooks) {
        auto path = root / ".git" / "hooks" / hook.name;
        if (!matchesHook(path, hook)) continue;
        if (!fs::remove(path, ec) && ec) {
            std::cerr << "Could not remove " << path.string() << "\n";
            return 1;
        }
        std::cout << "  Removed .git/hooks/" << hook.name << "\n";
    }

    std::cout << "Done. Ghost uninstalled from this repo.\n";
    return 0;
}

int Installer::uninstallGlobal() {
    bool ok = true;
    for (const auto& agent : AgentHooks::defaultCaptureAgents()) {
        if (!AgentHooks::uninstallForAgent("", agent, true)) {
            ok = false;
        }
    }
    if (ok) std::cout << "Done. Ghost global agent hooks removed.\n";
    return ok ? 0 : 1;
}

}
}
