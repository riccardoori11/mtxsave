#pragma once

#include <functional>
#include <string>
#include <vector>

namespace work {
enum class PickerMode { projects, recovery };
struct PickerItem {
    enum class Kind { alert, waiting, working, done, running, stuck, saved, stopped, missing, copy };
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
    std::function<PickerPreview(const PickerItem&, std::size_t)> preview;
};
struct PickerChoice {
    enum class Action { close, open, create };
    Action action{Action::close};
    std::string name;  // The project to open, or a name typed for a new one.
    std::size_t index{};  // Original position, even for windows with identical names.
};
// Keys pressed while the items load aren't lost.
PickerChoice pick(PickerMode mode, const std::function<std::vector<PickerItem>()>& load, const PickerSource& source);
// How many columns text takes up in a terminal, without its colors.
int display_width(const std::string& text);
}
