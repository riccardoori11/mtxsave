#pragma once

#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace work {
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
    bool plain() const { return active_.empty(); }
    bool has_background() const { return active_.contains(48) || active_.contains(7); }  // Also reversed colors.
private:
    std::map<int, std::string> active_;
};
}
