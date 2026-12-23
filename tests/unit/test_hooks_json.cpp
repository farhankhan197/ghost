#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include "hooks/hooks_json.hpp"

using ghost::hooks::hooks_json::setKey;
using ghost::hooks::hooks_json::removeKey;

static nlohmann::json parseLenient(const std::string& text) {
    return nlohmann::json::parse(text);
}

TEST(HooksJson, SetKeyOnEmptyDocument) {
    std::string out = setKey("", "hooks", "{\"a\":1}");
    EXPECT_EQ(parseLenient(out)["hooks"]["a"], 1);
}

TEST(HooksJson, SetKeyReplacesExistingHooks) {
    std::string before = "{\"hooks\": {\"old\": true}, \"other\": 1}";
    std::string out = setKey(before, "hooks", "{\"PreToolUse\": []}");
    auto doc = parseLenient(out);
    EXPECT_TRUE(doc["hooks"].contains("PreToolUse"));
    EXPECT_FALSE(doc["hooks"].contains("old"));
    EXPECT_EQ(doc["other"], 1);
}

TEST(HooksJson, SetKeyPreservesUnrelatedKeys) {
    std::string before = "{\n  \"version\": 1,\n  \"unrelatedSetting\": {\"keep\": true}\n}";
    std::string out = setKey(before, "beforeFileEdit", "[{\"command\": \"x\"}]");
    auto doc = parseLenient(out);
    EXPECT_EQ(doc["version"], 1);
    EXPECT_EQ(doc["unrelatedSetting"]["keep"], true);
    EXPECT_EQ(doc["beforeFileEdit"][0]["command"], "x");
}

TEST(HooksJson, RemoveKeyKeepsSiblings) {
    std::string before = "{\"hooks\": {\"a\": 1}, \"keep\": \"yes\"}";
    std::string out = removeKey(before, "hooks");
    auto doc = parseLenient(out);
    EXPECT_FALSE(doc.contains("hooks"));
    EXPECT_EQ(doc["keep"], "yes");
}

TEST(HooksJson, RemoveMissingKeyIsNoop) {
    std::string before = "{\"keep\": \"yes\"}";
    auto doc = parseLenient(removeKey(before, "hooks"));
    EXPECT_EQ(doc["keep"], "yes");
    EXPECT_FALSE(doc.contains("hooks"));
}

TEST(HooksJson, FallsBackOnJsoncComments) {
    // VS Code style settings files allow comments: not strict JSON, so the
    // legacy formatting-preserving edit applies and must not corrupt text.
    std::string before = "{\n  // user comment\n  \"keep\": true\n}";
    std::string out = setKey(before, "hooks", "{\"a\": 1}");
    EXPECT_NE(out.find("\"hooks\""), std::string::npos);
    EXPECT_NE(out.find("// user comment"), std::string::npos);
    EXPECT_NE(out.find("\"keep\": true"), std::string::npos);

    std::string removed = removeKey(before, "keep");
    EXPECT_EQ(removed.find("\"keep\""), std::string::npos);
    EXPECT_NE(removed.find("// user comment"), std::string::npos);
}

TEST(HooksJson, FallsBackOnTrailingGarbage) {
    std::string before = "{\"keep\": true} trailing";
    std::string out = setKey(before, "hooks", "{\"a\": 1}");
    EXPECT_NE(out.find("\"hooks\""), std::string::npos);
    EXPECT_NE(out.find("\"keep\": true"), std::string::npos);
}

TEST(HooksJson, RoundTripIsStableJson) {
    std::string hooks = "{\"PreToolUse\": [{\"matcher\": \".*\"}], \"PostToolUse\": []}";
    std::string once = setKey("{}", "hooks", hooks);
    std::string twice = setKey(once, "hooks", hooks);
    EXPECT_EQ(parseLenient(once), parseLenient(twice));
}

namespace {
using ghost::hooks::hooks_json::editCapture;
using ghost::hooks::hooks_json::inspectCapture;
using ghost::hooks::hooks_json::codexHooksEnabled;
const std::string binDir = "C:/User Name/.ghost/bin";
}

TEST(HooksJson, InstallTwiceAndUninstallPreserveExistingHooks) {
    const std::string before = R"({
        "hooks": {
            "PreToolUse": [{"matcher":"Write","hooks":[{"type":"command","command":"custom-pre"}]}],
            "PostToolUse": [{"hooks":[{"type":"command","command":"ghost post --agent other --hook-json"}]}],
            "Stop": [{"hooks":[{"type":"command","command":"other"}]}]
        },
        "userSetting": [true, 12, "keep"]
    })";
    for (const std::string agent : {"claude", "codex", "antigravity", "gemini", "copilot"}) {
        SCOPED_TRACE(agent);
        auto installed = editCapture(before, agent, binDir, true);
        ASSERT_TRUE(installed);
        EXPECT_EQ(editCapture(*installed, agent, binDir, true), installed);
        auto state = inspectCapture(*installed, agent);
        EXPECT_TRUE(state.pre && state.post);
        auto removed = editCapture(*installed, agent, binDir, false);
        ASSERT_TRUE(removed);
        EXPECT_EQ(parseLenient(*removed), parseLenient(before));
        EXPECT_EQ(editCapture(*removed, agent, binDir, false), removed);
    }
}

