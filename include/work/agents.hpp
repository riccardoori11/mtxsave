#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace work {
struct AgentStatus {
    enum class State { unknown, done, working, waiting };
    State state{State::unknown};
    std::int64_t since{0};  // When it was done, in milliseconds since 1970.
};
// What Claude Code and Codex are doing in each of these projects. Leaves out those
// that don't say, or that have nothing to do yet.
std::map<std::string, std::vector<AgentStatus>> agents_in(const std::vector<std::string>& projects);
}
