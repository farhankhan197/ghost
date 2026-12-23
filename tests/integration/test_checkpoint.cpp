#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <memory>
#include <string>
#include <chrono>
#include <thread>
#include <vector>
#include "persist/db.hpp"
#include "checkpoint/codex_watch.hpp"
#include <nlohmann/json.hpp>

namespace fs = std::filesystem;

static std::string quotePath(const fs::path& path) {
    return "\"" + path.string() + "\"";
}

static std::string checkpointBin() {
// Merged binary: capture is now `ghost pre` / `ghost post`.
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

// Helper: Create a temp directory and git repo
class TempGitRepo {
public:
    std::string path;
    
    TempGitRepo() {
        auto suffix = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(rand());
        auto tmp = fs::temp_directory_path() / ("ghost-test-" + suffix);
        path = tmp.string();
        fs::create_directories(path);
        
        // Initialize git repo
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
    
    void writeFile(const std::string& filePath, const std::string& content) {
        fs::create_directories(fs::path(path) / fs::path(filePath).parent_path());
        std::ofstream f(path + "/" + filePath);
        f << content;
        f.close();
    }
    
    void addAndCommit(const std::string& msg) {
        runCommand("git add -A", path);
        runCommand("git commit -m \"" + msg + "\"", path);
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

// Placeholder for checkpoint integration tests
// These tests require the checkpoint binary to be built and accessible
// For CI/CD, we can run the actual binary via std::system()

TEST(CheckpointIntegration, TempRepoSetup) {
    TempGitRepo repo;

    repo.writeFile("main.cpp", "int main() { return 0; }\n");
    repo.addAndCommit("Initial commit");

    // Verify git repo is initialized
    EXPECT_TRUE(fs::exists(repo.path + "/.git"));

    // Verify file was committed
    std::string fullCmd = "cd \"" + repo.path + "\" && git show HEAD:main.cpp";
    std::unique_ptr<FILE, decltype(&pclose)> pipe(popen(fullCmd.c_str(), "r"), pclose);
    EXPECT_NE(pipe, nullptr);
}

TEST(CheckpointIntegration, BroadCodexHookIgnoresNonEditToolEvents) {
    TempGitRepo repo;
    int rc = 0;
    fs::path payload = fs::path(repo.path) / "bash-hook.json";
    {
        std::ofstream f(payload);
        f << R"JSON({"tool":"Bash","command":"git status"})JSON";
    }

    std::string out = runCapture(
        quotePath(checkpointBin()) + " pre --agent codex --hook-json < " + quotePath(payload),
        repo.path,
        &rc
    );

    ASSERT_EQ(rc, 0) << out;
    EXPECT_EQ(out.find("Capturing snapshot"), std::string::npos) << out;
    EXPECT_FALSE(fs::exists(fs::path(repo.path) / ".git" / "ghost"));
}

static size_t uncommittedSessionCount(const std::string& repoPath) {
    auto* db = ghost::persist::getRepoDb(repoPath);
    if (!db) return 0;
    return db->loadSessions(true).size();
}

TEST(CheckpointIntegration, DesktopEventsOnlyCaptureVerifiedEditsInTargetRepo) {
    using ghost::checkpoint::ingestCodexEvent;
    using Json = nlohmann::json;
    TempGitRepo repo;
    TempGitRepo other;
    auto root = fs::canonical(repo.path);
    fs::create_directories(root / ".git/ghost");
    repo.writeFile("ghost.yml", "ignore:\n  - generated.txt\n");
    repo.writeFile("generated.txt", "ignored");
    repo.writeFile("tracked.txt", "human\nfirst\nmiddle\nsecond\n");
    repo.writeFile("new.txt", "new");
    other.writeFile("outside.txt", "outside");
    auto diff = "@@ -1,1 +1,2 @@\n human\n+first\n@@ -3 +4 @@\n-old\n+second\n";
    Json changes;
    changes[(root / "tracked.txt").string()] = {{"type","update"}, {"unified_diff",diff}};
    changes[(root / "new.txt").string()] = {{"type","add"}, {"content","new"}};
    changes[(root / "generated.txt").string()] = {{"type","add"}, {"content","ignored"}};
    changes[(fs::path(other.path) / "outside.txt").string()] = {{"type","add"}, {"content","outside"}};
    auto event = [&](const char* status) {
        Json item = {{"type","FileChange"}, {"status",status}, {"changes",changes}};
        Json payload = {{"type","item_completed"}, {"item",item}};
        return Json{{"type","event_msg"}, {"payload",payload}}.dump();
    };
    EXPECT_EQ(ingestCodexEvent(root.string(), event("failed")), 0);
    EXPECT_EQ(ingestCodexEvent(root.string(), "{FileChange"), 0);
    EXPECT_EQ(ingestCodexEvent(root.string(), event("completed")), 2);
    EXPECT_EQ(ingestCodexEvent(root.string(), event("completed")), 0);
    auto* db = ghost::persist::getRepoDb(root.string());
    ASSERT_NE(db, nullptr);
    auto sessions = db->loadSessions(true);
    ASSERT_EQ(sessions.size(), 2u);
    int total = 0;
    for (const auto& s : sessions) {
        EXPECT_EQ(s.agent, "codex");
        total += s.additions;
        auto entry = Json::parse(s.json_data).at("entries").at(0);
        if (entry.at("file_path") == "tracked.txt") EXPECT_EQ(entry.at("ranges"), "2,4");
        else EXPECT_EQ(entry.at("file_path"), "new.txt");
    }
    EXPECT_EQ(total, 3);
    for (const auto& session : sessions) ASSERT_TRUE(db->markSessionCommitted(session.id));
    ASSERT_TRUE(db->loadSessions(true).empty());
    repo.writeFile("tracked.txt", "human\nchanged\nmiddle\nsecond\n");
    repo.writeFile("new.txt", "edited by hand");
    EXPECT_EQ(ingestCodexEvent(root.string(), event("completed")), 0);
    EXPECT_TRUE(db->loadSessions(true).empty());
    ghost::persist::closeRepoDb(root.string());
}

TEST(CheckpointIntegration, CodexPatchFromParentRoutesOnlyNamedFilesToSiblingRepos) {
    TempGitRepo first;
    TempGitRepo second;
    first.writeFile("one.txt", "before\n");
    first.addAndCommit("base");
    auto parent = fs::path(first.path).parent_path();
    auto folder = fs::path(first.path).filename().generic_string();
    auto payload = fs::path(first.path) / ".git/event.json";
    std::ofstream(payload) << R"({"tool_name":"apply_patch","tool_use_id":"call1","cwd":")"
        << parent.generic_string() << R"(","tool_input":{"command":"*** Begin Patch\n*** Update File: )"
        << folder << R"(/one.txt\n@@\n-before\n+after\n*** Add File: )"
        << folder << R"(/sub/two words.txt\n+two\n*** Add File: )"
        << (fs::path(second.path) / "three.txt").generic_string()
        << R"(\n+three\n*** End Patch\n"}})";
    auto invoke = [&](const std::string& phase) {
        int rc = -1;
        auto out = runCapture(quotePath(checkpointBin()) + " " + phase +
            " --agent codex --hook-json < " + quotePath(payload), parent.string(), &rc);
        EXPECT_EQ(rc, 0) << out;
    };
    invoke("pre");
    first.writeFile("one.txt", "after\n");
    first.writeFile("sub/two words.txt", "two\n");
    first.writeFile("human.txt", "unrelated\n");
    second.writeFile("three.txt", "three\n");
    invoke("post");
    for (auto* repo : {&first, &second}) {
        auto* db = ghost::persist::getRepoDb(repo->path);
        ASSERT_NE(db, nullptr);
        auto rows = db->loadSessions(true);
        EXPECT_EQ(rows.size(), repo == &first ? 2u : 1u);
        for (const auto& row : rows) {
            EXPECT_EQ(row.agent, "codex");
            EXPECT_EQ(row.additions, 1);
            EXPECT_EQ(row.json_data.find("human.txt"), std::string::npos);
        }
        EXPECT_TRUE(db->loadCheckpoints().empty());
        ghost::persist::closeRepoDb(repo->path);
    }
}

TEST(CheckpointIntegration, OverlappingCallsAndRetriesOnOneFile) {
    TempGitRepo repo;
    repo.writeFile("shared.txt", "base\n");
    repo.addAndCommit("base");
    auto invoke = [&](const std::string& phase, const std::string& id) {
        int rc = -1;
        auto out = runCapture(quotePath(checkpointBin()) + " " + phase +
            " --agent codex --file shared.txt --call-id " + id, repo.path, &rc);
        EXPECT_EQ(rc, 0) << out;
    };
    invoke("pre", "first");
    repo.writeFile("shared.txt", "first\n");
    invoke("pre", "first");
    invoke("pre", "second");
    repo.writeFile("shared.txt", "second\n");
    invoke("post", "second");
    invoke("post", "first");
    EXPECT_EQ(uncommittedSessionCount(repo.path), 2u);
    invoke("pre", "noop");
    invoke("post", "noop");
    EXPECT_EQ(uncommittedSessionCount(repo.path), 2u);
    ghost::persist::closeRepoDb(repo.path);
}

TEST(CheckpointIntegration, PostWithoutCheckpointRequiresExplicitOptIn) {
    TempGitRepo repo;
    repo.writeFile("work.txt", "committed\n");
    repo.addAndCommit("base");
    repo.writeFile("work.txt", "uncommitted human edit\n");

    int rc = 0;
    std::string out = runCapture(
        quotePath(checkpointBin()) + " post --agent codex --model m --file work.txt",
        repo.path, &rc);
    // No checkpoint exists: attributing the dirty tree would misattribute
    // human work, so post must refuse without the explicit flag.
    EXPECT_NE(rc, 0) << out;
    EXPECT_EQ(uncommittedSessionCount(repo.path), 0u);

    out = runCapture(
        quotePath(checkpointBin()) + " post --agent codex --model m --file work.txt --allow-standalone",
        repo.path, &rc);
    EXPECT_EQ(rc, 0) << out;
    EXPECT_EQ(uncommittedSessionCount(repo.path), 1u);
    ghost::persist::closeRepoDb(repo.path);
}

TEST(CheckpointIntegration, IdenticalRepeatPostIsIgnoredRegardlessOfTiming) {
    TempGitRepo repo;
    repo.writeFile("dup.txt", "v1\n");
    repo.addAndCommit("base");

    auto cycle = [&](const std::string& line) {
        int rc = 0;
        runCapture(quotePath(checkpointBin()) + " pre --agent codex --file dup.txt", repo.path, &rc);
        EXPECT_EQ(rc, 0);
        repo.writeFile("dup.txt", line);
        return runCapture(quotePath(checkpointBin()) + " post --agent codex --model m --file dup.txt", repo.path, &rc);
    };

    std::string out = cycle("same edit\n");
    EXPECT_NE(out.find("Session recorded"), std::string::npos) << out;
    EXPECT_EQ(uncommittedSessionCount(repo.path), 1u);

    // Revert and re-apply the identical edit after the old 5s dedup window:
    // content-identical sessions describe the same edit and must not double
    // count, no matter how much wall-clock time has passed.
    runCapture("git checkout -- dup.txt", repo.path);
    std::this_thread::sleep_for(std::chrono::seconds(6));

    out = cycle("same edit\n");
    EXPECT_NE(out.find("Duplicate session ignored"), std::string::npos) << out;
    EXPECT_EQ(uncommittedSessionCount(repo.path), 1u);
    ghost::persist::closeRepoDb(repo.path);
}

TEST(CheckpointIntegration, BanishedPathsAreSkippedByPreAndPost) {
    TempGitRepo repo;
    repo.writeFile("ghost.yml", "version: 1\nthreshold: 80\nignore:\n  - \"gen.txt\"\n");
    repo.writeFile("gen.txt", "generated v1\n");
    repo.writeFile("src.txt", "src v1\n");
    repo.addAndCommit("base");

    int rc = 0;
    std::string out = runCapture(
        quotePath(checkpointBin()) + " pre --agent codex --file gen.txt",
        repo.path, &rc);
    EXPECT_EQ(rc, 0) << out;
    EXPECT_NE(out.find("Skipped banished"), std::string::npos) << out;

    // No checkpoint was recorded for the banished path, so post has nothing
    // valid to diff: it must not fall back to attributing the dirty tree.
    repo.writeFile("gen.txt", "generated v2\n");
    out = runCapture(
        quotePath(checkpointBin()) + " post --agent codex --model m --file gen.txt",
        repo.path, &rc);
    EXPECT_NE(rc, 0) << out;
    EXPECT_EQ(uncommittedSessionCount(repo.path), 0u);
    ghost::persist::closeRepoDb(repo.path);
}
