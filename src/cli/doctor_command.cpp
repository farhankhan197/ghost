#include "doctor_command.hpp"
#include "exit_codes.hpp"
#include "config/ghost_config.hpp"
#include "git/command.hpp"
#include "git/repo.hpp"
#include "hooks/agent_detector.hpp"
#include "hooks/agent_hooks.hpp"
#include "hooks/installer.hpp"
#include "output/style.hpp"
#include "output/ux.hpp"
#include "util/files.hpp"
#include "util/process.hpp"
#include "util/text.hpp"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace ghost {
namespace cli {
namespace {

bool hasFlag(int argc, char* argv[], const std::string& flag) {
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == flag) return true;
    }
    return false;
}

bool fileExists(const std::string& path) {
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

util::Process::Result runProcess(const std::string& executable, std::vector<std::string> args, const std::string& cwd = "") {
    util::Process::Command command;
    command.executable = executable;
    command.args = std::move(args);
    command.cwd = cwd;
    command.mergeStderr = true;
    return util::Process::capture(command);
}

std::string findExecutable(const std::string& name) {
#ifdef _WIN32
    auto result = runProcess("where", {name});
#else
    auto result = runProcess("which", {name});
#endif
    return result.ok() ? result.stdoutText : "";
}

struct DoctorCheck {
    std::string group;
    std::string label;
    bool ok = false;
    bool fixed = false;
    bool fixable = false;
    std::string detail;
    std::string fix;
    bool advisory = false;
};

std::filesystem::file_time_type modifiedTime(const std::filesystem::path& path) {
    std::error_code ec;
    auto time = std::filesystem::last_write_time(path, ec);
    return ec ? std::filesystem::file_time_type::min() : time;
}

// A trusted_hash belongs to one specific handler. After a merge, Ghost may
// follow someone else's hooks in either the matcher or the handler array.
DoctorCheck inspectCodexHookTrust() {
    DoctorCheck result{"Agents", "Codex hook trust", false, false, false,
        "Codex hook trust is unconfirmed", "Open Codex /hooks to review Ghost, then start a new task", true};
    const auto keys = hooks::AgentHooks::codexTrustKeys();
    const auto dir = std::filesystem::path(hooks::AgentDetector::getGlobalConfigDir("codex"));
    const auto configPath = dir / "config.toml";
    std::set<std::string> trusted;
    std::string current;
    for (const auto& raw : util::Text::splitLines(util::Files::readText(configPath))) {
        const auto line = util::Text::trim(raw);
        if (line.starts_with("[")) {
            current.clear();
            if (!line.starts_with("[hooks.state.")) continue;
            const auto quote = line.find_first_of("'\"");
            if (quote == std::string::npos) continue;
            const auto end = line.rfind(line[quote]);
            if (end <= quote || end + 1 >= line.size() || line[end + 1] != ']') continue;
            const auto name = line.substr(quote + 1, end - quote - 1);
            for (const auto& key : keys) {
                if (name == key || name.ends_with(":" + key)) current = key;
            }
        } else if (!current.empty()) {
            const auto eq = line.find('=');
            if (eq == std::string::npos || util::Text::trim(line.substr(0, eq)) != "trusted_hash") continue;
            const auto value = util::Text::trim(line.substr(eq + 1));
            if (value.empty() || (value.front() != '"' && value.front() != '\'')) continue;
            const auto end = value.find(value.front(), 1);
            if (end != std::string::npos && end > 1) trusted.insert(current);
        }
    }
    if (keys.empty() || trusted.size() != keys.size()) return result;
    const auto hooksTime = modifiedTime(dir / "hooks.json");
    const auto configTime = modifiedTime(configPath);
    if (hooksTime == std::filesystem::file_time_type::min() ||
        configTime == std::filesystem::file_time_type::min()) return result;

    result.advisory = false;
    result.ok = hooksTime <= configTime;
    result.detail = result.ok ? "Saved trust entries found for Ghost hooks"
                              : "Ghost hooks changed after Codex last saved trusted hook state";
    return result;
}

void renderDoctorChecks(const std::vector<DoctorCheck>& checks, bool verbose) {
    using namespace ghost::output;
    std::string currentGroup;
    for (const auto& check : checks) {
        if (!verbose && check.ok && !check.fixed) continue;
        if (check.group != currentGroup) {
            currentGroup = check.group;
            std::cout << "\n  " << Style::bold(Style::violet(currentGroup)) << "\n";
        }
        std::string state = check.advisory ? "review" : (check.ok ? (check.fixed ? "fixed" : "ready") : "missing");
        std::cout << Ux::checkRow(state, check.label, check.detail);
        if (!check.ok && !check.fix.empty()) std::cout << "    " << Style::dim(check.fix) << "\n";
    }
}

}

