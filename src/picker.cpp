#include "work/picker.hpp"
#include "work/style.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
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
constexpr auto preview_interval = std::chrono::milliseconds(500);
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
    explicit PickerTerminal(bool alternate) : alternate_(alternate) {
        if (!::isatty(STDOUT_FILENO) || ::tcgetattr(STDIN_FILENO, &saved_) < 0)
            throw std::runtime_error(alternate ? "Choosing a window needs a terminal. Use: mtxsave recover WINDOW [--at NUMBER]"
                                               : "The project menu needs a terminal.");
        auto raw = saved_;
        ::cfmakeraw(&raw);
        ::tcsetattr(STDIN_FILENO, TCSANOW, &raw);
        if (alternate_) write_all("\033[?1049h");
        write_all("\033[?7l\033[?1000h\033[?1006h\033[2J");
    }
    ~PickerTerminal() {
        write_all("\033[0m\033[?1006l\033[?1000l\033[?7h\033[?25h\033[2J\033[H");
        if (alternate_) write_all("\033[?1049l");
        ::tcsetattr(STDIN_FILENO, TCSANOW, &saved_);
    }
    PickerTerminal(const PickerTerminal&) = delete;
    PickerTerminal& operator=(const PickerTerminal&) = delete;
private:
    termios saved_{};
    bool alternate_;
};

