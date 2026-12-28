#include "work/history.hpp"
#include "work/picker.hpp"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <tuple>

namespace work {
std::vector<std::string> split_tabs(const std::string& line) {
    std::vector<std::string> fields;
    std::size_t start = 0;
    for (;;) {
        const auto end = line.find('\t', start);
        fields.push_back(line.substr(start, end == std::string::npos ? end : end - start));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return fields;
}
// Every save that differs from the one before is kept, for as long as the plugin
// keeps them: at least five, and all from the last 30 days.
std::vector<Save> saves_of(const Paths& paths, const std::string& name) {
    const auto folder = paths.snapshots(name);
    std::error_code error;
    const auto current = fs::canonical(folder / "last", error);
    std::vector<Save> saves;
    for (const auto& entry : fs::directory_iterator(folder, error)) {
        const auto file = entry.path().filename().string();
        const std::string prefix = "tmux_resurrect_";
        if (!entry.is_regular_file() || !file.starts_with(prefix) || !file.ends_with(".txt")) continue;
        const bool is_current = fs::canonical(entry.path(), error) == current;
        // Versions before 0.13.1 could leave an unfinished one behind.
        if (const auto text = "\n" + read_file(entry.path()); !is_current && (text.find("\npane\t") == std::string::npos || text.find("\nwindow\t") == std::string::npos)) continue;
        auto time = file.substr(prefix.size());  // YYYYMMDDTHHMMSS.txt, or YYYYMMDDTHHMMSS_NN.txt for more in that second
        const bool dated = (time.size() == 19 || (time.size() == 22 && time[15] == '_')) && time[8] == 'T' &&
                           time.find_first_not_of("0123456789T_.tx") == std::string::npos;
        if (dated)
            time = time.substr(0, 4) + "-" + time.substr(4, 2) + "-" + time.substr(6, 2) + " " +
                   time.substr(9, 2) + ":" + time.substr(11, 2) + ":" + time.substr(13, 2);
        else {
            struct stat status{};
            std::tm local{};
            char text[32]{};
            if (::stat(entry.path().c_str(), &status) == 0 && ::localtime_r(&status.st_mtime, &local))
                std::strftime(text, sizeof text, "%Y-%m-%d %H:%M:%S", &local);
            time = text;
        }
        saves.push_back({entry.path(), time, is_current});
    }
    std::sort(saves.begin(), saves.end(), [](const Save& a, const Save& b) { return std::tie(a.time, a.file) < std::tie(b.time, b.file); });
    for (std::size_t i = 0; i < saves.size(); ++i) saves[i].number = i + 1;
    return saves;
}
Save find_save(const std::vector<Save>& saves, const std::string& name, const std::string& at) {
    for (const auto& save : saves)
        if (at == std::to_string(save.number) || at == save.file.filename().string()) return save;
    throw std::runtime_error("There is no save " + at + " of " + name + ". To see them: mtxsave history " + name);
}
// Names need not be unique. A session and window index together identify the
// panes, even if several sessions all have a window called "bash".
std::vector<SavedWindow> saved_windows(const fs::path& snapshot) {
    std::map<std::string, std::vector<SavedPane>> panes;
    std::vector<SavedWindow> windows;
    std::istringstream input(read_file(snapshot));
    for (std::string line; std::getline(input, line);) {
        const auto fields = split_tabs(line);
        if (fields.size() < 3) continue;
        if (fields[0] == "pane") {
            auto& group = panes[fields[1] + "\t" + fields[2]];
            if (fields.size() != 11 || !fields[7].starts_with(':') || !fields[10].starts_with(':') ||
                (fields[8] != "0" && fields[8] != "1") || line.find('\0') != std::string::npos) {
                group.emplace_back();  // Fails validation only if this window is selected.
                continue;
            }
            group.push_back({fields[5], fields[6], fields[7].substr(1), fields[9], fields[10].substr(1), fields[8] == "1"});
        } else if (fields[0] == "window" && fields.size() >= 4) {
            const auto name = fields[3].substr(fields[3].starts_with(':') ? 1 : 0);
            if (fields.size() < 8 || line.find('\0') != std::string::npos)
                windows.push_back({fields[1], fields[2], name, "", "", false, {}});
            else windows.push_back({fields[1], fields[2], name, fields[6], fields[7], fields[5].find('Z') != std::string::npos, {}});
        }
    }
    for (auto& window : windows) window.panes = std::move(panes[window.session + "\t" + window.index]);
    return windows;
}
void show_history(const Paths& paths, const std::string& name, bool all) {
    (void)existing_project_file(paths, name);
    const auto saves = saves_of(paths, name);
    if (saves.empty()) { std::cout << name << " hasn't been saved yet.\n"; return; }
    constexpr std::size_t shown = 20;
    const auto digits = std::to_string(saves.size()).size();
    for (std::size_t i = saves.size(); i-- > 0;) {
        if (!all && saves.size() - i > shown) {
            std::cout << "and " << i + 1 << " older. To see them: mtxsave history " << name << " --all\n";
            break;
        }
        const auto windows = saved_windows(saves[i].file);
        const auto number = std::to_string(saves[i].number);
        std::cout << (saves[i].current ? "* " : "  ") << std::string(digits - number.size(), ' ') << number << "  " << saves[i].time.substr(0, 16) << "  ";
        for (std::size_t n = 0; n < windows.size(); ++n) {
            const auto count = windows[n].panes.size();
            std::cout << (n ? ", " : "") << windows[n].name << (count > 1 ? " (" + std::to_string(count) + " panes)" : "");
        }
        std::cout << "\n";
    }
    std::cout << "\nTo go back to one: mtxsave open " << name << " --at NUMBER\n";
}

namespace {
PickerPreview window_preview(const Recovery& item, bool copy) {
    const auto& window = item.window;
    const auto count = window.panes.size();
    PickerPreview preview{window.name + "   " + std::to_string(count) + (count == 1 ? " pane" : " panes"), "", true};
    preview.text = window.session + ":" + window.index + (window.zoomed ? "   zoomed" : "") + "\n" +
                   "Save " + std::to_string(item.save.number) + "   " + item.save.time + "\n";
    if (copy) preview.text += "Already open. Recover as a copy.\n";
    preview.text += "\n";
    const std::string home = std::getenv("HOME");
    for (const auto& pane : window.panes) {
        auto folder = pane.directory;
        if (folder == home || folder.starts_with(home + "/")) folder.replace(0, home.size(), "~");
        // Saved arguments can contain passwords. Show just the program.
        preview.text += (pane.active ? "\033[1;36m▌ " : "  ") + pane.index + "  " + pane.program +
                        "\033[0m   " + folder + "\n";
    }
    return preview;
}
}

std::optional<Recovery> choose_window(const std::vector<Save>& saves, const std::string& project,
                                      const std::optional<std::string>& window, const std::string& at,
                                      const std::set<std::string>& live) {
    if (saves.empty()) throw std::runtime_error(project + " hasn't been saved yet. Save it with: mtxsave save " + project);
    const auto number = at.empty() ? 0 : find_save(saves, project, at).number;
    const auto newest = number ? number : saves.size();
    const auto oldest = number ? number : 1;
    if (window) {
        for (std::size_t n = newest; n >= oldest; --n) {
            const auto& save = saves[n - 1];
            std::optional<Recovery> found;
            for (auto& candidate : saved_windows(save.file)) {
                if (candidate.name != *window) continue;
                if (found) throw std::runtime_error("More than one window is named '" + *window + "' in save " + std::to_string(n) +
                                                    ". Choose one with: mtxsave recover --at " + std::to_string(n) + " --project " + project);
                found = Recovery{save, std::move(candidate)};
            }
            if (found) return found;
        }
        throw std::runtime_error("No window named '" + *window + "' in " + (number ? "save " + at : "the history") +
                                 " of " + project + ". To see the windows: mtxsave history " + project);
    }

    std::vector<Recovery> choices;
    const auto load = [&] {
        // A save that only changed other windows shouldn't fill the picker
        // with identical copies of this one. Keep the newest of each run.
        std::map<std::string, std::size_t> latest;
        for (std::size_t n = newest; n >= oldest; --n) {
            const auto& save = saves[n - 1];
            for (auto& candidate : saved_windows(save.file)) {
                const auto key = candidate.session + "\t" + candidate.index;
                const auto it = latest.find(key);
                if (it != latest.end() && choices[it->second].window == candidate) continue;
                latest[key] = choices.size();
                choices.push_back({save, std::move(candidate)});
            }
        }
        if (choices.empty()) throw std::runtime_error("No saved windows in " + project + ".");
        std::stable_partition(choices.begin(), choices.end(), [&](const Recovery& item) { return !live.contains(item.window.name); });
        std::vector<PickerItem> items;
        for (const auto& item : choices) {
            const bool copy = live.contains(item.window.name);
            auto state = std::string(copy ? "copy  " : "") + "save " + std::to_string(item.save.number);
            items.push_back({item.window.name, std::move(state), copy ? PickerItem::Kind::copy : PickerItem::Kind::missing});
        }
        return items;
    };
    const PickerSource source{{}, [&](const PickerItem& item, std::size_t index) {
        return window_preview(choices[index], item.kind == PickerItem::Kind::copy);
    }};
    const auto choice = pick(PickerMode::recovery, load, source);
    if (choice.action == PickerChoice::Action::close) return std::nullopt;
    return std::move(choices[choice.index]);
}
}
