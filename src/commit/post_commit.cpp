#include "post_commit.hpp"
#include "writer.hpp"
#include "verified_writer.hpp"
#include "line_range.hpp"
#include "reader.hpp"
#include "notes.hpp"
#include "repo.hpp"
#include "diff.hpp"
#include "path.hpp"
#include "git/command.hpp"
#include "util/signature.hpp"
#include "note_index.hpp"
#include "persist/db.hpp"
#include "config/ghost_config.hpp"
#include "checkpoint/session_json.hpp"
#include "signing/ssh_signing.hpp"
#include <fstream>
#include <filesystem>
#include <sstream>
#include <vector>
#include <map>
#include <set>
#include <ctime>
#include <iostream>
#include <algorithm>

namespace ghost {
namespace commit {

static std::set<std::string> getCommitChangedFiles(const std::string& repoRoot, const std::string& commitSha) {
    std::string output = git::Command::capture(repoRoot, {"diff-tree", "--root", "--no-commit-id", "-r", "--name-only", commitSha, "--", "."});
    std::set<std::string> files;
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty()) files.insert(line);
    }
    return files;
}

struct ParsedSession {
    std::string session_id;
    std::string edit_hash;
    std::string agent;
    std::string model;
    std::string author;
    time_t ts_start;
    time_t ts_end;
    int additions;
    int deletions;
    std::vector<std::pair<std::string, std::string>> entries;
    int db_id;
    bool has_db_source;
    bool valid;
};

static std::string sessionFingerprint(const ParsedSession& session, const std::string& repoRoot) {
    checkpoint::CapturedSession captured;
    captured.edit_hash = session.edit_hash;
    captured.session_id = session.session_id;
    captured.agent = session.agent;
    captured.model = session.model;
    captured.author = session.author;
    captured.ts_start = session.ts_start;
    captured.ts_end = session.ts_end;
    captured.additions = session.additions;
    captured.deletions = session.deletions;
    for (const auto& [file, ranges] : session.entries) {
        captured.entries.push_back({file, ranges});
    }
    return checkpoint::SessionJson::fingerprint(captured, repoRoot);
}

static int countSessionAdditions(const ParsedSession& session) {
    int additions = 0;
    for (const auto& entry : session.entries) {
        try {
            additions += static_cast<int>(note::LineRangeSet::parse(entry.second).lineCount());
        } catch (...) {}
    }
    return additions;
}

static std::string serializeSessionJson(const ParsedSession& session) {
    checkpoint::CapturedSession captured;
    captured.edit_hash = session.edit_hash;
    captured.db_id = session.db_id;
    captured.session_id = session.session_id;
    captured.agent = session.agent;
    captured.model = session.model;
    captured.author = session.author;
    captured.ts_start = session.ts_start;
    captured.ts_end = session.ts_end;
    captured.additions = countSessionAdditions(session);
    captured.deletions = session.deletions;
    for (const auto& [file, ranges] : session.entries) {
        captured.entries.push_back({file, ranges});
    }
    return checkpoint::SessionJson::write(captured);
}

static std::string getGitAuthor(const std::string& repoRoot) {
    std::string name = git::Command::capture(repoRoot, {"config", "user.name"});
    std::string email = git::Command::capture(repoRoot, {"config", "user.email"});
    while (!name.empty() && (name.back() == '\n' || name.back() == '\r')) name.pop_back();
    while (!email.empty() && (email.back() == '\n' || email.back() == '\r')) email.pop_back();
    if (!name.empty() && !email.empty()) return name + " <" + email + ">";
    return "unknown";
}

static std::string getGitEmail(const std::string& repoRoot) {
    std::string email = git::Command::capture(repoRoot, {"config", "user.email"});
    while (!email.empty() && (email.back() == '\n' || email.back() == '\r')) email.pop_back();
    return email;
}

