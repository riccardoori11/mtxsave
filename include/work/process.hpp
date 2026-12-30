#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace work {
using Environment = std::vector<std::pair<std::string, std::optional<std::string>>>;
struct ProcessResult {
    int exit_code{};
    std::string output;
    bool timed_out{false};
};
enum class OutputCapture { inherit, diagnostic, complete };
// Runs an argument vector directly; no shell parses arguments.
// Diagnostic capture retains the final 64 KiB of combined stdout/stderr.
// Use complete capture for output that will be parsed as data.
// With a timeout, which needs captured output, a process that takes longer is killed.
ProcessResult run(const std::vector<std::string>& args, OutputCapture capture = OutputCapture::diagnostic,
                  const Environment& environment = {}, std::optional<std::chrono::milliseconds> timeout = std::nullopt);
// Runs several commands at the same time, with complete capture. Results are in the same
// order. The timeout is for each of them.
std::vector<ProcessResult> run_all(const std::vector<std::vector<std::string>>& commands, const Environment& environment = {},
                                   std::optional<std::chrono::milliseconds> timeout = std::nullopt);
// True only if /proc shows that the process is stopped.
bool process_suspended(const std::string& pid);
std::optional<std::string> executable(const std::string& name);
std::string shell_quote(const std::string& value);
std::string tmux_quote(const std::string& value);
}
