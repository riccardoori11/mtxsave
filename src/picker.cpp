#include "work/picker.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <map>
#include <optional>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include <utility>

namespace work {
namespace {
using Clock = std::chrono::steady_clock;
using Action = PickerChoice::Action;
using Kind = PickerItem::Kind;
constexpr const char* reset = "\033[0m";
constexpr const char* dim = "\033[2m";

void write_all(const std::string& text) {
    std::size_t sent = 0;
    while (sent < text.size()) {
        const auto count = ::write(STDOUT_FILENO, text.data() + sent, text.size() - sent);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return;
        sent += static_cast<std::size_t>(count);
    }
}
// Raw input, no line wrapping, and mouse clicks, for as long as this exists.
class PickerTerminal {
public:
    PickerTerminal() {
        if (::tcgetattr(STDIN_FILENO, &saved_) < 0) throw std::runtime_error("The project menu needs a terminal.");
        auto raw = saved_;
        ::cfmakeraw(&raw);
        ::tcsetattr(STDIN_FILENO, TCSANOW, &raw);
        write_all("\033[?7l\033[?1000h\033[?1006h\033[2J");
    }
    ~PickerTerminal() {
        write_all("\033[0m\033[?1006l\033[?1000l\033[?7h\033[?25h\033[2J\033[H");
        ::tcsetattr(STDIN_FILENO, TCSANOW, &saved_);
    }
    PickerTerminal(const PickerTerminal&) = delete;
    PickerTerminal& operator=(const PickerTerminal&) = delete;
private:
    termios saved_{};
};

// The colors and attributes in effect while reading captured text, which tmux
// carries over from one line to the next.
class Style {
public:
    void apply(const std::string& parameters) {
        std::vector<std::string> parts;
        std::istringstream input(parameters);
        for (std::string part; std::getline(input, part, ';');) parts.push_back(part);
        if (parts.empty()) parts.push_back("0");
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const int code = std::atoi(parts[i].c_str());
            auto text = parts[i];
            if ((code == 38 || code == 48 || code == 58) && text.find(':') == std::string::npos && i + 1 < parts.size()) {
                const std::size_t extra = parts[i + 1] == "2" ? 4 : 2;  // 2;R;G;B or 5;N
                for (std::size_t n = 0; n < extra && i + 1 < parts.size(); ++n) text += ";" + parts[++i];
            }
            if (code == 0) active_.clear();
            else if (code == 39 || code == 49 || code == 59) active_.erase(code - 1);
            else if ((code >= 30 && code <= 38) || (code >= 90 && code <= 97)) active_[38] = text;
            else if ((code >= 40 && code <= 48) || (code >= 100 && code <= 107)) active_[48] = text;
            else if (code == 22) { active_.erase(1); active_.erase(2); }
            else if (code == 24) { active_.erase(4); active_.erase(21); }
            else if (code == 25) { active_.erase(5); active_.erase(6); }
            else if (code == 55) active_.erase(53);
            else if (code >= 23 && code <= 29) active_.erase(code - 20);
            else active_[code] = text;
        }
    }
    std::string sequence() const {
        std::string result = "\033[0";
        for (const auto& [key, text] : active_) result += ";" + text;
        return result + "m";
    }
private:
    std::map<int, std::string> active_;
};

// Line drawing characters, which captures hold as letters between ^N and ^O.
const char* line_drawing(char c) {
    switch (c) {
        case 'j': return "┘"; case 'k': return "┐"; case 'l': return "┌"; case 'm': return "└";
        case 'n': return "┼"; case 'q': return "─"; case 't': return "├"; case 'u': return "┤";
        case 'v': return "┴"; case 'w': return "┬"; case 'x': return "│"; case 'a': return "▒";
        case '`': return "◆"; case '~': return "·"; case 'f': return "°"; case 'g': return "±";
        default: return nullptr;
    }
}
// Cuts one line to `width` columns and keeps nothing but text and colors, so
// that it can't disturb the rest of the screen. Updates `style` with the whole line.
std::string fit(const std::string& line, int width, Style& style, int* used = nullptr) {
    std::string result = style.sequence();
    int column = 0;
    bool drawing = false, full = false;
    std::mbstate_t state{};
    for (std::size_t i = 0; i < line.size();) {
        const char c = line[i];
        if (c == '\033') {
            if (i + 1 >= line.size()) break;
            if (line[i + 1] == '[') {
                auto end = i + 2;
                while (end < line.size() && (line[end] < 0x40 || line[end] > 0x7e)) ++end;
                if (end >= line.size()) break;
                if (line[end] == 'm') {
                    style.apply(line.substr(i + 2, end - i - 2));
                    if (!full) result += style.sequence();
                }
                i = end + 1;
            } else if (line[i + 1] == ']') {  // Such as a link: runs to BEL or ESC backslash.
                auto end = i + 2;
                while (end < line.size() && line[end] != '\a' && line[end] != '\033') ++end;
                i = end + (end < line.size() && line[end] == '\033' ? 2 : 1);
            } else i += 2;
            continue;
        }
        if (c == '\016' || c == '\017') { drawing = c == '\016'; ++i; continue; }
        wchar_t wide{};
        auto length = std::mbrtowc(&wide, line.data() + i, line.size() - i, &state);
        if (length == static_cast<std::size_t>(-1) || length == static_cast<std::size_t>(-2) || length == 0) {
            state = {};
            ++i;
            continue;
        }
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) { i += length; continue; }
        const int cells = std::max(::wcwidth(wide) < 0 ? 1 : ::wcwidth(wide), 0);
        if (column + cells > width) full = true;
        if (!full) {
            const char* symbol = drawing ? line_drawing(c) : nullptr;
            result += symbol ? std::string(symbol) : line.substr(i, length);
            column += cells;
        }
        i += length;
    }
    if (used) *used = column;
    return result + reset;
}
std::string fit(const std::string& line, int width) {
    Style style;
    return fit(line, width, style);
}
int columns(const std::string& text) {
    Style style;
    int used = 0;
    (void)fit(text, 10000, style, &used);
    return used;
}
std::vector<std::string> fit_preview(const PickerPreview& preview, int width, int height) {
    std::vector<std::string> lines;
    std::istringstream input(preview.text);
    Style style;
    std::size_t last = 0;
    for (std::string line; std::getline(input, line);) {
        int used = 0;
        lines.push_back(fit(line, width, style, &used));
        if (line.find_first_not_of(" \r") != std::string::npos && used > 0) last = lines.size();
    }
    lines.resize(last);
    const auto room = static_cast<std::size_t>(std::max(height, 0));
    if (lines.size() > room) {
        if (preview.from_top) lines.resize(room);
        else lines.erase(lines.begin(), lines.end() - static_cast<std::ptrdiff_t>(room));
    }
    return lines;
}

