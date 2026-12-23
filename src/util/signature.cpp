#include "signature.hpp"
#include "git/engine.hpp"
#include "process.hpp"
#include "text.hpp"

#include <filesystem>
#include <sstream>

namespace ghost {
namespace util {

std::string hashFile(const std::string& path) {
    std::error_code ec;
    if (path.empty() || !std::filesystem::exists(path, ec)) return "";
    Process::Command command;
    command.executable = "git";
    command.args = {"hash-object", path};
    command.mergeStderr = true;
    return Text::trim(Process::capture(command).stdoutText);
}

std::string hashText(const std::string& repoRoot, const std::string& content) {
    // Git notes are blobs. Do not apply Windows text-mode or worktree filters.
    return git::Engine::hashObject(repoRoot, content);
}

std::map<std::string, std::string> parseSimpleSignature(const std::string& content) {
    std::map<std::string, std::string> result;
    std::istringstream stream(content);
    std::string line;
    while (std::getline(stream, line)) {
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = line.substr(0, colon);
        std::string value = line.substr(colon + 1);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.erase(value.begin());
        while (!value.empty() && (value.back() == '\r' || value.back() == '\n' || value.back() == ' ')) value.pop_back();
        result[key] = value;
    }
    return result;
}

long long parseSignatureTs(const std::map<std::string, std::string>& sig) {
    auto it = sig.find("ts");
    if (it == sig.end()) return 0;
    try {
        return std::stoll(it->second);
    } catch (...) {
        return 0;
    }
}

}
}
