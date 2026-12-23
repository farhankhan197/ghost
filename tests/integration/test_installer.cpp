#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <memory>
#include <sstream>
#include <string>
#include <chrono>
#include <vector>

namespace fs = std::filesystem;

static std::string runCapture(const std::string& cmd, const std::string& cwd, int* exitCode = nullptr) {
    std::string fullCmd = "cd \"" + cwd + "\" && " + cmd + " 2>&1";
    FILE* pipe = popen(fullCmd.c_str(), "r");
    std::string result;
    if (pipe) {
        char buffer[1024];
        while (fgets(buffer, sizeof(buffer), pipe)) result += buffer;
        int rc = pclose(pipe);
        if (exitCode) *exitCode = rc;
    } else if (exitCode) {
        *exitCode = -1;
    }
    return result;
}

static std::string quotePath(const fs::path& path) {
    return "\"" + path.string() + "\"";
}

static std::string envHomePrefix(const fs::path& home) {
#ifdef _WIN32
    return "set \"USERPROFILE=" + home.string() + "\" && set \"HOME=" + home.string() +
        "\" && set \"APPDATA=" + (home / "AppData" / "Roaming").string() + "\" && ";
#else
    return "USERPROFILE=\"" + home.string() + "\" HOME=\"" + home.string() +
        "\" NPM_CONFIG_PREFIX=\"" + (home / ".npm-global").string() + "\" ";
#endif
}

static std::string ghostBin() {
#ifdef _WIN32
    std::vector<fs::path> candidates = {
        fs::current_path() / "ghost.exe",
        fs::current_path() / "build" / "ghost.exe",
        fs::current_path().parent_path() / "ghost.exe"
    };
#else
    std::vector<fs::path> candidates = {
        fs::current_path() / "ghost",
        fs::current_path() / "build" / "ghost",
        fs::current_path().parent_path() / "ghost"
    };
#endif
    for (const auto& candidate : candidates) {
        if (fs::exists(candidate)) return candidate.string();
    }
    return candidates.front().string();
}

static std::string readText(const fs::path& path) {
    std::ifstream file(path);
    std::stringstream ss;
    ss << file.rdbuf();
    return ss.str();
}

class TempGitRepo {
public:
    std::string path;
    
    TempGitRepo() {
        auto suffix = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(rand());
        auto tmp = fs::temp_directory_path() / ("ghost-test-" + suffix);
        path = tmp.string();
        fs::create_directories(path);
        
        runCommand("git init", path);
        runCommand("git config user.name \"Test User\"", path);
        runCommand("git config user.email \"test@test.com\"", path);
    }
    