// How well a name matches: lower is better, nothing if it doesn't. The letters
// must appear in order, but not necessarily next to each other.
std::optional<int> match(const std::string& query, const std::string& name) {
    const auto lower = [](std::string text) {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return text;
    };
    const auto wanted = lower(query), text = lower(name);
    const auto at = text.find(wanted);
    if (at == 0) return 0;
    if (at != std::string::npos) return std::isalnum(static_cast<unsigned char>(text[at - 1])) ? 2 : 1;
    std::size_t found = 0;
    for (const char c : text)
        if (found < wanted.size() && c == wanted[found]) ++found;
    return found == wanted.size() ? std::optional<int>(3) : std::nullopt;
}

struct Key {
    enum class Type { none, text, up, down, page_up, page_down, enter, escape, backspace, control, click, end } type{Type::none};
    char text{};
    int row{}, column{};
};
class Keys {
public:
    // Waits up to `timeout` milliseconds for a key.
    Key next(int timeout) {
        if (pending_.empty() && !fill(timeout)) return {ended_ ? Key::Type::end : Key::Type::none};
        const char c = pending_.front();
        if (c == '\033') return escape();
        pending_.erase(0, 1);
        switch (c) {
            case '\r': return {Key::Type::enter};
            case 0x03: return {Key::Type::escape};               // Ctrl-C
            case 0x7f: case 0x08: return {Key::Type::backspace};
            case '\t': return {Key::Type::down};
            default: break;
        }
        if (c > ' ' && c < 0x7f) return {Key::Type::text, c};
        if (c > 0 && c < ' ') return {Key::Type::control, static_cast<char>(c + '`')};  // Ctrl-A is a, and so on.
        return {};
    }
    bool waiting() const { return !pending_.empty(); }
private:
    bool fill(int timeout) {
        pollfd input{STDIN_FILENO, POLLIN, 0};
        if (::poll(&input, 1, timeout) <= 0) return false;
        char buffer[256];
        const auto count = ::read(STDIN_FILENO, buffer, sizeof buffer);
        if (count <= 0) { ended_ = count == 0 || errno != EINTR; return false; }
        pending_.append(buffer, static_cast<std::size_t>(count));
        return true;
    }
    Key escape() {
        // The rest of a sequence follows at once; the Escape key comes alone.
        if (pending_.size() == 1 && !fill(30)) { pending_.clear(); return {Key::Type::escape}; }
        if (pending_[1] == '\033') { pending_.erase(0, 1); return {Key::Type::escape}; }
        if (pending_[1] != '[' && pending_[1] != 'O') { pending_.erase(0, 2); return {}; }
        std::size_t end = 2;
        for (;; ++end) {
            if (end >= pending_.size() && !fill(30)) { pending_.clear(); return {}; }
            if (pending_[end] >= 0x40 && pending_[end] <= 0x7e) break;
        }
        const auto body = pending_.substr(2, end - 2);
        const char last = pending_[end];
        pending_.erase(0, end + 1);
        if (last == 'A') return {Key::Type::up};
        if (last == 'B') return {Key::Type::down};
        if (last == '~' && body == "5") return {Key::Type::page_up};
        if (last == '~' && body == "6") return {Key::Type::page_down};
        if (last == 'M' && body.starts_with("<")) {
            int button = 0, x = 0, y = 0;
            if (std::sscanf(body.c_str(), "<%d;%d;%d", &button, &x, &y) != 3) return {};
            if (button == 64) return {Key::Type::up};
            if (button == 65) return {Key::Type::down};
            if (button == 0) return {Key::Type::click, {}, y, x};
        }
        return {};
    }
    std::string pending_;
    bool ended_{false};
};

