#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace work {
namespace fs = std::filesystem;
struct Window {
    std::string name;
    std::string layout{"main-vertical"};
    std::vector<std::string> panes;
};
struct Project {
    std::string name;
    fs::path root;
    bool editor_sessions{true};
    bool terminal_output{true};
    bool claude_sessions{true};
    std::string resurrect_processes;
    std::string on_start, on_stop;  // Shell commands.
    std::vector<Window> windows;
};
struct Paths {
    fs::path config;
    fs::path state;
    fs::path project(const std::string& name) const;
    fs::path project_state(const std::string& name) const;
    fs::path snapshots(const std::string& name) const;
    static Paths from_environment();
};
std::string trim(std::string text);
bool is_valid_name(const std::string& name);
void validate_name(const std::string& name);
fs::path existing_project_file(const Paths& paths, const std::string& name);
Project read_project(const Paths& paths, const std::string& name);
// A new configuration. `windows` replaces the default [window] sections.
std::string project_template(const fs::path& root, const std::string& windows = "");
void write_atomic(const fs::path& path, const std::string& content);
std::string read_file(const fs::path& path);
}
