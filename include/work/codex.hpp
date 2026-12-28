#pragma once

#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

namespace work {
bool is_session_id(const std::string& text);
// How to get back to the conversation that a Codex process has open, as arguments.
// If it isn't certain which one that is, they open Codex's own list of conversations.
// Empty if there is nothing to get back to, and nothing if this isn't Codex.
std::optional<std::vector<std::string>> codex_command(pid_t pid, const std::vector<std::string>& arguments);
// Whether these are such arguments, so that they don't send a prompt.
bool reopens_codex(const std::vector<std::string>& arguments);
}
