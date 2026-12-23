#pragma once

#include <string>

namespace ghost::checkpoint {
int watchCodex(std::string thread, bool stop);
int ingestCodexEvent(const std::string& repo, const std::string& line);
}
