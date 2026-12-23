#include "commands.hpp"
#include "../output/style.hpp"
#include <iostream>
#include <algorithm>
#include <cmath>

namespace ghost {
namespace cli {

// Levenshtein distance for fuzzy matching
static int levenshtein(const std::string& s1, const std::string& s2) {
    int m = s1.length(), n = s2.length();
    if (m == 0) return n;
    if (n == 0) return m;
    
    std::vector<std::vector<int>> dp(m + 1, std::vector<int>(n + 1));
    for (int i = 0; i <= m; ++i) dp[i][0] = i;
    for (int j = 0; j <= n; ++j) dp[0][j] = j;
    
    for (int i = 1; i <= m; ++i) {
        for (int j = 1; j <= n; ++j) {
            int cost = (s1[i-1] == s2[j-1]) ? 0 : 1;
            dp[i][j] = std::min({dp[i-1][j] + 1, dp[i][j-1] + 1, dp[i-1][j-1] + cost});
        }
    }
    return dp[m][n];
}

static double similarity(const std::string& s1, const std::string& s2) {
    int maxLen = std::max(s1.length(), s2.length());
    if (maxLen == 0) return 1.0;
    return 1.0 - (double)levenshtein(s1, s2) / maxLen;
}

static const std::map<std::string, CommandInfo> COMMANDS = {
    {"init", {
        "init", {},
        "Set up repo policy, capture hooks, and contributor workflow",
        "ghost init [--owner|--contributor] [--mode <mode>] [--github-owner <owner>] [--interactive] [--global] [--no-agent-hooks] [--dry-run]",
        {
            "ghost init                 Install Ghost binaries and auto-detect owner/contributor setup",
            "ghost init --owner         Maintainer setup: restrictive policy, CI workflow, GHOST.md",
            "ghost init --contributor   Contributor setup: preserve checked-in policy",
            "ghost init --owner --mode locked",
            "ghost init --owner --github-owner @org/team",
            "ghost init --global        Install global agent capture hooks",
            "ghost init --interactive   Guided setup wizard",
            "ghost init --no-agent-hooks Skip global agent configuration",
            "ghost init --dry-run         Preview what would be configured"
        },
        {"--owner", "--contributor", "--mode", "--github-owner", "--force", "--yes", "-y", "--interactive", "-i", "--global", "-g", "--no-agent-hooks", "--dry-run", "-n"}
    }},
    {"uninstall", {
        "uninstall", {"u", "un"},
        "Remove Ghost from the current repository",
        "ghost uninstall [--global]",
        {
            "ghost uninstall            Remove from current repo",
            "ghost uninstall --global   Remove global plugin"
        },
        {"--global", "-g"}
    }},
    {"install-hooks", {
        "install-hooks", {"ih"},
        "Install global agent capture hooks",
        "ghost install-hooks [--agent <name>]",
        {
            "ghost install-hooks                  Install global capture hooks for all detected agents",
            "ghost install-hooks --agent opencode Install global capture hook for one agent"
        },
        {"--agent", "-a"}
    }},
    {"uninstall-hooks", {
        "uninstall-hooks", {"uh"},
        "Remove global agent capture hooks",
        "ghost uninstall-hooks [--agent <name>]",
        {
            "ghost uninstall-hooks                Remove global capture hooks for all supported agents",
            "ghost uninstall-hooks --agent cursor Remove global capture hook for one agent"
        },
        {"--agent", "-a"}
    }},
    {"audit", {
        "audit", {"a", "aud"},
        "Show committed HEAD codebase attribution and the policy verdict",
        "ghost audit [<commit>] [--all] [--range <range>] [--threshold <n>] [--config-ref <ref>] [--json]",
        {
            "ghost audit                Show HEAD codebase attribution and final policy",
            "ghost audit abc123         Show codebase attribution at a committed revision",
            "ghost audit --all          Historical audit of all commits with ghost notes",
            "ghost audit --range HEAD~10..HEAD   Historical audit over a commit range",
            "ghost audit --threshold 50 --json",
            "ghost audit --config-ref origin/main   Use owner policy from base branch",
            "ghost check                Check staged changes before commit"
        },
        {"--all", "--range", "--threshold", "--config-ref", "--json", "-a", "-r", "-t", "-j"}
    }},
    {"verify-pr", {
        "verify-pr", {"vp"},
        "Enforce owner policy on the final PR diff before push or PR",
        "ghost verify-pr [<range>] [--base <ref>] [--json] [--no-fetch]",
        {
            "ghost verify-pr                 Verify final origin/main..HEAD diff",
            "ghost verify-pr origin/main..HEAD",
            "ghost verify-pr --base origin/develop",
            "ghost verify-pr --no-fetch",
            "ghost verify-pr --json"
        },
        {"--base", "--json", "-j", "--no-fetch"}
    }},
    {"banish", {
        "banish", {"ban"},
        "Banish files from Ghost AI tracking (owner only)",
        "ghost banish <path> [<path> ...] [--list] [--clear]",
        {
            "ghost banish src/foo.cpp          Banish a file from AI tracking",
            "ghost banish build/ dist/          Banish directories",
            "ghost banish --list                Show currently banished paths",
            "ghost banish --clear src/foo.cpp   Remove a file from banish list",
            "ghost banish --clear               Clear all banished paths"
        },
        {"--list", "--clear"}
    }},
    {"check", {
        "check", {"c", "chk"},
        "Predict policy impact for staged changes before commit",
        "ghost check [--json]",
        {
            "ghost check                Check only the staged diff before commit",
            "ghost check --json         Output JSON"
        },
        {"--json", "-j"}
    }},
    {"blame", {
        "blame", {"b", "bl"},
        "Grouped codebase attribution for a file",
        "ghost blame <file> [--json]",
        {
            "ghost blame src/main.cpp   Show grouped attribution ranges",
            "ghost --verbose blame src/main.cpp   Show line-level attribution",
            "ghost blame src/main.cpp --json"
        },
        {"--json", "-j"}
    }},
    {"show", {
        "show", {"s", "sh"},
        "Show raw Ghost note for a commit",
        "ghost show <commit>",
        {
            "ghost show HEAD            Show ghost note for HEAD",
            "ghost show abc123          Show ghost note for commit"
        },
        {}
    }},
    {"stats", {
        "stats", {"stat"},
        "AI% statistics for HEAD or a range",
        "ghost stats [<range>] [--json]",
        {
            "ghost stats                Stats for HEAD~1..HEAD",
            "ghost stats HEAD~5..HEAD   Stats for last 5 commits",
            "ghost stats --json         Output JSON"
        },
        {"--json", "-j"}
    }},
    {"config", {
        "config", {"cfg"},
        "Show or set ghost.yml configuration (owner-gated policy keys)",
        "ghost config [set <key> <value>]",
        {
            "ghost config               Show current config",
            "ghost config set threshold 50",
            "ghost config set required true",
            "ghost config set owner maintainer@example.com"
        },
        {"set"}
    }},
    {"policy", {
        "policy", {"pol"},
        "Show, sign, and manage repo owner policy",
        "ghost policy [set mode <mode>|lock|unlock --force|sign|verify --trusted]",
        {
            "ghost policy                    Show owner, protected rules, and enforcement stages",
            "ghost policy set mode restrictive",
            "ghost policy set mode locked",
            "ghost policy lock",
            "ghost policy unlock --force",
            "ghost policy sign",
            "ghost policy verify --trusted"
        },
        {"set", "mode", "lock", "unlock", "sign", "verify", "--force", "--trusted"}
    }},
    {"notes", {
        "notes", {"note"},
        "Sign or verify Ghost attribution notes",
        "ghost notes <sign|verify> [commit] [--range <range>] [--trusted]",
        {
            "ghost notes sign                 Sign HEAD Ghost notes",
            "ghost notes verify               Verify HEAD Ghost notes",
            "ghost notes sign abc123",
            "ghost notes verify abc123",
            "ghost notes verify --range origin/main..HEAD --trusted"
        },
        {"sign", "verify", "--range", "--trusted"}
    }},
    {"doctor", {
        "doctor", {"doc", "dr"},
        "Check Ghost setup health and repair common issues",
        "ghost doctor [--fix]",
        {
            "ghost doctor               Check setup health",
            "ghost doctor --fix         Auto-fix issues where possible",
            "ghost doctor --verbose     Show hook/path diagnostics"
        },
        {"--fix", "-f", "--verbose"}
    }},
    {"status", {
        "status", {"st"},
        "Show current repo health, worktree state, and pending attribution",
        "ghost status",
        {
            "ghost status               Show readiness, policy, worktree, pending sessions, and HEAD"
        },
        {}
    }},
    {"explain", {
        "explain", {"why", "exp"},
        "Explain what a Ghost command reads and enforces",
        "ghost explain <topic>",
        {
            "ghost explain status       Explain current-state inspection",
            "ghost explain check        Explain staged pre-commit preview",
            "ghost explain audit        Explain committed enforcement",
            "ghost explain verify-pr    Explain local PR simulation",
            "ghost explain policy       Explain owner controls"
        },
        {"init", "status", "check", "audit", "verify-pr", "policy"}
    }},
    {"completion", {
        "completion", {"comp"},
        "Generate shell completion script",
        "ghost completion <shell>",
        {
            "ghost completion bash      Generate bash completions",
            "ghost completion zsh       Generate zsh completions",
            "ghost completion fish      Generate fish completions"
        },
        {}
    }},
    {"version", {
        "version", {"v", "ver", "--version", "-V"},
        "Print version information",
        "ghost version",
        {},
        {}
    }},
    {"help", {
        "help", {"h", "--help", "-h", "-?"},
        "Show help information",
        "ghost help [command]",
        {
            "ghost help                 Show this help",
            "ghost help install         Show help for install command"
        },
        {}
    }},
    {"post-commit", {
        "post-commit", {"pc"},
        "Run post-commit hook (internal use)",
        "ghost post-commit",
        {},
        {}
    }},
    {"watch-codex", {
        "watch-codex", {},
        "Watch future completed Codex Desktop edits for this repo and one thread",
        "ghost watch-codex [--thread <uuid>] [--stop]",
        {"ghost watch-codex  Use CODEX_THREAD_ID and run until stopped",
         "ghost watch-codex --stop  Stop this repository's watcher"},
        {"--thread", "--stop"}
    }},
    {"pre", {
        "pre", {},
        "Snapshot the working tree before agent edits (agent-hook use)",
        "ghost pre --agent <name> [--file <path>] [--call-id <id>] [--hook-json]",
        {
            "ghost pre --agent opencode --file src/app.cpp"
        },
        {"--agent", "--model", "--file", "--call-id", "--hook-json", "--codex-hook"}
    }},
    {"post", {
        "post", {},
        "Record an agent session after agent edits (agent-hook use)",
        "ghost post --agent <name> [--model <model>] [--file <path>] [--call-id <id>] [--hook-json] [--allow-standalone]",
        {
            "ghost post --agent opencode --model qwen3 --file src/app.cpp"
        },
        {"--agent", "--model", "--file", "--call-id", "--hook-json", "--codex-hook", "--allow-standalone"}
    }},
    {"reset", {
        "reset", {},
        "Clear checkpoint pre-state (agent-hook use)",
        "ghost reset",
        {},
        {}
    }},
    {"rewrite-log", {
        "rewrite-log", {"rl"},
        "Log and process git rewrite events (internal/hook use)",
        "ghost rewrite-log [--stdin] [--event <type>] [--repo <path>]",
        {
            "ghost rewrite-log --stdin              Read stdin from post-rewrite hook",
            "ghost rewrite-log --event checkout     Log a checkout event"
        },
        {"--stdin", "--event", "--repo", "--prev", "--new"}
    }},
    {"working-state", {
        "working-state", {"ws"},
        "Save/restore working checkpoint state across git operations",
        "ghost working-state [--save|--restore|--clear] [--key <name>] [--repo <path>]",
        {
            "ghost working-state --save             Save current sessions",
            "ghost working-state --restore          Restore saved sessions",
            "ghost working-state --clear            Clear saved state"
        },
        {"--save", "--restore", "--clear", "--key", "--repo"}
    }}
};

const std::map<std::string, CommandInfo>& CommandRegistry::getCommands() {
    return COMMANDS;
}

std::vector<std::string> CommandRegistry::getAllCommands() {
    std::vector<std::string> result;
    for (const auto& [name, info] : COMMANDS) {
        result.push_back(name);
    }
    return result;
}

std::string CommandRegistry::resolveCommand(const std::string& input) {
    if (input.empty()) return "";

    // Exact match
    if (COMMANDS.count(input)) return input;

    // Check aliases
    for (const auto& [name, info] : COMMANDS) {
        for (const auto& alias : info.aliases) {
            if (alias == input) return name;
        }
    }

    // Unambiguous prefix match (e.g., "sta" -> a single command whose name or alias starts with "sta")
    std::string match;
    bool multiple = false;
    for (const auto& [name, info] : COMMANDS) {
        if (name.rfind(input, 0) == 0) {
            if (match.empty()) {
                match = name;
            } else if (match != name) {
                multiple = true;
            }
        }
        for (const auto& alias : info.aliases) {
            if (alias.rfind(input, 0) == 0) {
                if (match.empty()) {
                    match = name;
                } else if (match != name) {
                    multiple = true;
                }
            }
        }
    }
    if (!multiple && !match.empty()) return match;

    return "";
}

std::vector<std::string> CommandRegistry::getSuggestions(const std::string& input, int max) {
    std::vector<std::pair<std::string, double>> scores;
    
    for (const auto& [name, info] : COMMANDS) {
        double score = similarity(input, name);
        for (const auto& alias : info.aliases) {
            score = std::max(score, similarity(input, alias));
        }
        if (score > 0.3) {
            scores.push_back({name, score});
        }
    }
    
    std::sort(scores.begin(), scores.end(), [](auto& a, auto& b) {
        return a.second > b.second;
    });
    
    std::vector<std::string> result;
    for (int i = 0; i < std::min(max, (int)scores.size()); ++i) {
        result.push_back(scores[i].first);
    }
    return result;
}

void CommandRegistry::printHelp(const std::string& command) {
    auto it = COMMANDS.find(command);
    if (it == COMMANDS.end()) {
        std::cerr << "Unknown command: " << command << "\n";
        return;
    }
    
    const auto& info = it->second;
    using namespace ghost::output;
    
    std::cout << "\n" << Style::header(info.name);
    std::cout << "  " << Style::dim(info.description) << "\n\n";
    
    std::cout << Style::bold(Style::violet("Usage")) << "\n";
    std::cout << "  " << Style::glow(info.usage) << "\n\n";
    
    if (!info.aliases.empty()) {
        std::cout << Style::bold(Style::violet("Aliases")) << "\n";
        std::cout << "  ";
        for (size_t i = 0; i < info.aliases.size(); ++i) {
            if (i > 0) std::cout << ", ";
            std::cout << Style::violet(info.aliases[i]);
        }
        std::cout << "\n\n";
    }
    
    if (!info.examples.empty()) {
        std::cout << Style::bold(Style::violet("Examples")) << "\n";
        for (const auto& ex : info.examples) {
            std::cout << "  " << Style::dim("$") << " " << Style::glow(ex) << "\n";
        }
        std::cout << "\n";
    }
    
    if (!info.flags.empty()) {
        std::cout << Style::bold(Style::violet("Flags")) << "\n";
        for (const auto& flag : info.flags) {
            std::cout << "  " << Style::violet(flag) << "\n";
        }
        std::cout << "\n";
    }
    
    std::cout << Style::dim("  Run 'ghost help' for all commands.\n\n");
}

void CommandRegistry::printGlobalHelp() {
    using namespace ghost::output;
    
    std::cout << Style::header("source attribution");
    std::cout << Style::dim("  Policy, provenance, and AI line attribution for Git repos.\n\n");
    
    std::cout << Style::bold(Style::violet("Usage")) << " ghost " << Style::violet("<command>") << " " << Style::dim("[options]") << "\n\n";
    
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> groups = {
        {"Setup", {}},
        {"Before commit", {}},
        {"After commit", {}},
        {"Before PR/push", {}},
        {"Owner controls", {}},
        {"Utilities", {}}
    };

    for (const auto& [name, info] : COMMANDS) {
        if (name == "post-commit" || name == "rewrite-log" || name == "working-state" ||
            name == "pre" || name == "post" || name == "reset") {
            continue;
        }
        if (name == "init" || name == "doctor") {
            groups["Setup"].push_back({name, info.description});
        } else if (name == "status" || name == "check") {
            groups["Before commit"].push_back({name, info.description});
        } else if (name == "audit" || name == "blame" || name == "show") {
            groups["After commit"].push_back({name, info.description});
        } else if (name == "verify-pr") {
            groups["Before PR/push"].push_back({name, info.description});
        } else if (name == "policy" || name == "banish" || name == "notes") {
            groups["Owner controls"].push_back({name, info.description});
        } else {
            groups["Utilities"].push_back({name, info.description});
        }
    }
    
    for (const auto& group : std::vector<std::string>{"Setup", "Before commit", "After commit", "Before PR/push", "Owner controls", "Utilities"}) {
        const auto& commands = groups[group];
        if (commands.empty()) continue;
        std::cout << Style::bold(Style::violet("  " + group + "\n"));
        for (const auto& [name, desc] : commands) {
            std::cout << "    " << Style::padRight(Style::violet(name), 18) << Style::dim(desc) << "\n";
        }
        std::cout << "\n";
    }
    
    std::cout << Style::dim("  Run 'ghost help <command>' for detailed help.\n");
    std::cout << Style::dim("  Run 'ghost <command> --help' for flag details.\n\n");
}

void CommandRegistry::printVersion() {
    using namespace ghost::output;
    std::cout << Style::header("v" GHOST_VERSION);
    std::cout << Style::dim("  Git-native AI attribution and policy enforcement.\n\n");
}

} // namespace cli
} // namespace ghost