static bool writeNoteSignature(
    const std::string& repoRoot,
    const std::string& commitSha,
    const std::string& ghostNote,
    const std::string& verifiedNote
) {
    std::string signer = getGitEmail(repoRoot);
    std::string ghostDigest = ghostNote.empty() ? "absent" : util::hashText(repoRoot, ghostNote);
    std::string verifiedDigest = verifiedNote.empty() ? "absent" : util::hashText(repoRoot, verifiedNote);
    if (ghostDigest.empty() || verifiedDigest.empty()) return false;
    auto cfg = config::GhostConfigReader::load(repoRoot);
    long long ts = static_cast<long long>(std::time(nullptr));

    std::ostringstream sig;
    if (signing::hasTrustedSigners(cfg)) {
        std::string signerPrincipal = signer.empty() ? "unknown" : signer;
        std::string payload = signing::canonicalNotePayload(commitSha, ghostDigest, verifiedDigest, signerPrincipal, ts);
        auto signedPayload = signing::signPayload(repoRoot, "ghost-notes", payload, cfg);
        if (signedPayload.ok) {
            sig << "schema: ghost-note-signature/2\n";
            sig << "commit: " << commitSha << "\n";
            sig << "ghost_digest: " << ghostDigest << "\n";
            sig << "verified_digest: " << verifiedDigest << "\n";
            sig << "signer: " << signedPayload.signer << "\n";
            sig << "ts: " << ts << "\n";
            sig << "namespace: ghost-notes\n";
            sig << "key_fingerprint: " << signedPayload.key_fingerprint << "\n";
            sig << "payload_b64: " << signedPayload.payload_b64 << "\n";
            sig << "signature_b64: " << signedPayload.signature_b64 << "\n";
            return git::Notes::write(repoRoot, "refs/notes/ghost-signatures", commitSha, sig.str());
        }
    }
    sig << "schema: ghost-note-signature/1\n";
    sig << "commit: " << commitSha << "\n";
    sig << "ghost_digest: " << ghostDigest << "\n";
    sig << "verified_digest: " << verifiedDigest << "\n";
    sig << "signer: " << (signer.empty() ? "unknown" : signer) << "\n";
    sig << "ts: " << ts << "\n";
    return git::Notes::write(repoRoot, "refs/notes/ghost-signatures", commitSha, sig.str());
}

static std::string writeVerifiedNote(const std::string& repoRoot, const std::string& commitSha, int sessionCount) {
    note::VerifiedNote vnote;
    vnote.schema = "ghost-verified/1.0.0";
    vnote.ghost_version = GHOST_VERSION;
    vnote.commit = commitSha;
    vnote.ts = std::time(nullptr);
    vnote.author = getGitAuthor(repoRoot);
    vnote.sessions = sessionCount;

    std::string content = note::VerifiedWriter::write(vnote);
    if (!git::Notes::write(repoRoot, "refs/notes/ghost-verified", commitSha, content)) return {};
    return content;
}

static int ghostNoteSessionCount(const std::string& rawNote) {
    if (rawNote.empty()) return 0;
    auto parsed = note::NoteReader::parse(rawNote);
    if (!parsed.success) return 0;
    return static_cast<int>(parsed.sessions.size());
}

