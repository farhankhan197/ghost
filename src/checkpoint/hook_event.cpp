#include "hook_event.hpp"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <sstream>
#include <string_view>

namespace ghost {
namespace checkpoint {
namespace {

using Json = nlohmann::json;

std::string normalizeModel(std::string value) {
    if (value.empty()) return "";
    size_t slash = value.rfind('/');
    return slash == std::string::npos ? value : value.substr(slash + 1);
}

std::string normalizeTool(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

bool containsAny(const std::string& value, std::initializer_list<const char*> needles) {
    for (const char* needle : needles) {
        if (value.find(needle) != std::string::npos) return true;
    }
    return false;
}

std::string getString(const Json& value) {
    if (value.is_string()) return value.get<std::string>();
    return "";
}

std::string firstStringField(const Json& value, std::initializer_list<const char*> keys) {
    if (!value.is_object()) return "";
    for (const char* key : keys) {
        auto it = value.find(key);
        if (it != value.end()) {
            std::string found = getString(*it);
            if (!found.empty()) return found;
        }
    }
    return "";
}

// Only parse control lines inside a complete patch. Added, removed and
// context lines start with a diff prefix, even if they contain header text.
std::vector<std::string> patchPaths(const std::string& text) {
    std::istringstream input(text);
    std::string line;
    bool started = false;
    std::vector<std::string> paths;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!started) {
            started = line == "*** Begin Patch";
            continue;
        }
        if (line == "*** End Patch") return paths;
        for (std::string_view prefix : {"*** Add File: ", "*** Update File: ",
                                        "*** Delete File: ", "*** Move to: "}) {
            if (!line.starts_with(prefix)) continue;
            auto path = line.substr(prefix.size());
            if (path.empty() || path.find('\0') != std::string::npos) return {};
            paths.push_back(std::move(path));
            break;
        }
    }
    return {};
}

std::string findPath(const Json& value) {
    if (value.is_object()) {
        std::string direct = firstStringField(value, {"file_path", "filePath", "path", "file"});
        if (!direct.empty()) return direct;

        auto filesIt = value.find("files");
        if (filesIt != value.end() && filesIt->is_array() && !filesIt->empty()) {
            std::string first = getString((*filesIt)[0]);
            if (!first.empty()) return first;
        }

        for (auto it = value.begin(); it != value.end(); ++it) {
            std::string nested = findPath(*it);
            if (!nested.empty()) return nested;
        }
    } else if (value.is_array()) {
        for (const auto& item : value) {
            std::string nested = findPath(item);
            if (!nested.empty()) return nested;
        }
    }
    return "";
}

std::string findModel(const Json& value) {
    if (value.is_object()) {
        std::string direct = firstStringField(value, {"model", "model_id", "modelId", "modelID"});
        if (!direct.empty()) return normalizeModel(direct);
        for (auto it = value.begin(); it != value.end(); ++it) {
            std::string nested = findModel(*it);
            if (!nested.empty()) return nested;
        }
    } else if (value.is_array()) {
        for (const auto& item : value) {
            std::string nested = findModel(item);
            if (!nested.empty()) return nested;
        }
    }
    return "";
}

std::string findTool(const Json& value) {
    if (value.is_object()) {
        std::string direct = firstStringField(value, {"tool", "tool_name", "toolName", "name"});
        if (!direct.empty()) return direct;
        for (auto it = value.begin(); it != value.end(); ++it) {
            std::string nested = findTool(*it);
            if (!nested.empty()) return nested;
        }
    } else if (value.is_array()) {
        for (const auto& item : value) {
            std::string nested = findTool(item);
            if (!nested.empty()) return nested;
        }
    }
    return "";
}

}

bool HookEvent::isEditTool() const {
    std::string normalized = normalizeTool(tool);
    // Some editor hooks supply only file_path. A named read or shell tool
    // must never start a capture just because its arguments contain a path.
    if (normalized.empty()) return !file_path.empty();

    return containsAny(normalized, {
        "apply_patch",
        "applypatch",
        "applydiff",
        "multi_edit",
        "multiedit",
        "edit_file",
        "write_file",
        "replace_file",
        "delete_file",
        "filesystem__edit",
        "filesystem__write"
    }) || normalized == "edit" || normalized == "write" || normalized == "replace" ||
        normalized == "delete" || normalized == "create" || normalized == "create_file";
}

HookEvent HookEvent::parse(const std::string& jsonText) {
    HookEvent event;
    if (jsonText.empty()) return event;

    Json json;
    try {
        json = Json::parse(jsonText);
    } catch (...) {
        return event;
    }

    if (!json.is_object()) return event;
    event.call_id = firstStringField(json, {
        "tool_use_id", "tool_call_id", "call_id", "toolUseId", "toolCallId", "callId", "callID"
    });
    if (auto args = json.find("toolArgs"); args != json.end() && args->is_string()) {
        // Copilot may encode its arguments as a second JSON document.
        auto decoded = Json::parse(args->get<std::string>(), nullptr, false);
        if (!decoded.is_object()) return event;
        *args = std::move(decoded);
    }
    event.valid_json = true;
    event.cwd = firstStringField(json, {"cwd", "workingDirectory", "working_directory"});
    event.file_path = findPath(json);
    event.model = findModel(json);
    event.tool = findTool(json);
    const auto tool = normalizeTool(event.tool);
    if (tool == "apply_patch" || tool.ends_with(".apply_patch") || tool == "applypatch") {
        auto input = json.find("tool_input");
        if (input == json.end()) input = json.find("args");
        const auto& args = input == json.end() ? json : *input;
        const auto patch = args.is_string() ? getString(args)
            : firstStringField(args, {"command", "input", "patch"});
        if (!patch.empty()) {
            event.patch_paths = patchPaths(patch);
            // Never replace an unparseable patch with a whole-tree capture.
            if (event.patch_paths.empty() && event.file_path.empty()) event.valid_json = false;
        }
    }
    return event;
}

}
}
