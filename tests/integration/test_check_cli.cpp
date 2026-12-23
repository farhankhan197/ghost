#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <memory>
#include <string>
#include <chrono>
#include <vector>
#include "test_command.hpp"
#include "persist/db.hpp"

namespace fs = std::filesystem;

static std::string runCapture(const std::string& cmd, const std::string& cwd, int* exitCode = nullptr) {
    std::string fullCmd = "cd \"" + cwd + "\" && " + cmd + " 2>&1";
    FILE* pipe = popen(fullCmd.c_str(), "r");
    std::string result;
    if (pipe) {
        char buffer[512];
        while (fgets(buffer, sizeof(buffer), pipe)) result += buffer;
        int rc = pclose(pipe);
        if (exitCode) *exitCode = rc;
    } else if (exitCode) {
        *exitCode = -1;
    }
    return result;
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

class CheckRepo {
public:
    std::string path;

    CheckRepo() {
        auto suffix = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(rand());
        path = (fs::temp_directory_path() / ("ghost-check-test-" + suffix)).string();
        fs::create_directories(path);
        runCapture("git init", path);
        runCapture("git config user.name \"Check User\"", path);
        runCapture("git config user.email \"check@example.com\"", path);
        write("ghost.yml", "threshold: 100\nrequired: false\non_exceed: warn\n");
        commit("Initial policy");
    }

    ~CheckRepo() {
        std::error_code ec;
        ghost::persist::closeRepoDb(path);
        fs::remove_all(path, ec);
    }

    void write(const std::string& rel, const std::string& content) {
        fs::path p = fs::path(path) / rel;
        fs::create_directories(p.parent_path());
        std::ofstream out(p);
        out << content;
    }

    void commit(const std::string& message) {
        runCapture("git add -A", path);
        runCapture("git commit -m \"" + message + "\"", path);
    }

    void writeSession(const std::string& ranges) {
        fs::create_directories(fs::path(path) / ".git" / "ghost");
        auto* db = ghost::persist::getRepoDb(path);
        ASSERT_NE(db, nullptr);

        ghost::persist::Session sess;
        sess.session_id = "sess_check";
        sess.agent = "opencode";
        sess.model = "test-model";
        sess.author = "Check User <check@example.com>";
        sess.ts_start = 1;
        sess.ts_end = 2;
        sess.additions = 99;
        sess.deletions = 0;
        sess.json_data = "{\"session_id\":\"sess_check\",\"agent\":\"opencode\",\"model\":\"test-model\",\"author\":\"Check User <check@example.com>\",\"ts_start\":1,\"ts_end\":2,\"additions\":99,\"deletions\":0,\"entries\":[{\"file_path\":\"src/app.txt\",\"ranges\":\"" + ranges + "\"}]}";
        sess.committed = false;
        ASSERT_GT(db->saveSession(sess), 0);
    }

    void writeSessionForPath(const std::string& filePath, const std::string& ranges) {
        fs::create_directories(fs::path(path) / ".git" / "ghost");
        auto* db = ghost::persist::getRepoDb(path);
        ASSERT_NE(db, nullptr);

        std::string jsonPath = filePath;
        for (char& c : jsonPath) {
            if (c == '\\') c = '/';
        }

        ghost::persist::Session sess;
        sess.session_id = "sess_external";
        sess.agent = "opencode";
        sess.model = "test-model";
        sess.author = "Check User <check@example.com>";
        sess.ts_start = 1;
        sess.ts_end = 2;
        sess.additions = 99;
        sess.deletions = 0;
        sess.json_data = "{\"session_id\":\"sess_external\",\"agent\":\"opencode\",\"model\":\"test-model\",\"author\":\"Check User <check@example.com>\",\"ts_start\":1,\"ts_end\":2,\"additions\":99,\"deletions\":0,\"entries\":[{\"file_path\":\"" + jsonPath + "\",\"ranges\":\"" + ranges + "\"}]}";
        sess.committed = false;
        ASSERT_GT(db->saveSession(sess), 0);
    }
};

TEST(CheckCli, PastAiWorkDoesNotLabelNewHumanAdditions) {
    CheckRepo repo;
    repo.write("src/app.txt", "AI\n");
    repo.writeSession("1");
    repo.commit("captured work");
    int rc = 0;
    auto out = runCapture("\"" + ghostBin() + "\" post-commit", repo.path, &rc);
    ASSERT_EQ(rc, 0) << out;
    runCapture("git notes --ref=ghost show HEAD", repo.path, &rc);
    ASSERT_EQ(rc, 0);
    repo.write("src/app.txt", "AI\nhuman\n");
    runCapture("git add src/app.txt", repo.path);
    out = runCapture("\"" + ghostBin() + "\" check --json", repo.path, &rc);
    EXPECT_EQ(rc, 0) << out;
    EXPECT_NE(out.find("\"predicted_ai_additions\": 0"), std::string::npos) << out;
}

TEST(CheckCli, ZeroThresholdBlocksCapturedAdditions) {
    CheckRepo repo;
    repo.write("ghost.yml", "threshold: 0\non_exceed: block\n");
    repo.write("src/app.txt", "AI\n");
    repo.writeSession("1");
    runCapture("git add src/app.txt", repo.path);
    auto result = ghost::test::run(repo.path, ghostBin(), {"check", "--json"});
    auto out = ghost::test::output(result);
    EXPECT_EQ(result.exitCode, 2) << out;
    EXPECT_NE(out.find("\"would_pass\": false"), std::string::npos) << out;
}

TEST(CheckCli, UnreadableDatabaseDoesNotProducePassingVerdict) {
    CheckRepo repo;
    repo.write(".git/ghost/ghost.db", "invalid database contents");
    repo.write("src/app.txt", "one\n");
    runCapture("git add src/app.txt", repo.path);
    auto result = ghost::test::run(repo.path, ghostBin(), {"check", "--json"});
    auto out = ghost::test::output(result);
    EXPECT_EQ(result.exitCode, 1) << out;
    EXPECT_NE(out.find("Cannot read pending attribution"), std::string::npos) << out;
}

TEST(CheckCli, PredictsOnlyOverlappingStagedSessionRanges) {
    CheckRepo repo;
    repo.write("src/app.txt", "one\ntwo\nthree\n");
    repo.commit("Base file");

    repo.writeSession("4");
    repo.write("src/app.txt", "one\ntwo\nthree\nfour\nfive\n");
    runCapture("git add src/app.txt", repo.path);

    int rc = 0;
    std::string out = runCapture("\"" + ghostBin() + "\" check --json", repo.path, &rc);

    EXPECT_EQ(rc, 0);
    EXPECT_NE(out.find("\"total_additions\": 2"), std::string::npos);
    EXPECT_NE(out.find("\"predicted_ai_additions\": 1"), std::string::npos);
}

TEST(CheckCli, NoStagedOutputIsShortAndActionOriented) {
    CheckRepo repo;

    auto result = ghost::test::run(repo.path, ghostBin(), {"check"});
    std::string out = ghost::test::output(result);

    EXPECT_EQ(result.exitCode, 0) << out;
    EXPECT_NE(out.find("No staged changes"), std::string::npos);
    EXPECT_NE(out.find("Run git add <files>, then ghost check."), std::string::npos);
    EXPECT_EQ(out.find("Summary"), std::string::npos);
    EXPECT_EQ(out.find("Policy"), std::string::npos);
    EXPECT_EQ(out.find("Use 'ghost status'"), std::string::npos);
}

TEST(CheckCli, StagedOutputStartsWithVerdictAndThreshold) {
    CheckRepo repo;
    repo.write("src/app.txt", "one\ntwo\nthree\n");
    repo.commit("Base file");

    repo.writeSession("4");
    repo.write("src/app.txt", "one\ntwo\nthree\nfour\n");
    auto add = ghost::test::git(repo.path, {"add", "src/app.txt"});
    ASSERT_EQ(add.exitCode, 0) << ghost::test::output(add);

    auto result = ghost::test::run(repo.path, ghostBin(), {"check"});
    std::string out = ghost::test::output(result);

    EXPECT_EQ(result.exitCode, 0) << out;
    EXPECT_NE(out.find("WOULD PASS"), std::string::npos);
    EXPECT_NE(out.find("staged additions"), std::string::npos);
    EXPECT_NE(out.find("threshold 100% warn"), std::string::npos);
    EXPECT_NE(out.find("Files"), std::string::npos);
    EXPECT_NE(out.find("Basis"), std::string::npos);
    EXPECT_EQ(out.find("Summary"), std::string::npos);
    EXPECT_EQ(out.find("\n  Policy"), std::string::npos);
}

TEST(CheckCli, DoesNotPredictAiForNonOverlappingSessionRanges) {
    CheckRepo repo;
    repo.write("src/app.txt", "one\ntwo\nthree\n");
    repo.commit("Base file");

    repo.writeSession("1-3");
    repo.write("src/app.txt", "one\ntwo\nthree\nfour\nfive\n");
    runCapture("git add src/app.txt", repo.path);

    int rc = 0;
    std::string out = runCapture("\"" + ghostBin() + "\" check --json", repo.path, &rc);

    EXPECT_EQ(rc, 0);
    EXPECT_NE(out.find("\"total_additions\": 2"), std::string::npos);
    EXPECT_NE(out.find("\"predicted_ai_additions\": 0"), std::string::npos);
}

TEST(CheckCli, IgnoresCapturedSessionOutsideCurrentRepo) {
    CheckRepo repo;
    repo.write("src/app.txt", "one\ntwo\nthree\n");
    repo.commit("Base file");

    fs::path external = fs::temp_directory_path() / "ghost-other-repo" / "src" / "app.txt";
    repo.writeSessionForPath(external.string(), "4");
    repo.write("src/app.txt", "one\ntwo\nthree\nfour\n");
    runCapture("git add src/app.txt", repo.path);

    int rc = 0;
    std::string out = runCapture("\"" + ghostBin() + "\" check --json", repo.path, &rc);

    EXPECT_EQ(rc, 0);
    EXPECT_NE(out.find("\"uncommitted_sessions\": 0"), std::string::npos);
    EXPECT_NE(out.find("\"predicted_ai_additions\": 0"), std::string::npos);
}
