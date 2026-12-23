#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <memory>
#include <string>
#include <chrono>
#include <vector>
#include <thread>
#include <future>
#include <utility>
#include "persist/db.hpp"

namespace fs = std::filesystem;

// Concurrent agent hooks hit one ghost.db from separate OS processes.
// This mirrors N agents editing different files at the same time: N
// parallel `ghost pre` invocations, N file edits, then N parallel
// `ghost post` invocations. All N sessions must land (WAL + busy_timeout
// + atomic save), none lost to SQLITE_BUSY.

static std::string quotePath(const fs::path& path) {
    return "\"" + path.string() + "\"";
}

static std::string ghostBinConcurrency() {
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

class ConcurrencyRepo {
public:
    std::string path;

    ConcurrencyRepo() {
        auto suffix = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(rand());
        auto tmp = fs::temp_directory_path() / ("ghost-concurrency-" + suffix);
        path = tmp.string();
        fs::create_directories(path);
        runCapture("git init", path);
        runCapture("git config user.name \"Test User\"", path);
        runCapture("git config user.email \"test@test.com\"", path);
    }

    ~ConcurrencyRepo() {
        ghost::persist::closeRepoDb(path);
        if (fs::exists(path)) {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    }

    void writeFile(const std::string& filePath, const std::string& content) {
        fs::create_directories(fs::path(path) / fs::path(filePath).parent_path());
        std::ofstream f(path + "/" + filePath, std::ios::app);
        f << content;
        f.close();
    }
};

TEST(ConcurrencyCli, ParallelPrePostRecordAllSessions) {
    ConcurrencyRepo repo;
    const int workers = 8;

    for (int i = 0; i < workers; ++i) {
        repo.writeFile("file" + std::to_string(i) + ".txt", "base\n");
    }
    runCapture("git add -A", repo.path);
    runCapture("git commit -m init", repo.path);

    auto hookCycle = [&](int i) -> std::pair<int, std::string> {
        int rc = 0;
        std::string file = "file" + std::to_string(i) + ".txt";
        std::string agent = "agent" + std::to_string(i);
        runCapture(quotePath(ghostBinConcurrency()) + " pre --agent " + agent + " --file " + file, repo.path, &rc);
        if (rc != 0) return {rc, "pre failed"};
        {
            std::ofstream f(repo.path + "/" + file, std::ios::app);
            f << "agent edit " << i << "\n";
        }
        std::string out = runCapture(quotePath(ghostBinConcurrency()) + " post --agent " + agent + " --model m" + std::to_string(i) + " --file " + file, repo.path, &rc);
        return {rc, out};
    };

    std::vector<std::future<std::pair<int, std::string>>> futures;
    for (int i = 0; i < workers; ++i) {
        futures.push_back(std::async(std::launch::async, hookCycle, i));
    }
    for (auto& f : futures) {
        auto [rc, out] = f.get();
        EXPECT_EQ(rc, 0) << out;
    }

    auto* db = ghost::persist::getRepoDb(repo.path);
    ASSERT_NE(db, nullptr);
    auto sessions = db->loadSessions(true);
    EXPECT_EQ(sessions.size(), static_cast<size_t>(workers));
    for (const auto& s : sessions) {
        EXPECT_GT(s.additions, 0);
    }
}
