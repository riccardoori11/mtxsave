#pragma once

#include "work/project.hpp"

#include <optional>
#include <set>
#include <string>
#include <vector>

namespace work {
struct Save {
    fs::path file;
    std::string time;  // YYYY-MM-DD HH:MM:SS
    bool current;
    std::size_t number{};  // As printed by history, oldest first.
};
struct SavedPane {
    std::string index, title, directory, program, command;
    bool active;
    bool operator==(const SavedPane&) const = default;
};
struct SavedWindow {
    std::string session, index, name, layout, automatic_rename;
    bool zoomed;
    std::vector<SavedPane> panes;
    bool operator==(const SavedWindow&) const = default;
};
struct Recovery {
    Save save;
    SavedWindow window;
};

std::vector<std::string> split_tabs(const std::string& line);
std::vector<Save> saves_of(const Paths& paths, const std::string& name);
Save find_save(const std::vector<Save>& saves, const std::string& name, const std::string& at);
std::vector<SavedWindow> saved_windows(const fs::path& snapshot);
void show_history(const Paths& paths, const std::string& name, bool all);
// With no window name, let the user pick a window and version. Closing the
// picker returns nothing. Never hold a project lock while waiting for input.
std::optional<Recovery> choose_window(const std::vector<Save>& saves, const std::string& project,
                                      const std::optional<std::string>& window, const std::string& at,
                                      const std::set<std::string>& live);
}
