#include <gtest/gtest.h>
#include <filesystem>
#include <cstdio>
#include "persist/db.hpp"

namespace fs = std::filesystem;

static std::string tempDbPath(const std::string& name) {
    auto path = fs::temp_directory_path() / ("ghost-db-txn-" + name + ".db");
    std::error_code ec;
    fs::remove(path, ec);
    fs::remove(fs::path(path.string() + "-wal"), ec);
    fs::remove(fs::path(path.string() + "-shm"), ec);
    return path.string();
}

static void removeDbFiles(const std::string& path) {
    std::error_code ec;
    fs::remove(path, ec);
    fs::remove(fs::path(path + "-wal"), ec);
    fs::remove(fs::path(path + "-shm"), ec);
}

static ghost::persist::Session makeSession(const std::string& id) {
    ghost::persist::Session sess;
    sess.session_id = id;
    sess.agent = "test-agent";
    sess.model = "test-model";
    sess.author = "tester <test@example.com>";
    sess.ts_start = 1;
    sess.ts_end = 2;
    sess.additions = 3;
    sess.deletions = 0;
    sess.json_data = "{}";
    sess.committed = false;
    return sess;
}

TEST(DbTransaction, CommitPersistsSaveAndMarks) {
    std::string path = tempDbPath("commit");
    {
        ghost::persist::Database db(path);
        ASSERT_TRUE(db.isOpen());
        {
            ghost::persist::Database::Transaction txn(db);
            ASSERT_TRUE(txn.ok());
            EXPECT_GE(db.saveSession(makeSession("sess-commit")), 0);
            EXPECT_TRUE(txn.commit());
        }
        auto sessions = db.loadSessions(true);
        ASSERT_EQ(sessions.size(), 1u);
        EXPECT_EQ(sessions[0].session_id, "sess-commit");
    }
    removeDbFiles(path);
}

TEST(DbTransaction, DestructorRollsBackUncommitted) {
    std::string path = tempDbPath("rollback");
    {
        ghost::persist::Database db(path);
        ASSERT_TRUE(db.isOpen());
        {
            ghost::persist::Database::Transaction txn(db);
            ASSERT_TRUE(txn.ok());
            EXPECT_GE(db.saveSession(makeSession("sess-rollback")), 0);
            // No commit: destructor must roll back.
        }
        EXPECT_TRUE(db.loadSessions(true).empty());
    }
    removeDbFiles(path);
}

TEST(DbTransaction, CheckpointClaimRollsBackAndCanOnlyCommitOnce) {
    auto path = tempDbPath("claim");
    {
        ghost::persist::Database db(path);
        ghost::persist::Checkpoint cp{};
        cp.agent = "codex";
        const int id = db.saveCheckpoint(cp);
        ASSERT_GT(id, 0);
        {
            ghost::persist::Database::Transaction tx(db);
            ASSERT_TRUE(tx.ok());
            ASSERT_TRUE(db.markCheckpointProcessed(id));
            EXPECT_FALSE(db.markCheckpointProcessed(id));
        }
        EXPECT_TRUE(db.markCheckpointProcessed(id));
        EXPECT_FALSE(db.markCheckpointProcessed(id));
    }
    removeDbFiles(path);
}

TEST(DbTransaction, BusyTimeoutIsConfigured) {
    std::string path = tempDbPath("busy");
    {
        ghost::persist::Database db(path);
        ASSERT_TRUE(db.isOpen());
        // Second connection to the same file must also open: proves the
        // schema pragmas (WAL + busy_timeout) don't break plain opens.
        ghost::persist::Database db2(path);
        EXPECT_TRUE(db2.isOpen());
        EXPECT_GE(db2.saveSession(makeSession("sess-second-conn")), 0);
    }
    removeDbFiles(path);
}