int doctor(int argc, char* argv[]) {
    using namespace ghost::output;

    bool verbose = hasFlag(argc, argv, "--verbose") || hasFlag(argc, argv, "-v");
    bool autoFix = hasFlag(argc, argv, "--fix") || hasFlag(argc, argv, "-f");

    std::string repoRoot = git::Repo::getRoot();
    if (repoRoot.empty()) {
        std::cout << Style::header("doctor");
        std::cout << "  " << Style::error("BROKEN") << Style::dim("  Not in a git repository") << "\n\n";
        return kExitError;
    }

    std::vector<DoctorCheck> checks;
    auto add = [&](DoctorCheck check) { checks.push_back(std::move(check)); };

    add({"Repository", "git repository", true, false, false, repoRoot, ""});

    std::string ghostPath = findExecutable("ghost");
    bool ghostInPath = !ghostPath.empty() && ghostPath.find("not found") == std::string::npos;
    add({"Repository", "Ghost in PATH", ghostInPath, false, false,
        ghostInPath ? ghostPath : "", "Run ghost init or add ~/.ghost/bin to PATH"});

    std::string ymlPath = repoRoot + "/ghost.yml";
    if (fileExists(ymlPath)) {
        auto cfg = config::GhostConfigReader::load(repoRoot);
        add({"Policy", "ghost.yml", true, false, false,
            Ux::policySummary(cfg), ""});
    } else {
        // Creating an owner policy requires the role and ownership checks in init.
        add({"Policy", "ghost.yml", false, false, false,
            "", "Ask a maintainer to run ghost init --owner and commit ghost.yml"});
    }

    std::vector<std::string> repoHooks = {
        "post-commit",
        "pre-push",
        "post-rewrite",
        "post-merge",
        "post-checkout",
        "pre-merge-commit"
    };
    const bool defaultPath = git::Command::run(repoRoot, {"config", "--get", "core.hooksPath"}).exitCode == 1;
    std::vector<std::string> missingHooks;
    for (const auto& hookName : repoHooks) {
        if (!hooks::Installer::hasRepoHook(repoRoot, hookName)) missingHooks.push_back(hookName);
    }
    bool hooksFixed = false;
    if (defaultPath && !missingHooks.empty() && autoFix) {
        hooksFixed = hooks::Installer::installRepo(repoRoot) == kExitOk;
        missingHooks.clear();
        for (const auto& hookName : repoHooks) {
            if (!hooks::Installer::hasRepoHook(repoRoot, hookName)) missingHooks.push_back(hookName);
        }
    }
    add({"Capture", "repo hooks", defaultPath && missingHooks.empty(), hooksFixed, defaultPath,
        !defaultPath ? "Git is not using the default hook directory" :
            missingHooks.empty() ? "commit attribution and pre-push enforcement" : "",
        defaultPath ? "Run ghost doctor --fix to install missing repo hooks" :
                      "Review core.hooksPath and integrate Ghost with the active hooks"});
    if (verbose && defaultPath) {
        for (const auto& hookName : repoHooks) {
            bool exists = std::find(missingHooks.begin(), missingHooks.end(), hookName) == missingHooks.end();
            add({"Capture", hookName + " hook", exists, false, true,
                repoRoot + "/.git/hooks/" + hookName,
                "Run ghost doctor --fix"});
        }
    }

    bool hasNotesRef = hooks::Installer::hasNotesRefs(repoRoot);
    bool notesFixed = false;
    if (!hasNotesRef && autoFix) {
        hasNotesRef = hooks::Installer::configureNotesRefs(repoRoot) && hooks::Installer::hasNotesRefs(repoRoot);
        notesFixed = hasNotesRef;
    }
    add({"Notes", "notes push", hasNotesRef, notesFixed, true,
        hasNotesRef ? "refs/notes/ghost configured" : "",
        "Run ghost doctor --fix to configure notes push"});

    auto detected = hooks::AgentDetector::detectInstalled();
    if (detected.empty()) {
        add({"Agents", "agent capture hooks", true, false, false,
            "no supported agents detected", ""});
    } else {
        auto binary = std::filesystem::path(util::Files::homeDir()) / ".ghost/bin/ghost";
#ifdef _WIN32
        binary += ".exe";
#endif
        std::error_code ec;
        bool binReady = std::filesystem::is_regular_file(binary, ec);
        bool binAttempted = !binReady && autoFix;
        if (binAttempted) binReady = hooks::Installer::installBin() == kExitOk;
        add({"Agents", "hook executable", binReady, binAttempted && binReady, true,
             binary.string(), "Run ghost doctor --fix to restore the hook executable"});
        for (const auto& agent : detected) {
            const std::string label = agent + " global hook";
            if (agent == "codex" && !hooks::AgentHooks::codexHooksEnabled()) {
                add({"Agents", label, false, false, false, "Codex hooks disabled or configuration unreadable",
                    "Review the hooks setting in ~/.codex/config.toml"});
                continue;
            }
            bool hasHook = hooks::AgentHooks::hasCaptureHooks(agent);
            bool fixed = false;
            if (!hasHook && autoFix) {
                if (!binAttempted) {
                    binReady = hooks::Installer::installBin() == kExitOk;
                    binAttempted = true;
                }
                fixed = binReady && hooks::AgentHooks::installForAgent(repoRoot, agent, true) &&
                        hooks::AgentHooks::hasCaptureHooks(agent);
                hasHook = fixed;
            }
            add({"Agents", label, hasHook, fixed, true,
                hasHook ? hooks::AgentDetector::getGlobalConfigDir(agent) : "Ghost capture hooks missing or incomplete",
                "Run ghost install-hooks --agent " + agent});
            if (agent == "codex" && hasHook) add(inspectCodexHookTrust());
        }
    }

    int ready = 0;
    int missing = 0;
    int fixable = 0;
    int review = 0;
    for (const auto& check : checks) {
        if (check.advisory) review++;
        else if (check.ok) ready++;
        else {
            missing++;
            if (check.fixable) fixable++;
        }
    }

    bool allOk = missing == 0;
    std::cout << Style::header("doctor");
    std::cout << "  " << (!allOk ? Style::warning("ACTION NEEDED") :
                          review ? Style::warning("REVIEW") : Style::success("HEALTHY"))
              << Style::dim("  ") << Style::glow(std::to_string(ready) + " ready")
              << Style::dim(" · ") << Style::warning(std::to_string(missing) + " missing");
    if (review) std::cout << Style::dim(" · ") << Style::warning(std::to_string(review) + " to review");
    if (fixable) std::cout << Style::dim(" · ") << Style::muted(std::to_string(fixable) + " fixable");
    std::cout << "\n";

    renderDoctorChecks(checks, verbose || autoFix);
    if (fixable && !autoFix) {
        std::cout << Ux::nextBlock({"ghost doctor --fix"});
    }
    std::cout << "\n";
    return allOk ? kExitOk : kExitError;
}

}
}