    ~TempGitRepo() {
        if (fs::exists(path)) {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    }
    
private:
    void runCommand(const std::string& cmd, const std::string& cwd) {
        std::string fullCmd = "cd \"" + cwd + "\" && " + cmd + " 2>&1";
        std::unique_ptr<FILE, decltype(&pclose)> pipe(popen(fullCmd.c_str(), "r"), pclose);
        if (pipe) {
            char buffer[256];
            while (fgets(buffer, sizeof(buffer), pipe.get())) {}
        }
    }
};

TEST(InstallerIntegration, TempRepoSetup) {
    TempGitRepo repo;
    
    // Verify .git directory exists
    EXPECT_TRUE(fs::exists(repo.path + "/.git"));
    
    // Verify .git/hooks directory exists
    EXPECT_TRUE(fs::exists(repo.path + "/.git/hooks"));
}

TEST(InstallerIntegration, CustomHookPreventsPartialSetup) {
    TempGitRepo repo;
    fs::path root(repo.path);
    auto custom = root / ".git/hooks/pre-push";
    std::ofstream(custom) << "custom";
    int rc = 0;
    auto out = runCapture(envHomePrefix(root / "home") + quotePath(ghostBin()) +
        " init --owner --mode transparent --force", repo.path, &rc);
    EXPECT_NE(rc, 0) << out;
    EXPECT_EQ(readText(custom), "custom");
    EXPECT_FALSE(fs::exists(root / ".git/hooks/post-commit"));
    EXPECT_FALSE(fs::exists(root / "ghost.yml"));
}

TEST(InstallerIntegration, InitInstallsGlobalAgentCaptureHooksOnly) {
    TempGitRepo repo;
    int rc = 0;
    fs::path root(repo.path);
    fs::path home = root / "home";

#ifdef _WIN32
    fs::path npmBin = home / "AppData" / "Roaming" / "npm" / "node_modules" / "@musunoa" / "ghost" / "bin";
    const std::string ghostExeName = "ghost.exe";
#else
    fs::path npmBin = home / ".npm-global" / "lib" / "node_modules" / "@musunoa" / "ghost" / "bin";
    const std::string ghostExeName = "ghost";
#endif
    fs::create_directories(npmBin);
    {
        std::ofstream(npmBin / "ghost.js") << "wrapper";
        std::ofstream(npmBin / ghostExeName) << "stale";
    }

    // Pre-populate Cursor hooks with unrelated user keys to ensure Ghost preserves them.
    fs::create_directories(home / ".cursor");
    {
        std::ofstream hooks(home / ".cursor" / "hooks.json");
        hooks << "{\n"
              << "  \"version\": 1,\n"
              << "  \"unrelatedSetting\": {\"keep\": true},\n"
              << "  \"beforeFileEdit\": [{\"command\": \"do-not-keep\"}]\n"
              << "}\n";
    }

    std::string out = runCapture(
        envHomePrefix(home) + quotePath(ghostBin()) + " init --owner --mode transparent --force",
        repo.path,
        &rc
    );
    ASSERT_EQ(rc, 0) << out;

    EXPECT_FALSE(fs::exists(root / ".opencode" / "plugins" / "ghost.ts"));
    EXPECT_FALSE(fs::exists(root / ".opencode" / "plugin" / "ghost.ts"));
    EXPECT_FALSE(fs::exists(root / ".codex" / "hooks.json"));
    EXPECT_FALSE(fs::exists(root / ".claude" / "settings.json"));
    EXPECT_FALSE(fs::exists(root / ".cursor" / "hooks.json"));
    EXPECT_FALSE(fs::exists(root / ".agents" / "hooks.json"));

#ifdef _WIN32
    EXPECT_TRUE(fs::exists(home / ".ghost" / "bin" / "ghost.exe"));
    EXPECT_FALSE(fs::exists(home / ".ghost" / "bin" / "ghost-checkpoint.exe"));
#else
    EXPECT_TRUE(fs::exists(home / ".ghost" / "bin" / "ghost"));
    EXPECT_FALSE(fs::exists(home / ".ghost" / "bin" / "ghost-checkpoint"));
#endif
    EXPECT_EQ(fs::file_size(npmBin / ghostExeName), fs::file_size(home / ".ghost" / "bin" / ghostExeName));

    EXPECT_TRUE(fs::exists(home / ".config" / "opencode" / "plugins" / "ghost.ts"));
    EXPECT_TRUE(fs::exists(home / ".codex" / "hooks.json"));
    EXPECT_TRUE(fs::exists(home / ".claude" / "settings.json"));
    EXPECT_TRUE(fs::exists(home / ".cursor" / "hooks.json"));
    EXPECT_TRUE(fs::exists(home / ".gemini" / "config" / "hooks.json"));

    std::string prePush = readText(root / ".git" / "hooks" / "pre-push");
    EXPECT_NE(prePush.find("Ghost: verifying final diff against"), std::string::npos);
    EXPECT_NE(prePush.find("Ghost blocked this push."), std::string::npos);
    EXPECT_NE(prePush.find("ghost verify-pr --base ${BASE_REF:-origin/main} for details."), std::string::npos);

    std::string opencode = readText(home / ".config" / "opencode" / "plugins" / "ghost.ts");
    EXPECT_NE(opencode.find("tool.execute.before"), std::string::npos);
    EXPECT_NE(opencode.find("tool.execute.after"), std::string::npos);

    std::string codex = readText(home / ".codex" / "hooks.json");
    EXPECT_NE(codex.find("\"PreToolUse\""), std::string::npos);
    EXPECT_NE(codex.find("\"PostToolUse\""), std::string::npos);
    EXPECT_NE(codex.find("\"matcher\": \".*\""), std::string::npos);
    EXPECT_EQ(codex.find("\"matcher\": \"apply_patch|Edit|Write\""), std::string::npos);
    EXPECT_NE(codex.find("--agent codex"), std::string::npos);
    EXPECT_NE(codex.find("--hook-json"), std::string::npos);
    EXPECT_EQ(codex.find("ghost-checkpoint"), std::string::npos);

    std::string claude = readText(home / ".claude" / "settings.json");
    EXPECT_NE(claude.find("\"PreToolUse\""), std::string::npos);
    EXPECT_NE(claude.find("\"PostToolUse\""), std::string::npos);
    EXPECT_NE(claude.find("Write|Edit|MultiEdit|ApplyDiff"), std::string::npos);
    EXPECT_NE(claude.find("--agent claude"), std::string::npos);
    EXPECT_NE(claude.find("--hook-json"), std::string::npos);

    std::string cursor = readText(home / ".cursor" / "hooks.json");
    EXPECT_NE(cursor.find("\"beforeFileEdit\""), std::string::npos);
    EXPECT_NE(cursor.find("do-not-keep"), std::string::npos);
    EXPECT_NE(cursor.find("\"preToolUse\""), std::string::npos);
    EXPECT_NE(cursor.find("\"postToolUse\""), std::string::npos);
    EXPECT_NE(cursor.find("--agent cursor"), std::string::npos);
    EXPECT_NE(cursor.find("\"unrelatedSetting\""), std::string::npos);
    EXPECT_NE(cursor.find("\"keep\": true"), std::string::npos);

    std::string antigravity = readText(home / ".gemini" / "config" / "hooks.json");
    EXPECT_NE(antigravity.find("\"PreToolUse\""), std::string::npos);
    EXPECT_NE(antigravity.find("\"PostToolUse\""), std::string::npos);
    EXPECT_NE(antigravity.find("--agent antigravity"), std::string::npos);
}