TEST(HooksJson, CodexReadsQuotedWindowsPathsAndActualTrustIndices) {
    const std::string doc = R"({
        "PreToolUse": [
            {"hooks":[{"type":"command","command":"other"}]},
            {"hooks":[{"command":"log"},{"command":"\"ghost\" pre --agent codex --hook-json"}]}
        ],
        "PostToolUse": [{"hooks":[{"command":"\"C:\\User Name\\.ghost\\bin\\ghost.exe\" post --agent codex --hook-json --model unknown"}]}]
    })";
    auto state = inspectCapture(doc, "codex");
    EXPECT_TRUE(state.pre && state.post);
    EXPECT_EQ(state.trustKeys, (std::vector<std::string>{"pre_tool_use:1:1","post_tool_use:0:0"}));
    auto installed = editCapture("", "codex", binDir, true);
    ASSERT_TRUE(installed);
    auto handler = parseLenient(*installed)["hooks"]["PreToolUse"][0]["hooks"][0];
    EXPECT_EQ(handler["commandWindows"], R"("C:\User Name\.ghost\bin\ghost.exe" pre --agent codex --hook-json)");
    EXPECT_EQ(handler["command"], R"("C:/User Name/.ghost/bin/ghost" pre --agent codex --hook-json)");
}

TEST(HooksJson, CodexReinstallPreservesTrustedMixedPathBytes) {
    auto installed = editCapture("", "codex", binDir, true);
    ASSERT_TRUE(installed);
    auto doc = parseLenient(*installed);
    for (auto event : {"PreToolUse", "PostToolUse"}) {
        auto& command = doc["hooks"][event][0]["hooks"][0]["command"].get_ref<std::string&>();
        command.replace(1, 12, R"(C:\User Name)");
    }
    auto before = doc.dump(4) + "\n";
    EXPECT_EQ(editCapture(before, "codex", binDir, true), before);
}

TEST(HooksJson, MixedMatchersRemoveOnlyGhostHandlers) {
    const std::string doc = R"({"hooks":{"PreToolUse":[{"matcher":".*","hooks":[
        {"command":"ghost-checkpoint pre --agent codex --hook-json"},
        {"command":"ghost pre --agent codex --hook-json && user-command"},
        {"command":"echo ghost pre --agent codex --hook-json"},
        {"command":"\"C:\\User Name\\.ghost\\bin\\ghost.exe\" pre --agent codex --hook-json"}
    ]}]}})";
    auto state = inspectCapture(doc, "codex");
    EXPECT_TRUE(state.pre);
    EXPECT_FALSE(state.post);
    auto result = editCapture(doc, "codex", binDir, false);
    ASSERT_TRUE(result);
    auto kept = parseLenient(*result)["hooks"]["PreToolUse"][0]["hooks"];
    ASSERT_EQ(kept.size(), 2u);
    EXPECT_EQ(kept[0]["command"], "ghost pre --agent codex --hook-json && user-command");
    EXPECT_EQ(kept[1]["command"], "echo ghost pre --agent codex --hook-json");
}

TEST(HooksJson, CursorMigratesLegacyEntriesAndKeepsUserHandlers) {
    const std::string doc = R"({
        "version": 1,
        "beforeFileEdit": [{"command":"mine"},{"command":"ghost pre --agent cursor --hook-json"}],
        "afterFileEdit": [{"command":"ghost post --agent cursor --hook-json --model unknown"}],
        "hooks":{"preToolUse":[{"command":"my-pre"}],"afterFileEdit":[{"command":"my-format"}]}
    })";
    auto installed = editCapture(doc, "cursor", binDir, true);
    ASSERT_TRUE(installed);
    auto state = inspectCapture(*installed, "cursor");
    EXPECT_TRUE(state.pre && state.post);
    EXPECT_EQ(editCapture(*installed, "cursor", binDir, true), installed);
    auto removed = editCapture(*installed, "cursor", binDir, false);
    ASSERT_TRUE(removed);
    auto after = parseLenient(*removed);
    EXPECT_EQ(after["hooks"], parseLenient(doc)["hooks"]);
    ASSERT_EQ(after["beforeFileEdit"].size(), 1u);
    EXPECT_EQ(after["beforeFileEdit"][0]["command"], "mine");
    EXPECT_FALSE(after.contains("afterFileEdit"));
    EXPECT_EQ(after["version"], 1);
}

TEST(HooksJson, RefusesUnsafeLiveConfigEdits) {
    for (const std::string doc : {
        "[]", "not json", R"({"hooks":{}, "hooks":{}})", R"({"hooks":false})",
        R"({"hooks":{"PreToolUse":[{"hooks":{}}]}})", R"({"hooks":{"PreToolUse":null}})",
        R"({"hooks":{}} trailing)", R"({/* custom settings */"hooks":{}})"}) {
        SCOPED_TRACE(doc);
        EXPECT_FALSE(editCapture(doc, "codex", binDir, true));
        EXPECT_FALSE(editCapture(doc, "codex", binDir, false));
    }
}

TEST(HooksJson, CodexRespectsFeatureFlagsAndIgnoresUnrelatedTables) {
    EXPECT_TRUE(codexHooksEnabled(""));
    EXPECT_TRUE(codexHooksEnabled("[features]\nother = true\n[hooks.state]\nhooks = false\n"));
    EXPECT_TRUE(codexHooksEnabled("[features]\n# hooks = false\nhooks = true\n"));
    EXPECT_FALSE(codexHooksEnabled("[features] # preferences\r\n hooks = false # disabled\r\n"));
    EXPECT_FALSE(codexHooksEnabled("[features]\ncodex_hooks=false\n"));
    EXPECT_FALSE(codexHooksEnabled("features.hooks = false\n"));
}