// Line drawing characters, which captures hold as letters between ^N and ^O.
const char* line_drawing(char c) {
    switch (c) {
        case 'j': return "┘"; case 'k': return "┐"; case 'l': return "┌"; case 'm': return "└";
        case 'n': return "┼"; case 'q': return "─"; case 't': return "├"; case 'u': return "┤";
        case 'v': return "┴"; case 'w': return "┬"; case 'x': return "│"; case 'a': return "▒";
        case '`': return "◆"; case '~': return "·"; case 'f': return "°"; case 'g': return "±";
        case 'o': return "⎺"; case 'p': return "⎻"; case 'r': return "⎼"; case 's': return "⎽";
        case 'y': return "≤"; case 'z': return "≥"; case '{': return "π"; case '|': return "≠";
        case '}': return "£"; case '0': return "█";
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
                bool numbers = true;
                for (; end < line.size() && line[end] >= 0x20 && line[end] < 0x40; ++end)
                    numbers = numbers && (std::isdigit(static_cast<unsigned char>(line[end])) || line[end] == ';' || line[end] == ':');
                if (end >= line.size()) break;
                if (line[end] < 0x40 || line[end] > 0x7e) { i = end; continue; }  // Not a sequence after all.
                if (line[end] == 'm' && numbers) {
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
    if (text == wanted) return -1;
    const auto at = text.find(wanted);
    if (at == 0) return 0;
    if (at != std::string::npos) return std::isalnum(static_cast<unsigned char>(text[at - 1])) ? 2 : 1;
    std::size_t found = 0;
    for (const char c : text)
        if (found < wanted.size() && c == wanted[found]) ++found;
    return found == wanted.size() ? std::optional<int>(3) : std::nullopt;
}

struct Key {
    enum class Type { none, text, up, down, page_up, page_down, enter, tab, escape, backspace, control, click, end } type{Type::none};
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
            case 0x7f: case 0x08: return {Key::Type::backspace};
            case '\t': return {Key::Type::tab};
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
        // Anything else is a key pressed right after Escape.
        if (pending_[1] != '[' && pending_[1] != 'O') { pending_.erase(0, 1); return {Key::Type::escape}; }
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
    Picker(PickerMode mode, std::vector<PickerItem> items, const PickerSource& source)
        : projects_(mode == PickerMode::projects), items_(std::move(items)), source_(source) { search(); }

    PickerChoice run() {
        Keys keys;
        auto refreshed = Clock::now(), used = refreshed;
        for (;;) {
            draw();
            // Slow down when the menu was left open.
            const bool idle = Clock::now() - used > std::chrono::seconds(30);
            auto wait = idle ? std::chrono::milliseconds(5000) : preview_interval;
            // Typing shouldn't postpone updates to the pane we're watching.
            if (!idle && preview_)
                wait = std::chrono::ceil<std::chrono::milliseconds>(preview_->due - Clock::now());
            auto key = keys.next(static_cast<int>(std::max(wait, std::chrono::milliseconds::zero()).count()));
            if (key.type != Key::Type::none) used = Clock::now();
            // Handle everything typed so far before drawing again.
            for (;; key = keys.next(0)) {
                if (const auto choice = handle(key)) return *choice;
                if (!keys.waiting()) break;
            }
            if (source_.refresh && Clock::now() - refreshed > std::chrono::seconds(2)) {
                source_.refresh(items_);
                preview_.reset();
                refreshed = Clock::now();
            }
        }
    }
private:
    std::size_t rows() const { return matches_.size() + (projects_ ? 1 : 0); }
    void search() {
        std::vector<std::pair<int, std::size_t>> ranked;
        for (std::size_t i = 0; i < items_.size(); ++i)
            if (const auto rank = match(query_, items_[i].name)) ranked.emplace_back(*rank, i);
        std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        matches_.clear();
        for (const auto& [rank, index] : ranked) matches_.push_back(index);
        selected_ = first_ = 0;
    }
    std::optional<PickerChoice> choose(std::size_t row) const {
        if (row < matches_.size()) return PickerChoice{Action::open, items_[matches_[row]].name, matches_[row]};
        if (projects_) return PickerChoice{Action::create, matches_.empty() ? query_ : ""};
        return std::nullopt;
    }
    // Fills in the selected name, and keeps it selected.
    void complete() {
        if (selected_ >= matches_.size()) return;
        const auto index = matches_[selected_];
        query_ = items_[index].name;
        search();
        selected_ = static_cast<std::size_t>(std::find(matches_.begin(), matches_.end(), index) - matches_.begin());
    }
    void move_up(std::size_t count) { selected_ -= std::min(selected_, count); }
    void move_down(std::size_t count) { if (rows()) selected_ = std::min(selected_ + count, rows() - 1); }
    // As in Vim, Escape makes keys commands, and i goes back to typing a name.
    std::optional<PickerChoice> handle(const Key& key) {
        const auto page = static_cast<std::size_t>(std::max(list_height_, 2));
        const bool after_g = std::exchange(after_g_, false);
        switch (key.type) {
            case Key::Type::end: return PickerChoice{};
            case Key::Type::enter: return choose(selected_);
            case Key::Type::up: if (rows()) selected_ = (selected_ + rows() - 1) % rows(); break;
            case Key::Type::down: if (rows()) selected_ = (selected_ + 1) % rows(); break;
            case Key::Type::page_up: move_up(page); break;
            case Key::Type::page_down: move_down(page); break;
            case Key::Type::tab: complete(); break;
            case Key::Type::escape:
                if (typing_) typing_ = false;  // Keeps the matches, to move through them.
                else if (query_.empty()) return PickerChoice{};
                else { query_.clear(); search(); }
                break;
            case Key::Type::backspace:
                if (!typing_ || query_.empty()) break;
                // A completed name can hold characters of several bytes.
                while (query_.size() > 1 && (static_cast<unsigned char>(query_.back()) & 0xc0) == 0x80) query_.pop_back();
                query_.pop_back();
                search();
                break;
            case Key::Type::control:
                if (key.text == 'c') return PickerChoice{};
                if (key.text == 'p' || key.text == 'k') return handle({Key::Type::up});
                if (key.text == 'n' || key.text == 'j') return handle({Key::Type::down});
                if (typing_) { if (key.text == 'u' || key.text == 'w') { query_.clear(); search(); } }
                else if (key.text == 'u') move_up(page / 2);
                else if (key.text == 'd') move_down(page / 2);
                else if (key.text == 'b') move_up(page);
                else if (key.text == 'f') move_down(page);
                break;
            case Key::Type::text:
                if (typing_) { query_ += key.text; search(); }
                else return command(key.text, after_g);
                break;
            case Key::Type::click:
                if (key.column > list_width_) break;
                if (key.row == 1) typing_ = true;
                if (projects_ && key.row == create_row_) return choose(matches_.size());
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
            case 'G': if (rows()) selected_ = rows() - 1; break;
            case 'l': case 'o': return choose(selected_);
            case 'i': case '/': typing_ = true; break;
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
    std::string item_line(std::size_t row) const {
        const auto& item = items_[matches_[row]];
        const bool current = row == selected_;
        const std::string number = !typing_ && row < 9 ? std::to_string(row + 1) : " ";
        const bool needs_you = item.kind == Kind::alert || item.kind == Kind::waiting;
        const std::string color = needs_you ? "\033[33m" : item.kind == Kind::stuck ? "\033[31m" : item.kind == Kind::working ? "\033[36m" :
                                  item.kind == Kind::running || item.kind == Kind::done || item.kind == Kind::missing ? "\033[32m" :
                                  item.kind == Kind::saved ? "\033[94m" : dim;
        return spread((current ? "\033[1;36m▌\033[0m " : "  ") + std::string(dim) + number + reset + "  " +
                          (current ? "\033[1m" : "") + item.name + reset,
                      color + (needs_you ? "● " : "") + item.state + reset, list_width_ - 1);
    }
    // Keep only the visible part of one capture. A fresh capture can take
    // longer than the interval itself, so start its lifetime when it arrives.
    struct SidePreview {
        std::size_t index;
        Clock::time_point due;
        std::vector<std::string> lines;
    };
    const std::vector<std::string>& side_preview(int width, int height) {
        const auto index = selected_ < matches_.size() ? matches_[selected_] : items_.size();
        if (!preview_ || preview_->index != index || Clock::now() >= preview_->due) {
            PickerPreview preview;
            if (index < items_.size()) preview = source_.preview(items_[index], index);
            else if (projects_) preview = {"New project", "Choose a folder and a name.", true};
            auto text = fit_preview(preview, width, height - 2);
            text.insert(text.begin(), {fit(preview.title, width), ""});
            text.shrink_to_fit();  // A large save can have many more lines than fit.
            preview_ = SidePreview{index, Clock::now() + preview_interval, std::move(text)};
        }
        return preview_->lines;
    }
    void draw() {
        winsize size{};
        if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) < 0 || size.ws_row == 0 || size.ws_col == 0) size = {24, 80, 0, 0};
        const int height = size.ws_row, width = size.ws_col;
        if (height != height_ || width != width_) { shown_.clear(); preview_.reset(); write_all("\033[0m\033[2J"); }
        height_ = height;
        width_ = width;

        // The preview gets what the list doesn't need, if that is enough to be useful.
        if (projects_ || !wanted_width_) {
            wanted_width_ = projects_ ? 26 : 31;
            for (const auto& item : items_) wanted_width_ = std::max(wanted_width_, columns(item.name) + columns(item.state) + 11);
        }
        list_width_ = std::min(wanted_width_, width / 2);
        if (width < 70) list_width_ = width;
        const int preview_width = width - list_width_ - 2;
        // Even in a narrow pane, show which session a saved window came from.
        const bool stacked = !projects_ && preview_width <= 0 && height >= 8;

        // Search and a rule above the list, keys below, plus two lines for creating a project.
        const int room = height - (projects_ ? 5 : 3);
        list_height_ = std::clamp(static_cast<int>(matches_.size()), 1, std::max(stacked ? room / 2 : room, 1));
        create_row_ = 3 + list_height_ + 1;
        const auto visible = static_cast<std::size_t>(list_height_);
        if (selected_ < matches_.size()) {
            if (selected_ < first_) first_ = selected_;
            if (selected_ >= first_ + visible) first_ = selected_ - visible + 1;
        } else first_ = matches_.size();  // The end of the list is next to creating a project.
        first_ = std::min(first_, matches_.size() > visible ? matches_.size() - visible : 0);

        std::vector<std::string> lines(static_cast<std::size_t>(height));
        const auto put = [&](int row, const std::string& text) {
            if (row >= 1 && row <= height) lines[static_cast<std::size_t>(row - 1)] = text;
        };
        std::string rule;
        for (int i = 0; i < list_width_ - 1; ++i) rule += "─";
        rule = dim + rule + reset;
        const auto count = std::to_string(matches_.size()) + "/" + std::to_string(items_.size());
        const auto prompt = projects_ ? "Search projects" : "Recover window";
        put(1, spread("\033[1;36m> \033[0m" + (query_.empty() ? std::string(dim) + prompt + reset : query_), dim + count, list_width_ - 1));
        put(2, rule);
        for (std::size_t i = 0; i < visible && first_ + i < matches_.size(); ++i) put(3 + static_cast<int>(i), item_line(first_ + i));
        if (matches_.empty()) put(3, fit(std::string(dim) + (items_.empty() ? "    No other projects yet" : "    No match"), list_width_ - 1));
        const char* keys = typing_ ? "Tab complete  Esc normal" : "jk move  i insert  q quit";
        const bool creating = projects_ && selected_ >= matches_.size();
        if (projects_) {
            put(create_row_ - 1, rule);
            put(create_row_, fit((creating ? "\033[1;36m▌\033[0;1m " : "  ") + std::string("+  Create project") +
                                 (matches_.empty() && !query_.empty() ? " " + query_ : ""), list_width_ - 1));
            if (create_row_ < height) put(height, fit(std::string(dim) + keys, list_width_ - 1));
        } else put(height, fit(std::string(dim) + keys, list_width_ - 1));

        if (stacked && !matches_.empty()) {
            const auto index = matches_[selected_];
            const auto preview = source_.preview(items_[index], index);
            int row = 3 + list_height_;
            put(row++, rule);
            put(row++, fit(preview.title, width - 1));
            for (const auto& line : fit_preview(preview, width - 1, height - row)) put(row++, line);
        } else if (preview_width > 0) {
            const auto& text = side_preview(preview_width, height);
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
        const int cursor = std::min(3 + columns(query_), std::max(list_width_ - 1, 1));
        write_all(output + "\033[1;" + std::to_string(cursor) + "H" + (typing_ ? "\033[?25h" : ""));
    }

    bool projects_;
    std::vector<PickerItem> items_;
    const PickerSource& source_;
    std::string query_;
    bool typing_{true}, after_g_{false};  // Insert mode or normal mode.
    std::vector<std::size_t> matches_;  // Positions in items_, best first.
    std::size_t selected_{0}, first_{0};
    int height_{0}, width_{0}, wanted_width_{0}, list_width_{0}, list_height_{0}, create_row_{0};
    std::vector<std::string> shown_;
    std::optional<SidePreview> preview_;
};
}

PickerChoice pick(PickerMode mode, const std::function<std::vector<PickerItem>()>& load, const PickerSource& source) {
    // For the width of characters. ensure_utf8_locale has picked a UTF-8 one, which may not be installed.
    if (!std::setlocale(LC_CTYPE, "")) std::setlocale(LC_CTYPE, "C.UTF-8");
    const PickerTerminal terminal(mode == PickerMode::recovery);  // First, as until then the terminal changes keys like Enter.
    return Picker(mode, load(), source).run();
}
int display_width(const std::string& text) { return columns(text); }
}
