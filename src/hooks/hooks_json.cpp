#include "hooks_json.hpp"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <set>
#include <sstream>

namespace ghost {
namespace hooks {
namespace hooks_json {

std::string trim(const std::string& value) {
    size_t start = 0;
    while (start < value.size() && (value[start] == ' ' || value[start] == '\n' || value[start] == '\r' || value[start] == '\t')) start++;
    size_t end = value.size();
    while (end > start && (value[end-1] == ' ' || value[end-1] == '\n' || value[end-1] == '\r' || value[end-1] == '\t')) end--;
    return value.substr(start, end - start);
}

namespace {

// --- Legacy formatting-preserving string surgery --------------------------
// Used only when a document is not strict JSON (comments, trailing commas).
// Kept byte-compatible with the previous behavior in agent_hooks.cpp.

std::string legacySetKey(const std::string& json, const std::string& key, const std::string& value) {
    std::string trimmed = trim(json);
    if (trimmed.empty() || trimmed == "{}") {
        return "{\n  \"" + key + "\": " + value + "\n}\n";
    }

    size_t closeBrace = trimmed.rfind('}');
    if (closeBrace == std::string::npos) {
        return "{\n  \"" + key + "\": " + value + "\n}\n";
    }

    // Check if key already exists
    std::string searchKey = "\"" + key + "\"";
    size_t keyPos = trimmed.find(searchKey);
    if (keyPos != std::string::npos && keyPos < closeBrace) {
        // Find the value for this key and replace it
        size_t colonPos = trimmed.find(':', keyPos + searchKey.size());
        if (colonPos != std::string::npos && colonPos < closeBrace) {
            // Find value start (after colon)
            size_t valStart = colonPos + 1;
            while (valStart < trimmed.size() && (trimmed[valStart] == ' ' || trimmed[valStart] == '\t')) valStart++;

            // Find value end - balanced braces/brackets
            size_t valEnd = valStart;
            if (trimmed[valStart] == '{') {
                int depth = 0;
                while (valEnd < trimmed.size()) {
                    if (trimmed[valEnd] == '{') depth++;
                    else if (trimmed[valEnd] == '}') { depth--; if (depth == 0) { valEnd++; break; } }
                    valEnd++;
                }
            } else if (trimmed[valStart] == '[') {
                int depth = 0;
                while (valEnd < trimmed.size()) {
                    if (trimmed[valEnd] == '[') depth++;
                    else if (trimmed[valEnd] == ']') { depth--; if (depth == 0) { valEnd++; break; } }
                    valEnd++;
                }
            } else {
                // String or simple value
                if (trimmed[valStart] == '"') {
                    valEnd = valStart + 1;
                    while (valEnd < trimmed.size()) {
                        if (trimmed[valEnd] == '"' && (valEnd == valStart + 1 || trimmed[valEnd-1] != '\\')) break;
                        valEnd++;
                    }
                    valEnd++;
                } else {
                    while (valEnd < trimmed.size() && trimmed[valEnd] != ',' && trimmed[valEnd] != '}' && trimmed[valEnd] != '\n') valEnd++;
                }
            }

            std::string before = trimmed.substr(0, keyPos);
            std::string after = trimmed.substr(valEnd);
            return before + "  \"" + key + "\": " + value + after;
        }
    }

    // Key doesn't exist, insert before closing brace
    std::string before = trimmed.substr(0, closeBrace);
    std::string after = trimmed.substr(closeBrace);

    // Ensure before ends with a newline
    while (!before.empty() && (before.back() == ' ' || before.back() == '\n')) before.pop_back();
    before += ",\n  \"" + key + "\": " + value + "\n";

    return before + after;
}

std::string legacyRemoveKey(const std::string& json, const std::string& key) {
    std::string trimmed = trim(json);
    size_t closeBrace = trimmed.rfind('}');
    if (closeBrace == std::string::npos) return json;

    std::string searchKey = "\"" + key + "\"";
    size_t keyPos = trimmed.find(searchKey);
    if (keyPos == std::string::npos || keyPos > closeBrace) return json;

    // Find the comma before this key
    size_t lineStart = keyPos;
    while (lineStart > 0 && trimmed[lineStart-1] != '\n') lineStart--;

    // Find the end of this line's value (might span multiple lines with nested braces)
    size_t colonPos = trimmed.find(':', keyPos + searchKey.size());
    if (colonPos == std::string::npos || colonPos > closeBrace) return json;
    size_t valStart = colonPos + 1;
    while (valStart < trimmed.size() && trimmed[valStart] == ' ') valStart++;

    size_t valEnd = valStart;
    if (trimmed[valStart] == '{') {
        int depth = 0;
        while (valEnd < trimmed.size()) {
            if (trimmed[valEnd] == '{') depth++;
            else if (trimmed[valEnd] == '}') { depth--; if (depth == 0) { valEnd++; break; } }
            valEnd++;
        }
    } else if (trimmed[valStart] == '[') {
        int depth = 0;
        while (valEnd < trimmed.size()) {
            if (trimmed[valEnd] == '[') depth++;
            else if (trimmed[valEnd] == ']') { depth--; if (depth == 0) { valEnd++; break; } }
            valEnd++;
        }
    } else if (trimmed[valStart] == '"') {
        valEnd = valStart + 1;
        while (valEnd < trimmed.size()) {
            if (trimmed[valEnd] == '"' && trimmed[valEnd-1] != '\\') break;
            valEnd++;
        }
        valEnd++;
    } else {
        while (valEnd < trimmed.size() && trimmed[valEnd] != ',' && trimmed[valEnd] != '\n' && trimmed[valEnd] != '}') valEnd++;
    }

    // Find the end of this key-value pair (comma at end or comma before)
    // Remove from lineStart to valEnd, including trailing comma
    size_t removeEnd = valEnd;
    // Skip trailing whitespace and optional comma
    while (removeEnd < trimmed.size() && (trimmed[removeEnd] == ' ' || trimmed[removeEnd] == '\n' || trimmed[removeEnd] == '\r')) removeEnd++;
    bool hasTrailingComma = (removeEnd < trimmed.size() && trimmed[removeEnd] == ',');
    if (hasTrailingComma) removeEnd++;

    // Also check for leading comma
    size_t removeStart = lineStart;
    if (lineStart > 0) {
        size_t beforeLine = lineStart - 1;
        while (beforeLine > 0 && (trimmed[beforeLine] == ' ' || trimmed[beforeLine] == '\n' || trimmed[beforeLine] == '\r')) beforeLine--;
        if (trimmed[beforeLine] == ',') {
            removeStart = beforeLine;
        }
    }

    std::string result = trimmed.substr(0, removeStart) + trimmed.substr(removeEnd);

    // Clean up: remove empty braces
    std::string cleaned;
    for (size_t i = 0; i < result.size(); i++) {
        if (i + 2 < result.size() && result[i] == '{' && result[i+1] == '\n' && result[i+2] == '}') {
            cleaned += "{}";
            i += 2;
        } else {
            cleaned += result[i];
        }
    }

    return cleaned;
}

bool tryParse(const std::string& text, nlohmann::json& out) {
    try {
        out = nlohmann::json::parse(text);
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace

std::string setKey(const std::string& document, const std::string& key, const std::string& valueJson) {
    nlohmann::json doc;
    nlohmann::json value;
    if (tryParse(trim(document).empty() ? "{}" : trim(document), doc) &&
        tryParse(valueJson, value) && doc.is_object()) {
        doc[key] = value;
        return doc.dump(2) + "\n";
    }
    return legacySetKey(document, key, valueJson);
}

std::string removeKey(const std::string& document, const std::string& key) {
    nlohmann::json doc;
    if (tryParse(trim(document), doc) && doc.is_object()) {
        doc.erase(key);
        return doc.dump(2) + "\n";
    }
    return legacyRemoveKey(document, key);
}

namespace {

using Json = nlohmann::json;

// Reject duplicate keys at any depth. A normal parse would discard earlier
// entries, which could silently drop someone else's registered hook.
Json parseConfig(const std::string& text) {
    std::vector<std::set<std::string>> keys;
    bool unique = true;
    auto watch = [&](int, Json::parse_event_t event, Json& value) {
        if (event == Json::parse_event_t::object_start) keys.emplace_back();
        if (event == Json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
            unique = false;
        if (event == Json::parse_event_t::object_end) keys.pop_back();
        return true;
    };
    Json parsed = Json::parse(text, watch, false);
    return unique && parsed.is_object() ? parsed : Json(nullptr);
}

std::string eventName(const std::string& agent, bool pre) {
    if (agent == "cursor") return pre ? "preToolUse" : "postToolUse";
    if (agent == "gemini") return pre ? "BeforeTool" : "AfterTool";
    return pre ? "PreToolUse" : "PostToolUse";
}

std::string matcherFor(const std::string& agent) {
    if (agent == "codex") return ".*";
    if (agent == "cursor") return "Write|Edit|MultiEdit|Delete|ApplyPatch";
    if (agent == "gemini") return "write_file|edit_file|replace|apply_patch";
    if (agent == "antigravity") return "write_file|edit_file|replace|apply_patch|Write|Edit|MultiEdit";
    return "Write|Edit|MultiEdit|ApplyDiff";
}

std::string commandFor(std::string bin, const std::string& agent, bool pre, bool win) {
    if (win) std::replace(bin.begin(), bin.end(), '/', '\\');
    std::string exe = bin + (win ? "\\ghost.exe" : "/ghost");
    return "\"" + exe + (pre ? "\" pre" : "\" post") + " --agent " + agent +
           " --hook-json" + (pre ? "" : " --model unknown");
}

Json captureEntry(const std::string& bin, const std::string& agent, bool pre) {
#ifdef _WIN32
    const bool win = agent != "codex";
#else
    const bool win = false;
#endif
    Json handler = {{"command", commandFor(bin, agent, pre, win)}};
    if (agent == "cursor") {
        handler["matcher"] = matcherFor(agent);
        return handler;
    }
    handler["type"] = "command";
    if (agent == "codex" || agent == "antigravity") {
        handler["commandWindows"] = commandFor(bin, agent, pre, true);
        handler["timeout"] = 30;
    }
    if (agent == "codex") handler["statusMessage"] = pre ? "Ghost checkpoint" : "Ghost attribution";
    return {{"matcher", matcherFor(agent)}, {"hooks", Json::array({handler})}};
}

// Match the executable and full argument list generated by Ghost. A shell
// wrapper, pasted example, chained command or a different agent is user-owned.
bool ownsCommand(const Json& field, const std::string& agent, bool pre, bool legacy) {
    if (!field.is_string()) return false;
    std::istringstream input(field.get<std::string>());
    std::string exe, phase, flag, name, mode, extra;
    // std::quoted interprets backslashes, including Windows path separators.
    input >> std::ws;
    if (input.peek() == '"' || input.peek() == '\'') {
        char quote = static_cast<char>(input.get());
        if (!std::getline(input, exe, quote) || input.eof()) return false;
    } else {
        input >> exe;
    }
    std::replace(exe.begin(), exe.end(), '\\', '/');
    if (exe.ends_with(".exe")) exe.resize(exe.size() - 4);
    if (exe != "ghost" && !exe.ends_with("/.ghost/bin/ghost") &&
        !(legacy && (exe == "ghost-checkpoint" || exe.ends_with("/.ghost/bin/ghost-checkpoint"))))
        return false;
    if (!(input >> phase >> flag >> name >> mode) || phase != (pre ? "pre" : "post") ||
        flag != "--agent" || name != agent ||
        (mode != "--hook-json" && !(agent == "codex" && mode == "--codex-hook"))) return false;
    if (!(input >> extra)) return true;
    return !pre && extra == "--model" && (input >> extra) && extra == "unknown" && !(input >> extra);
}

bool owned(const Json& hook, const std::string& agent, bool pre, bool legacy) {
    if (!hook.is_object() || (hook.contains("type") && hook["type"] != "command")) return false;
    if (!hook.contains("command") || !ownsCommand(hook["command"], agent, pre, legacy)) return false;
    return !hook.contains("commandWindows") || ownsCommand(hook["commandWindows"], agent, pre, legacy);
}

// Keep unrelated groups in place. Replacing an existing single-handler group
// at its index also keeps Codex's trust keys stable across reinstalls.
bool editEvent(Json& events, const std::string& event, const std::string& agent, bool pre,
               bool direct, const Json* replacement) {
    if (!events.contains(event) && !replacement) return true;
    if (!events.contains(event)) events[event] = Json::array();
    auto& entries = events[event];
    if (!entries.is_array()) return false;
    bool changed = false;
    for (auto it = entries.begin(); it != entries.end();) {
        if (!it->is_object()) return false;
        if (direct) {
            if (!owned(*it, agent, pre, true)) { ++it; continue; }
        } else {
            if (!it->contains("hooks") || !(*it)["hooks"].is_array()) return false;
            auto& handlers = (*it)["hooks"];
            // Older Windows installs used mixed separators in the fallback
            // command. Keep its exact bytes when both commands are equivalent
            // so a reinstall doesn't invalidate the user's Codex approval.
            if (replacement && agent == "codex" && handlers.size() == 1 &&
                handlers[0].contains("command") && handlers[0]["command"].is_string()) {
                Json normalized = *it;
                auto& command = normalized["hooks"][0]["command"].get_ref<std::string&>();
                std::replace(command.begin(), command.end(), '\\', '/');
                if (normalized == *replacement) {
                    replacement = nullptr;
                    ++it;
                    continue;
                }
            }
            auto end = std::remove_if(handlers.begin(), handlers.end(), [&](const Json& h) {
                return owned(h, agent, pre, true);
            });
            if (end == handlers.end()) { ++it; continue; }
            handlers.erase(end, handlers.end());
            if (!handlers.empty()) { ++it; continue; }
        }
        changed = true;
        if (replacement) {
            *it++ = *replacement;
            replacement = nullptr;
        } else {
            it = entries.erase(it);
        }
    }
    if (replacement) entries.push_back(*replacement);
    if (changed && entries.empty()) events.erase(event);
    return true;
}

} // namespace

std::optional<std::string> editCapture(const std::string& document, const std::string& agent,
                                       const std::string& binDir, bool install) {
    Json original = document.empty() ? Json::object() : parseConfig(document);
    if (!original.is_object()) return std::nullopt;
    if (install && (binDir.empty() || binDir.find_first_of("\"\r\n") != std::string::npos))
        return std::nullopt;
    Json doc = original;
    if (doc.contains("hooks") && !doc["hooks"].is_object()) return std::nullopt;
    if (install && agent == "cursor") {
        if (doc.contains("version") && doc["version"] != 1) return std::nullopt;
        doc["version"] = 1;
    }
    if (install && !doc.contains("hooks")) doc["hooks"] = Json::object();
    for (bool pre : {true, false}) {
        auto event = eventName(agent, pre);
        // Upgrade older flat Cursor/Codex and Claude-style Gemini hooks.
        if (agent == "cursor" && !editEvent(doc, pre ? "beforeFileEdit" : "afterFileEdit",
                                             agent, pre, true, nullptr)) return std::nullopt;
        if (agent == "codex" && !editEvent(doc, event, agent, pre, false, nullptr)) return std::nullopt;
        if (!doc.contains("hooks")) continue;
        auto& events = doc["hooks"];
        if (agent == "gemini" && !editEvent(events, pre ? "PreToolUse" : "PostToolUse",
                                             agent, pre, false, nullptr)) return std::nullopt;
        Json entry;
        if (install) entry = captureEntry(binDir, agent, pre);
        if (!editEvent(events, event, agent, pre, agent == "cursor", install ? &entry : nullptr))
            return std::nullopt;
    }
    if (!install && doc.contains("hooks") && doc["hooks"].empty() && !original["hooks"].empty())
        doc.erase("hooks");
    if (original == doc) return document;
    return doc.dump(2) + "\n";
}

CaptureState inspectCapture(const std::string& document, const std::string& agent) {
    CaptureState state;
    const Json doc = parseConfig(document);
    if (!doc.is_object()) return state;
    const Json& events = doc.contains("hooks") ? doc["hooks"] : doc;
    if (!events.is_object()) return state;
    for (bool pre : {true, false}) {
        auto event = eventName(agent, pre);
        if (!events.contains(event) || !events[event].is_array()) continue;
        const auto& groups = events[event];
        for (size_t i = 0; i < groups.size(); ++i) {
            const auto& group = groups[i];
            if (agent == "cursor") {
                if (owned(group, agent, pre, false)) (pre ? state.pre : state.post) = true;
                continue;
            }
            if (!group.contains("hooks") || !group["hooks"].is_array()) continue;
            const auto& handlers = group["hooks"];
            for (size_t j = 0; j < handlers.size(); ++j) {
                if (!owned(handlers[j], agent, pre, false)) continue;
                (pre ? state.pre : state.post) = true;
                if (agent == "codex") {
                    state.trustKeys.push_back(std::string(pre ? "pre_tool_use:" : "post_tool_use:") +
                                              std::to_string(i) + ":" + std::to_string(j));
                }
            }
        }
    }
    return state;
}

// Codex enables hooks by default. Never rewrite the user's TOML or trust data.
// Recognize explicit opt-outs in the feature table and root dotted settings.
bool codexHooksEnabled(const std::string& toml) {
    std::istringstream input(toml);
    std::string line;
    bool root = true, features = false;
    while (std::getline(input, line)) {
        line = trim(line.substr(0, line.find('#')));
        if (line.empty()) continue;
        if (line[0] == '[') {
            root = false;
            features = line == "[features]";
            continue;
        }
        auto equals = line.find('=');
        if (equals == std::string::npos) continue;
        auto key = trim(line.substr(0, equals));
        if ((features && (key == "hooks" || key == "codex_hooks")) ||
            (root && (key == "features.hooks" || key == "features.codex_hooks"))) {
            if (trim(line.substr(equals + 1)) == "false") return false;
        }
    }
    return true;
}

} // namespace hooks_json
} // namespace hooks
} // namespace ghost
