#include "agent_hooks.hpp"
#include "agent_detector.hpp"
#include "hooks_json.hpp"
#include "opencode_plugin.hpp"
#include "git/command.hpp"
#include "util/files.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>

namespace fs = std::filesystem;

namespace ghost {
namespace hooks {

namespace {

fs::path configPath(const fs::path& dir, const std::string& agent) {
    if (agent == "opencode") return dir / "ghost.ts";
    if (agent == "claude" || agent == "gemini") return dir / "settings.json";
    if (agent == "copilot") return dir / "ghost.json";
    return dir / "hooks.json";
}

// Missing files can be created. Unreadable files and symlinks must not be
// mistaken for new documents or replaced during installation.
std::optional<std::string> readConfig(const fs::path& path) {
    std::error_code ec;
    auto status = fs::symlink_status(path, ec);
    if (status.type() == fs::file_type::not_found) return std::string();
    if (ec || !fs::is_regular_file(status)) return std::nullopt;
    std::ifstream file(path, std::ios::binary);
    if (!file) return std::nullopt;
    std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (file.bad()) return std::nullopt;
    return text;
}

// Publish only complete data, from the same filesystem. A second Ghost
// installer cannot share the temporary directory or overwrite stale content.
bool publish(const fs::path& path, const std::string& before, const std::string& after) {
    if (before == after) return true;
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) return false;
    fs::path staging = path;
    staging += ".ghost-update";
    if (!fs::create_directory(staging, ec)) return false;
    fs::path temp = staging / "new";
    auto write = [&]() {
#ifndef _WIN32
        fs::permissions(staging, fs::perms::owner_all, ec);
        if (ec) return false;
#endif
        std::ofstream file(temp, std::ios::binary);
        file << after;
        file.close();
        if (!file) return false;
#ifndef _WIN32
        auto perms = fs::perms::owner_read | fs::perms::owner_write;
        if (fs::exists(path, ec)) perms = fs::status(path, ec).permissions();
        if (ec) return false;
        fs::permissions(temp, perms, ec);
        if (ec) return false;
#endif
        if (readConfig(path) != before) return false;
        fs::rename(temp, path, ec);
        return !ec;
    };
    bool ok = write();
    fs::remove(temp, ec);
    fs::remove(staging, ec);
    return ok;
}

bool bundledPlugin(std::string text) {
    for (size_t i = 0; (i = text.find("\r\n", i)) != std::string::npos; ++i) text.erase(i, 1);
    if (text == openCodePluginContent()) return true;
    // These are the complete Git blob IDs of the two older shipped templates
    // (0.1.29 and the initial single-binary version). Preserve custom plugins.
    auto hash = git::Command::run("", {"hash-object", "--stdin"}, text);
    if (!hash.ok()) return false;
    auto id = hooks_json::trim(hash.stdoutText);
    return id == "669b2b0ecc754ec828a3a817b7488c4a4b9777b8" ||
           id == "daabcf724fe3533c6efb3386616561a7b6448d75";
}

bool updatePlugin(const fs::path& path, const std::string& text, bool install) {
    std::error_code ec;
    if (!text.empty() && !bundledPlugin(text)) {
        std::cerr << "  Existing OpenCode plugin is not a bundled Ghost version. Preserved " << path << "\n";
        return false;
    }
    if (install) {
        if (!publish(path, text, openCodePluginContent())) return false;
    } else if (!text.empty() && !fs::remove(path, ec)) {
        return false;
    }
    auto legacy = path.parent_path().parent_path() / "plugin" / "ghost.ts";
    auto old = readConfig(legacy);
    if (!old) return false;
    if (!old->empty() && bundledPlugin(*old)) return fs::remove(legacy, ec);
    return true;
}

bool updateHooks(const fs::path& dir, const std::string& agent, bool install) {
    auto path = configPath(dir, agent);
    auto text = readConfig(path);
    if (!text) {
        std::cerr << "  Cannot safely read agent config " << path << "\n";
        return false;
    }
    if (agent == "opencode") return updatePlugin(path, *text, install);
    if (install && agent == "codex" && !AgentHooks::codexHooksEnabled()) {
        std::cerr << "  Review Codex config.toml. Hooks are disabled or the file is unreadable.\n";
        return false;
    }
    auto bin = (fs::path(util::Files::homeDir()) / ".ghost" / "bin").generic_string();
    auto result = hooks_json::editCapture(*text, agent, bin, install);
    if (!result) {
        std::cerr << "  Unsupported hook configuration. Preserved " << path << "\n";
        return false;
    }
    return publish(path, *text, *result);
}

hooks_json::CaptureState readCapture(const std::string& agent) {
    auto dir = AgentDetector::getGlobalConfigDir(agent);
    if (dir.empty() || util::Files::homeDir().empty()) return {};
    auto text = readConfig(configPath(dir, agent));
    return text ? hooks_json::inspectCapture(*text, agent) : hooks_json::CaptureState{};
}

} // namespace

bool AgentHooks::codexHooksEnabled() {
    auto dir = AgentDetector::getGlobalConfigDir("codex");
    if (dir.empty() || util::Files::homeDir().empty()) return false;
    auto toml = readConfig(fs::path(dir) / "config.toml");
    return toml && hooks_json::codexHooksEnabled(*toml);
}

bool AgentHooks::hasCaptureHooks(const std::string& agent) {
    if (agent == "opencode") {
        if (util::Files::homeDir().empty()) return false;
        auto text = readConfig(configPath(AgentDetector::getGlobalConfigDir(agent), agent));
        return text && *text == openCodePluginContent();
    }
    if (agent == "codex" && !codexHooksEnabled()) return false;
    auto state = readCapture(agent);
    return state.pre && state.post;
}

std::vector<std::string> AgentHooks::codexTrustKeys() {
    return readCapture("codex").trustKeys;
}

std::vector<std::string> AgentHooks::knownAgents() {
    return {"claude", "cursor", "copilot", "codex", "opencode", "antigravity", "gemini"};
}

std::vector<std::string> AgentHooks::defaultCaptureAgents() {
    return {"opencode", "codex", "claude", "cursor", "antigravity"};
}

std::string AgentHooks::displayName(const std::string& agent) {
    if (agent == "claude") return "Claude Code";
    if (agent == "cursor") return "Cursor";
    if (agent == "copilot") return "GitHub Copilot CLI";
    if (agent == "codex") return "OpenAI Codex CLI";
    if (agent == "opencode") return "OpenCode";
    if (agent == "antigravity") return "Google Antigravity";
    if (agent == "gemini") return "Google Gemini CLI";
    return agent;
}

bool AgentHooks::installForAgent(const std::string& repoRoot, const std::string& agent, bool global) {
    if (!global) {
        (void)repoRoot;
        std::cerr << "  Repo-level agent hooks are no longer installed. Use global hooks instead.\n";
        return false;
    }

    if (util::Files::homeDir().empty()) return false;
    std::string configDir = AgentDetector::getGlobalConfigDir(agent);

    if (configDir.empty()) {
        std::cerr << "  Unknown agent: " << agent << "\n";
        return false;
    }

    bool result = updateHooks(configDir, agent, true);
    if (result) {
        std::cout << "  Installed hooks for " << displayName(agent)
                  << " (" << (global ? "global" : "repo") << ")\n";
    } else {
        std::cerr << "  Failed to install hooks for " << displayName(agent) << "\n";
    }
    return result;
}

bool AgentHooks::uninstallForAgent(const std::string& repoRoot, const std::string& agent, bool global) {
    std::string configDir;
    if (global ? util::Files::homeDir().empty() : repoRoot.empty()) return false;
    if (global) {
        configDir = AgentDetector::getGlobalConfigDir(agent);
    } else {
        // Keep repo-level uninstall as a legacy cleanup path for old installs.
        configDir = AgentDetector::getLegacyRepoConfigDir(agent, repoRoot);
    }

    if (configDir.empty()) {
        std::cerr << "  Unknown agent: " << agent << "\n";
        return false;
    }

    bool result = updateHooks(configDir, agent, false);
    if (result) {
        std::cout << "  Uninstalled hooks for " << displayName(agent)
                  << " (" << (global ? "global" : "repo") << ")\n";
    } else {
        std::cerr << "  Failed to uninstall hooks for " << displayName(agent) << "\n";
    }
    return result;
}

bool AgentHooks::installAll(const std::string& repoRoot, bool global) {
    std::vector<std::string> installed = AgentDetector::detectInstalled();
    if (installed.empty()) {
        std::cout << "  No supported AI coding agents detected.\n";
        std::cout << "  Supported agents: ";
        auto agents = knownAgents();
        for (size_t i = 0; i < agents.size(); ++i) {
            std::cout << displayName(agents[i]);
            if (i + 1 < agents.size()) std::cout << ", ";
        }
        std::cout << "\n";
        std::cout << "  Use --agent <name> to install hooks for a specific agent.\n";
        return false;
    }

    bool allOk = true;
    for (const auto& agent : installed) {
        if (!installForAgent(repoRoot, agent, global)) allOk = false;
    }
    return allOk;
}

bool AgentHooks::uninstallAll(const std::string& repoRoot, bool global) {
    auto agents = knownAgents();
    bool allOk = true;
    for (const auto& agent : agents) {
        if (!uninstallForAgent(repoRoot, agent, global)) allOk = false;
    }
    return allOk;
}

}
}
