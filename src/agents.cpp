#include "work/agents.hpp"
#include "work/codex.hpp"
#include "work/json.hpp"
#include "work/process.hpp"
#include "work/project.hpp"

#include <cstdlib>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unistd.h>

namespace work {
namespace {
// Claude Code describes each running process in sessions/PID.json.
AgentStatus claude_status(const std::string& pid, const std::vector<std::string>& stat, const std::map<std::string, std::string>& environment) {
    const auto value = [&](const char* name) { const auto at = environment.find(name); return at == environment.end() ? std::string{} : at->second; };
    const fs::path folder = value("CLAUDE_CONFIG_DIR").empty() ? fs::path(value("HOME")) / ".claude" : fs::path(value("CLAUDE_CONFIG_DIR"));
    const auto file = folder / "sessions" / (pid + ".json");
    if (!fs::is_regular_file(file)) return {};
    const auto description = read_file(file);
    // The file may be left from an older process with the same number.
    if (json_string(description, "procStart") != stat[19]) return {};
    const auto status = json_string(description, "status").value_or("");
    if (status == "waiting") return {AgentStatus::State::waiting};
    if (status == "busy") return {AgentStatus::State::working};
    const auto since = json_number(description, "statusUpdatedAt");
    // Without a prompt so far, it has done nothing yet.
    if (status == "idle" && since && json_number(description, "promptedAt")) return {AgentStatus::State::done, *since};
    return {};
}
}
std::map<std::string, std::vector<AgentStatus>> agents_in(const std::vector<std::string>& projects) {
    std::map<std::string, std::vector<AgentStatus>> result;
    if (projects.empty()) return result;
    const std::set<std::string> wanted(projects.begin(), projects.end()), programs{"claude", "codex", "node", "bun"};
    std::error_code error;
    const char* temporary = std::getenv("TMUX_TMPDIR");
    const auto sockets = fs::weakly_canonical(fs::path(temporary && *temporary ? temporary : "/tmp") / ("tmux-" + std::to_string(::getuid())), error);
    for (const auto& entry : fs::directory_iterator("/proc", error)) {
        const auto pid = entry.path().filename().string();
        if (pid.find_first_not_of("0123456789") != std::string::npos) continue;
        try {
            const auto program = trim(read_file(entry.path() / "comm"));
            if (!programs.contains(program)) continue;
            const auto stat = stat_fields(entry.path());
            if (stat[4] == "0") continue;  // Not in a terminal, or its window was just closed.
            // tmux tells each pane which server it belongs to: SOCKET,PID,SESSION.
            const auto environment = environment_of(entry.path());
            const auto tmux = environment.find("TMUX");
            if (tmux == environment.end()) continue;
            const auto comma = tmux->second.find(',');
            const fs::path socket = tmux->second.substr(0, comma);
            const std::string prefix = "mtxsave-", name = socket.filename().string();
            if (!name.starts_with(prefix) || !wanted.contains(name.substr(prefix.size())) || fs::weakly_canonical(socket.parent_path()) != sockets) continue;
            // The watcher doesn't ask every server on each poll. A stopped one won't
            // answer a title query, and skipping it lets us notice when it resumes.
            if (comma != std::string::npos) {
                const auto start = comma + 1;
                if (process_suspended(tmux->second.substr(start, tmux->second.find(',', start) - start))) continue;
            }
            AgentStatus status;
            if (program == "codex") {
                std::vector<std::string> arguments;
                std::istringstream line(read_file(entry.path() / "cmdline"));
                for (std::string argument; std::getline(line, argument, '\0');) arguments.push_back(argument);
                status = codex_status(static_cast<pid_t>(std::stol(pid)), arguments);
            } else status = claude_status(pid, stat, environment);
            if (status.state != AgentStatus::State::unknown) result[name.substr(prefix.size())].push_back(status);
        } catch (const std::exception&) {}  // It exited, or belongs to someone else.
    }
    return result;
}
}