class Picker {
public:
    Picker(std::vector<PickerItem> items, const PickerSource& source) : items_(std::move(items)), source_(source) { search(); }

    PickerChoice run() {
        const PickerTerminal terminal;
        Keys keys;
        auto refreshed = Clock::now();
        for (;;) {
            draw();
            auto key = keys.next(500);
            // Handle everything typed so far before drawing again.
            for (;; key = keys.next(0)) {
                if (const auto choice = handle(key)) return *choice;
                if (!keys.waiting()) break;
            }
            if (Clock::now() - refreshed > std::chrono::seconds(2)) {
                source_.refresh(items_);
                refreshed = Clock::now();
            }
        }
    }
private:
    // The rows are the matching projects, then the one for creating a project.
    std::size_t rows() const { return matches_.size() + 1; }
    void search() {
        std::vector<std::pair<int, std::size_t>> ranked;
        for (std::size_t i = 0; i < items_.size(); ++i)
            if (const auto rank = match(query_, items_[i].name)) ranked.emplace_back(*rank, i);
        std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        matches_.clear();
        for (const auto& [rank, index] : ranked) matches_.push_back(index);
        selected_ = first_ = 0;
    }
    PickerChoice choose(std::size_t row) const {
        if (row < matches_.size()) return {Action::open, items_[matches_[row]].name};
        return {Action::create, matches_.empty() ? query_ : ""};
    }
    void move_up(std::size_t count) { selected_ -= std::min(selected_, count); }
    void move_down(std::size_t count) { selected_ = std::min(selected_ + count, rows() - 1); }
    // As in Vim, keys are commands until / starts a search.
    std::optional<PickerChoice> handle(const Key& key) {
        const auto page = static_cast<std::size_t>(std::max(list_height_, 2));
        const bool after_g = std::exchange(after_g_, false);
        switch (key.type) {
            case Key::Type::end: return PickerChoice{};
            case Key::Type::enter: return choose(selected_);
            case Key::Type::up: selected_ = (selected_ + rows() - 1) % rows(); break;
            case Key::Type::down: selected_ = (selected_ + 1) % rows(); break;
            case Key::Type::page_up: move_up(page); break;
            case Key::Type::page_down: move_down(page); break;
            case Key::Type::escape:
                if (searching_) searching_ = false;  // Keeps the matches, to move through them.
                else if (query_.empty()) return PickerChoice{};
                else { query_.clear(); search(); }
                break;
            case Key::Type::backspace:
                if (!searching_) break;
                if (query_.empty()) searching_ = false;
                else { query_.pop_back(); search(); }
                break;
            case Key::Type::control:
                if (key.text == 'c') return PickerChoice{};
                if (key.text == 'p' || key.text == 'k') return handle({Key::Type::up});
                if (key.text == 'n' || key.text == 'j') return handle({Key::Type::down});
                if (searching_) { if (key.text == 'u' || key.text == 'w') { query_.clear(); search(); } }
                else if (key.text == 'u') move_up(page / 2);
                else if (key.text == 'd') move_down(page / 2);
                else if (key.text == 'b') move_up(page);
                else if (key.text == 'f') move_down(page);
                break;
            case Key::Type::text:
                if (searching_) { query_ += key.text; search(); }
                else return command(key.text, after_g);
                break;
            case Key::Type::click:
                if (key.column > list_width_) break;
                if (key.row == 1) searching_ = true;
                if (key.row == create_row_) return choose(matches_.size());
                if (key.row >= 3 && key.row < 3 + list_height_)
                    if (const auto row = first_ + static_cast<std::size_t>(key.row - 3); row < matches_.size()) return choose(row);
                break;
            case Key::Type::none: after_g_ = after_g; break;
        }
        return std::nullopt;
    }
    std::optional<PickerChoice> command(char key, bool after_g) {
        switch (key) {
            case 'j': return handle({Key::Type::down});
            case 'k': return handle({Key::Type::up});
            case 'g': if (after_g) selected_ = 0; else after_g_ = true; break;
            case 'G': selected_ = rows() - 1; break;
            case 'l': case 'o': return choose(selected_);
            case '/': case 'i': searching_ = true; break;
            case 'c': return choose(matches_.size());
            case 'q': return PickerChoice{};
            default:
                if (key >= '1' && key <= '9' && static_cast<std::size_t>(key - '1') < matches_.size())
                    return choose(static_cast<std::size_t>(key - '1'));
        }
        return std::nullopt;
    }
    // Left text and right text on one line, shortening the left one if needed.
    static std::string spread(const std::string& left, const std::string& right, int width) {
        const int right_width = std::min(columns(right), std::max(width - 8, 0));
        const int left_width = std::max(width - right_width - 1, 0);
        const int gap = std::max(width - std::min(columns(left), left_width) - right_width, 0);
        return fit(left, left_width) + std::string(static_cast<std::size_t>(gap), ' ') + fit(right, right_width);
    }
    std::string project_line(std::size_t row) const {
        const auto& item = items_[matches_[row]];
        const bool current = row == selected_;
        const std::string number = !searching_ && row < 9 ? std::to_string(row + 1) : " ";
        const std::string color = item.kind == Kind::alert ? "\033[33m" : item.kind == Kind::running ? "\033[32m" : dim;
        return spread((current ? "\033[1;36m▌\033[0m " : "  ") + std::string(dim) + number + reset + "  " +
                          (current ? "\033[1m" : "") + item.name + reset,
                      color + (item.kind == Kind::alert ? "● " : "") + item.state + reset, list_width_ - 1);
    }
    void draw() {
        winsize size{};
        if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) < 0 || size.ws_row == 0 || size.ws_col == 0) size = {24, 80, 0, 0};
        const int height = size.ws_row, width = size.ws_col;
        if (height != height_ || width != width_) { shown_.clear(); write_all("\033[0m\033[2J"); }
        height_ = height;
        width_ = width;

        // The preview gets what the list doesn't need, if that is enough to be useful.
        int wanted = 26;
        for (const auto& item : items_) wanted = std::max(wanted, columns(item.name) + columns(item.state) + 11);
        list_width_ = std::min(wanted, width / 2);
        if (width < 70) list_width_ = width;
        const int preview_width = width - list_width_ - 2;

        // The search and a line at the top; a line, creating a project, and the keys at the bottom.
        list_height_ = std::clamp(static_cast<int>(matches_.size()), 1, std::max(height - 5, 1));
        create_row_ = 3 + list_height_ + 1;
        const auto visible = static_cast<std::size_t>(list_height_);
        if (selected_ < matches_.size()) {
            if (selected_ < first_) first_ = selected_;
            if (selected_ >= first_ + visible) first_ = selected_ - visible + 1;
        }
        first_ = std::min(first_, matches_.size() > visible ? matches_.size() - visible : 0);

        std::vector<std::string> lines(static_cast<std::size_t>(height));
        const auto put = [&](int row, const std::string& text) {
            if (row >= 1 && row <= height) lines[static_cast<std::size_t>(row - 1)] = text;
        };
        std::string rule;
        for (int i = 0; i < list_width_ - 1; ++i) rule += "─";
        rule = dim + rule + reset;
        const auto count = std::to_string(matches_.size()) + "/" + std::to_string(items_.size());
        put(1, spread("\033[1;36m/ \033[0m" + (query_.empty() ? std::string(dim) + "Search projects" + reset : query_), dim + count, list_width_ - 1));
        put(2, rule);
        for (std::size_t i = 0; i < visible && first_ + i < matches_.size(); ++i) put(3 + static_cast<int>(i), project_line(first_ + i));
        if (matches_.empty()) put(3, fit(std::string(dim) + (items_.empty() ? "    No other projects yet" : "    No match"), list_width_ - 1));
        put(create_row_ - 1, rule);
        const bool creating = selected_ >= matches_.size();
        put(create_row_, fit((creating ? "\033[1;36m▌\033[0;1m " : "  ") + std::string("+  Create project") +
                             (matches_.empty() && !query_.empty() ? " " + query_ : ""), list_width_ - 1));
        if (create_row_ < height) put(height, fit(std::string(dim) + (searching_ ? "Enter open  Esc done" : "jk move  / search  q quit"), list_width_ - 1));

        if (preview_width > 0) {
            PickerPreview preview;
            if (!creating) preview = source_.preview(items_[matches_[selected_]]);
            else preview = {"New project", "Choose a folder and a name.", true};
            auto text = fit_preview(preview, preview_width, height - 2);
            text.insert(text.begin(), {fit(preview.title, preview_width), ""});
            for (int row = 1; row <= height; ++row) {
                const auto index = static_cast<std::size_t>(row - 1);
                lines[index] += "\033[" + std::to_string(list_width_) + "G" + dim + (row == 2 ? "├" : "│") + reset;
                if (row == 2) {
                    lines[index] += dim;
                    for (int i = 0; i < preview_width + 2; ++i) lines[index] += "─";
                    lines[index] += reset;
                } else if (index < text.size()) lines[index] += " " + text[index];
            }
        }
        // Only send what changed, so nothing flickers.
        std::string output = "\033[?25l";
        shown_.resize(lines.size());
        for (std::size_t i = 0; i < lines.size(); ++i) {
            if (lines[i] == shown_[i]) continue;
            output += "\033[" + std::to_string(i + 1) + ";1H\033[0m\033[K" + lines[i];
        }
        shown_ = std::move(lines);
        const int cursor = std::min(3 + static_cast<int>(query_.size()), std::max(list_width_ - 1, 1));
        write_all(output + "\033[1;" + std::to_string(cursor) + "H" + (searching_ ? "\033[?25h" : ""));
    }

    std::vector<PickerItem> items_;
    const PickerSource& source_;
    std::string query_;
    bool searching_{false}, after_g_{false};
    std::vector<std::size_t> matches_;  // Positions in items_, best first.
    std::size_t selected_{0}, first_{0};
    int height_{0}, width_{0}, list_width_{0}, list_height_{0}, create_row_{0};
    std::vector<std::string> shown_;
};
}

PickerChoice pick_project(std::vector<PickerItem> items, const PickerSource& source) {
    // For the width of characters. ensure_utf8_locale has picked a UTF-8 one, which may not be installed.
    if (!std::setlocale(LC_CTYPE, "")) std::setlocale(LC_CTYPE, "C.UTF-8");
    return Picker(std::move(items), source).run();
}
}
