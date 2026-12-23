#ifndef GHOST_HOOKS_HOOKS_JSON_HPP
#define GHOST_HOOKS_HOOKS_JSON_HPP

#include <string>
#include <optional>
#include <vector>

namespace ghost {
namespace hooks {
namespace hooks_json {

// Insert or replace `key` with the JSON document in `valueJson` inside the
// JSON object in `document`. Parses with nlohmann_json first so unrelated
// user keys survive structurally; falls back to a formatting-preserving
// string edit when the document is not strict JSON (e.g. JSONC comments).
std::string setKey(const std::string& document, const std::string& key, const std::string& valueJson);

// Remove `key` from the JSON object in `document`. Same parse-first,
// string-fallback strategy as setKey.
std::string removeKey(const std::string& document, const std::string& key);

// Trim surrounding whitespace (spaces, tabs, newlines, carriage returns).
std::string trim(const std::string& value);

// Live agent configurations require a lossless structural edit. Unsupported
// input returns nullopt, and an unchanged document retains its original bytes.
std::optional<std::string> editCapture(const std::string& document, const std::string& agent,
                                      const std::string& binDir, bool install);

struct CaptureState {
    bool pre = false;
    bool post = false;
    std::vector<std::string> trustKeys;
};
CaptureState inspectCapture(const std::string& document, const std::string& agent);
bool codexHooksEnabled(const std::string& toml);

} // namespace hooks_json
} // namespace hooks
} // namespace ghost

#endif