int PostCommit::run(const std::string& repoRoot, const std::string& commitSha) {
    std::vector<ParsedSession> sessions;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(repoRoot) / ".git" / "ghost", ec);
    auto* db = persist::getRepoDb(repoRoot);
    if (ec || !db) {
        std::cerr << "Could not open Ghost's attribution database. Run ghost post-commit again after repair.\n";
        return 1;
    }
    auto databaseError = [&]() {
        std::cerr << "Could not finalize attribution: " << db->lastError() << "\n";
        return 1;
    };
    {
        std::vector<persist::Session> dbSessions;
        if (!db->loadSessionsChecked(dbSessions)) return databaseError();
        for (const auto& s : dbSessions) {
            ParsedSession parsed;
            parsed.session_id = s.session_id;
            parsed.agent = s.agent;
            parsed.model = s.model;
            parsed.author = s.author;
            parsed.ts_start = s.ts_start;
            parsed.ts_end = s.ts_end;
            parsed.additions = s.additions;
            parsed.deletions = s.deletions;
            parsed.db_id = s.id;
            parsed.has_db_source = true;
            parsed.valid = true;

            auto captured = checkpoint::SessionJson::parse(s.json_data);
            if (captured) {
                parsed.edit_hash = captured->edit_hash;
                for (const auto& entry : captured->entries) {
                    parsed.entries.push_back({entry.file_path, entry.ranges});
                }
            }
            sessions.push_back(parsed);
        }

        // Also load recovery sessions (from reset --soft, etc.)
        auto recovery = db->loadRecoverySessions();
        for (const auto& [recSid, recJson] : recovery) {
            ParsedSession parsed;
            parsed.session_id = recSid; // use commit SHA as session ID for recovery
            parsed.agent = "recovery";
            parsed.model = "unknown";
            parsed.author = getGitAuthor(repoRoot);
            parsed.ts_start = std::time(nullptr);
            parsed.ts_end = std::time(nullptr);
            parsed.additions = 0;
            parsed.deletions = 0;
            parsed.db_id = -1;
            parsed.has_db_source = false;
            parsed.valid = true;

            // Parse entries from recovery note JSON
            // Recovery sessions store raw note content; extract entries
            size_t sep = recJson.find("---");
            if (sep != std::string::npos) {
                std::string top = recJson.substr(0, sep);
                std::istringstream tstream(top);
                std::string line;
                std::string currentFile;
                while (std::getline(tstream, line)) {
                    if (line.empty()) continue;
                    if (line[0] != ' ') {
                        currentFile = line;
                    } else {
                        std::string trimmed = line.substr(2);
                        size_t sp = trimmed.find(' ');
                        if (sp == std::string::npos) continue;
                        std::string sid = trimmed.substr(0, sp);
                        std::string rangesStr = trimmed.substr(sp + 1);
                        parsed.entries.push_back({currentFile, rangesStr});
                    }
                }
            }
            if (!parsed.entries.empty()) {
                sessions.push_back(parsed);
            }
        }
    }

    std::map<std::string, ParsedSession> mergedById;
    std::vector<std::string> sessionOrder;
    for (const auto& session : sessions) {
        if (session.session_id.empty()) continue;
        auto it = mergedById.find(session.session_id);
        if (it == mergedById.end()) {
            mergedById[session.session_id] = session;
            sessionOrder.push_back(session.session_id);
            continue;
        }
        if (session.has_db_source) {
            it->second.db_id = session.db_id;
            it->second.has_db_source = true;
        }
    }

    std::vector<ParsedSession> uniqueSessions;
    std::vector<ParsedSession> duplicateSessions;
    std::set<std::string> seenFingerprints;
    std::map<std::string, std::string> fingerprintOwners;
    for (const auto& sessionId : sessionOrder) {
        auto found = mergedById.find(sessionId);
        if (found == mergedById.end()) continue;
        const auto& session = found->second;
        std::string fingerprint = sessionFingerprint(session, repoRoot);
        if (!fingerprint.empty() && !seenFingerprints.insert(fingerprint).second) {
            duplicateSessions.push_back(session);
            continue;
        }
        if (!fingerprint.empty()) {
            fingerprintOwners[fingerprint] = session.session_id;
        }

        uniqueSessions.push_back(session);
    }
    sessions = std::move(uniqueSessions);

    int sessionCount = static_cast<int>(sessions.size());

    std::set<std::string> commitFiles = getCommitChangedFiles(repoRoot, commitSha);
    git::DiffRanges commitRanges = git::Diff::getCommitRanges(repoRoot, commitSha);
    std::map<std::string, std::map<std::string, note::LineRangeSet>> consumedRanges;
    bool ghostNoteWritten = false;
    std::string writtenGhostNote;

    if (sessionCount > 0) {
        std::map<std::pair<std::string, std::string>, note::LineRangeSet> entryRanges;
        std::map<std::string, note::Session> allSessions;
        std::set<std::string> usedSessionIds;

        for (const auto& s : sessions) {
            note::Session sess;
            sess.session_id = s.session_id;
            sess.agent = s.agent;
            sess.model = s.model;
            sess.author = s.author;
            sess.ts_start = s.ts_start;
            sess.ts_end = s.ts_end;
            sess.additions = s.additions;
            sess.deletions = s.deletions;
            allSessions[s.session_id] = sess;

            for (const auto& e : s.entries) {
                std::string entryPath = git::Path::normalizeRepoPathOrEmpty(e.first, repoRoot);
                if (commitFiles.find(entryPath) == commitFiles.end()) continue;
                // A deletion has no added ranges. It must never claim an
                // unrelated addition to the same file on a later commit.
                if (e.second.empty() && s.deletions > 0) {
                    if (commitRanges.deleted.count(entryPath)) consumedRanges[s.session_id][entryPath] = {};
                    continue;
                }
                auto commitRangeIt = commitRanges.added.find(entryPath);
                if (commitRangeIt == commitRanges.added.end() || commitRangeIt->second.empty()) continue;

                note::LineRangeSet sessionRanges;
                try {
                    sessionRanges = e.second.empty()
                        ? commitRangeIt->second
                        : note::LineRangeSet::parse(e.second).intersect(commitRangeIt->second);
                } catch (...) {
                    continue;
                }
                if (sessionRanges.empty()) continue;

                auto key = std::make_pair(entryPath, s.session_id);
                auto existing = entryRanges.find(key);
                if (existing == entryRanges.end()) {
                    entryRanges[key] = sessionRanges;
                } else {
                    existing->second = existing->second.unite(sessionRanges);
                }
                auto consumedIt = consumedRanges[s.session_id].find(entryPath);
                if (consumedIt == consumedRanges[s.session_id].end()) {
                    consumedRanges[s.session_id][entryPath] = sessionRanges;
                } else {
                    consumedIt->second = consumedIt->second.unite(sessionRanges);
                }
                usedSessionIds.insert(s.session_id);
            }
        }

        std::vector<note::AuthorshipEntry> entries;
        std::map<std::string, note::Session> sessionMap;
        std::map<std::string, int> attributedAdditions;
        for (const auto& [key, ranges] : entryRanges) {
            note::AuthorshipEntry entry;
            entry.file_path = key.first;
            entry.session_id = key.second;
            entry.ranges = ranges;
            entries.push_back(entry);
            attributedAdditions[key.second] += static_cast<int>(ranges.lineCount());
        }
        for (const auto& sessionId : usedSessionIds) {
            auto it = allSessions.find(sessionId);
            if (it != allSessions.end()) {
                auto attributed = attributedAdditions.find(sessionId);
                if (attributed != attributedAdditions.end()) {
                    it->second.additions = attributed->second;
                }
                sessionMap[sessionId] = it->second;
            }
        }

        if (!entries.empty()) {
            std::string noteContent = note::NoteWriter::write(entries, sessionMap, commitSha);
            ghostNoteWritten = git::Notes::write(repoRoot, "refs/notes/ghost", commitSha, noteContent);
            if (!ghostNoteWritten) {
                std::cerr << "Could not write Ghost attribution. Pending sessions retained.\n";
                return 1;
            }
            writtenGhostNote = noteContent;
        }
    }

    std::string storedGhostNote = git::Notes::show(repoRoot, "refs/notes/ghost", commitSha);
    if (storedGhostNote.empty() && !writtenGhostNote.empty()) {
        storedGhostNote = writtenGhostNote;
    }
    int verifiedSessionCount = ghostNoteSessionCount(storedGhostNote);
    if (verifiedSessionCount == 0 && storedGhostNote.empty()) {
        verifiedSessionCount = ghostNoteWritten ? sessionCount : 0;
    }
    std::string writtenVerifiedNote = writeVerifiedNote(repoRoot, commitSha, verifiedSessionCount);
    if (writtenVerifiedNote.empty()) {
        std::cerr << "Could not write Ghost verification. Pending sessions retained.\n";
        return 1;
    }
    std::string storedVerifiedNote = git::Notes::show(repoRoot, "refs/notes/ghost-verified", commitSha);
    if (storedVerifiedNote.empty()) {
        storedVerifiedNote = writtenVerifiedNote;
    }
    if (!writeNoteSignature(repoRoot, commitSha, storedGhostNote, storedVerifiedNote)) {
        std::cerr << "Could not write Ghost note signature. Pending sessions retained.\n";
        return 1;
    }

    // Publish the cache and session changes together, only after Git accepted the notes.
    persist::Database::Transaction txn(*db);
    if (!txn.ok()) return databaseError();
    bool hasGhostNote = !storedGhostNote.empty();
    if (!NoteIndex::update(repoRoot, commitSha, "refs/notes/ghost", hasGhostNote, verifiedSessionCount))
        return databaseError();

    if (!consumedRanges.empty()) {
        for (const auto& duplicate : duplicateSessions) {
            auto ownerIt = fingerprintOwners.find(sessionFingerprint(duplicate, repoRoot));
            if (ownerIt == fingerprintOwners.end()) continue;
            if (consumedRanges.find(ownerIt->second) == consumedRanges.end()) continue;
            if (duplicate.has_db_source) {
                if (!db->markSessionCommitted(duplicate.db_id)) return databaseError();
            } else if (!db->deleteRecoverySession(duplicate.session_id)) return databaseError();
        }

        for (auto& session : sessions) {
            auto consumedForSession = consumedRanges.find(session.session_id);
            if (consumedForSession == consumedRanges.end()) continue;

            std::vector<std::pair<std::string, std::string>> remainingEntries;
            for (const auto& entry : session.entries) {
                std::string normalizedPath = git::Path::normalizeRepoPathOrEmpty(entry.first, repoRoot);
                auto consumedFile = consumedForSession->second.find(normalizedPath);
                if (consumedFile == consumedForSession->second.end()) {
                    remainingEntries.push_back(entry);
                    continue;
                }

                try {
                    if (entry.second.empty()) {
                        continue;
                    }
                    auto original = note::LineRangeSet::parse(entry.second);
                    auto remaining = original.subtract(consumedFile->second);
                    if (!remaining.empty()) {
                        remainingEntries.push_back({entry.first, remaining.toString()});
                    }
                } catch (...) {
                    remainingEntries.push_back(entry);
                }
            }

            session.entries = remainingEntries;
            session.additions = countSessionAdditions(session);
            // Promote any uncommitted part of a recovery note to a pending
            // session within the same transaction. Leave unrelated notes alone.
            if (!session.has_db_source && !db->deleteRecoverySession(session.session_id)) return databaseError();
            if (session.entries.empty()) {
                if (session.has_db_source && !db->markSessionCommitted(session.db_id)) return databaseError();
            } else {
                persist::Session updated{};
                updated.id = session.db_id;
                updated.session_id = session.session_id;
                updated.agent = session.agent;
                updated.model = session.model;
                updated.author = session.author;
                updated.ts_start = session.ts_start;
                updated.ts_end = session.ts_end;
                updated.additions = session.additions;
                updated.deletions = session.deletions;
                updated.json_data = serializeSessionJson(session);
                updated.committed = false;
                if (db->saveSession(updated) < 0) return databaseError();
            }
        }
    }

    // A different tool may be between its pre and post hooks while Git commits.
    if (!db->pruneProcessedCheckpoints() || !txn.commit()) return databaseError();
    return 0;
}

}
}
