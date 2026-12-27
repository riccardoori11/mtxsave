#pragma once

#include <functional>
#include <string>
#include <vector>

namespace work {
struct PickerItem {
    enum class Kind { alert, running, stuck, stopped };
    std::string name;
    std::string state;
    Kind kind{Kind::stopped};
};
struct PickerPreview {
    std::string title;
    std::string text;       // Lines that may hold terminal colors, as captured by tmux.
    bool from_top{false};   // Which end to show when it doesn't fit.
};
struct PickerSource {
    std::function<void(std::vector<PickerItem>&)> refresh;  // Updates the states in place.
    std::function<PickerPreview(const PickerItem&)> preview;
};
struct PickerChoice {
    enum class Action { close, open, create };
    Action action{Action::close};
    std::string name;  // The project to open, or a name typed for a new one.
};
// Fills the terminal with a searchable list of projects and a live preview of
// the selected one, until the user chooses or closes it. Keys pressed while the
// items load aren't lost.
PickerChoice pick_project(const std::function<std::vector<PickerItem>()>& load, const PickerSource& source);
// How many columns text takes up in a terminal, without its colors.
int display_width(const std::string& text);
}
