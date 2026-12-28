#include "work/project.hpp"
#include "work/process.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>

namespace work {
namespace {
fs::path env_path(const char* override_name, const char* xdg, const fs::path& fallback) {
    if (const char* value = std::getenv(override_name); value && *value)
        return fs::absolute(value).lexically_normal();
    if (const char* value = std::getenv(xdg); value && *value) {
        if (!fs::path(value).is_absolute())
            throw std::runtime_error(std::string(xdg) + " must be an absolute path.");
        return fs::path(value) / "mtxsave";
    }
    return fallback / "mtxsave";
}
bool identifier_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
}
}

std::string trim(std::string text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}
bool is_valid_name(const std::string& name) {
    return !name.empty() && name.size() <= 48 &&
        ((name[0] >= 'a' && name[0] <= 'z') || (name[0] >= 'A' && name[0] <= 'Z') ||
         (name[0] >= '0' && name[0] <= '9')) &&
        std::all_of(name.begin(), name.end(), identifier_char);
}
void validate_name(const std::string& name) {
    if (!is_valid_name(name))
        throw std::runtime_error("Project names must be 1–48 letters, digits, underscores or hyphens, starting with a letter or digit.");
}
Paths Paths::from_environment() {
    const char* raw_home = std::getenv("HOME");
    if (!raw_home || !*raw_home) throw std::runtime_error("HOME is not set.");
    const fs::path user_home(raw_home);
    return {env_path("MTXSAVE_CONFIG_HOME", "XDG_CONFIG_HOME", user_home / ".config"),
            env_path("MTXSAVE_STATE_HOME", "XDG_STATE_HOME", user_home / ".local/state")};
}
fs::path Paths::project(const std::string& name) const { return config / "projects" / (name + ".conf"); }
fs::path Paths::project_state(const std::string& name) const { return state / "projects" / name; }
fs::path Paths::snapshots(const std::string& name) const { return project_state(name) / "resurrect"; }

std::string read_file(const fs::path& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("Cannot read " + path.string());
    std::ostringstream out;
    out << in.rdbuf();
    if (in.bad()) throw std::runtime_error("Read failed: " + path.string());
    return out.str();
}
// Returns once the content is on the disk. Closes the file. `path` is for the messages.
static void write_synced(int fd, const fs::path& path, const std::string& content) {
    bool closed = false;
    try {
        std::size_t offset = 0;
        while (offset < content.size()) {
            const auto count = ::write(fd, content.data() + offset, content.size() - offset);
            if (count < 0) {
                if (errno == EINTR) continue;
                throw std::runtime_error("Cannot write " + path.string() + ": " + std::strerror(errno));
            }
            if (count == 0) throw std::runtime_error("Short write: " + path.string());
            offset += static_cast<std::size_t>(count);
        }
        if (::fsync(fd) < 0) throw std::runtime_error("Cannot sync " + path.string());
        closed = true;
        if (::close(fd) < 0) throw std::runtime_error("Cannot close " + path.string());
    } catch (...) {
        if (!closed) ::close(fd);
        throw;
    }
}
void write_atomic(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    auto pattern = (path.parent_path() / (path.filename().string() + ".tmp.XXXXXX")).string();
    std::vector<char> bytes(pattern.begin(), pattern.end());
    bytes.push_back('\0');
    const int fd = ::mkstemp(bytes.data());
    if (fd < 0) throw std::runtime_error("Cannot create " + path.string() + ": " + std::strerror(errno));
    const fs::path temp(bytes.data());
    try {
        write_synced(fd, path, content);
        fs::rename(temp, path);
    } catch (...) {
        std::error_code ignored;
        fs::remove(temp, ignored);
        throw;
    }
}
fs::path new_version(const fs::path& path) { return path.string() + ".renaming"; }
// Waiting for the disk takes nearly all the time, and it syncs many files at once
// about as fast as one. So child processes each take a share of the files.
void write_new_versions(const std::vector<Rewrite>& files) {
    const auto write_share = [&](std::size_t share, std::size_t shares) -> std::string {  // Returns what went wrong.
        try {
            for (auto i = share; i < files.size(); i += shares) {
                const auto& [path, content, time] = files[i];
                const auto version = new_version(path);
                const int fd = ::open(version.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
                if (fd < 0) throw std::runtime_error("Cannot create " + path.string() + ": " + std::strerror(errno));
                write_synced(fd, path, content);
                fs::last_write_time(version, time);
            }
        } catch (const std::exception& error) { return error.what(); }
        return {};
    };
    int fds[2]{-1, -1};
    auto shares = std::min<std::size_t>(files.size(), 64);
    if (shares < 4 || ::pipe2(fds, O_CLOEXEC) < 0) shares = 1;
    std::vector<pid_t> children;
    while (children.size() + 1 < shares) {
        const auto pid = ::fork();
        if (pid < 0) break;  // Too many processes. The shares that are left are written below.
        if (pid == 0) {
            const auto message = write_share(children.size(), shares) + '\0';
            (void)!::write(fds[1], message.data(), message.size());
            ::_exit(0);  // Without flushing or cleaning up what belongs to the parent.
        }
        children.push_back(pid);
    }
    std::string failure;
    for (auto share = children.size(); share < shares && failure.empty(); ++share) failure = write_share(share, shares);
    if (shares > 1) {
        ::close(fds[1]);
        std::string messages;
        char buffer[4096];
        for (;;) {
            const auto count = ::read(fds[0], buffer, sizeof buffer);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) break;
            messages.append(buffer, static_cast<std::size_t>(count));
        }
        ::close(fds[0]);
        for (const auto pid : children) while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        // Each child that got to its end wrote one, which is empty if all went well.
        std::istringstream input(messages);
        std::size_t finished = 0;
        for (std::string message; std::getline(input, message, '\0'); ++finished)
            if (failure.empty()) failure = message;
        if (failure.empty() && finished < children.size()) failure = "A process that was writing files ended early.";
    }
    if (!failure.empty()) throw std::runtime_error(failure);
}

fs::path existing_project_file(const Paths& paths, const std::string& name) {
    validate_name(name);
    const auto file = paths.project(name);
    if (!fs::is_regular_file(file))
        throw std::runtime_error("Unknown project '" + name + "'. Create it with: mtxsave init " + name + " --root DIRECTORY");
    return file;
}

Project read_project(const Paths& paths, const std::string& name) {
    const auto file = existing_project_file(paths, name);
    Project result;
    result.name = name;
    std::istringstream in(read_file(file));
    std::string line;
    std::size_t line_number = 0;
    std::set<std::string> global_keys, window_names, window_keys;
    Window* window = nullptr;
    const auto fail = [&](const std::string& message) {
        throw std::runtime_error(file.string() + ":" + std::to_string(line_number) + ": " + message);
    };
    while (std::getline(in, line)) {
        ++line_number;
        if (line.find('\0') != std::string::npos) fail("NUL characters are not supported.");
        line = trim(line);
        if (line.empty() || line.front() == '#') continue;
        if (line.starts_with("[window ") && line.ends_with("]")) {
            const auto window_name = trim(line.substr(8, line.size() - 9));
            validate_name(window_name);
            if (!window_names.insert(window_name).second) fail("Duplicate window: " + window_name);
            result.windows.push_back(Window{window_name, "main-vertical", {}});
            window = &result.windows.back();
            window_keys.clear();
            continue;
        }
        const auto equal = line.find('=');
        if (equal == std::string::npos) fail("Expected key = value or [window NAME].");
        const auto key = trim(line.substr(0, equal));
        const auto value = trim(line.substr(equal + 1));
        if (!window) {
            if (!global_keys.insert(key).second) fail("Duplicate setting: " + key);
            if (key == "root") {
                if (value.empty()) fail("root cannot be empty.");
                result.root = fs::path(value);
                if (value == "~" || value.starts_with("~/"))
                    result.root = fs::path(std::getenv("HOME")) / (value.size() > 2 ? value.substr(2) : "");
                if (!result.root.is_absolute()) fail("root must be absolute (or start with ~/).");
            } else if (key == "editor_sessions") {
                if (value != "true" && value != "false") fail("editor_sessions must be true or false.");
                result.editor_sessions = value == "true";
            } else if (key == "claude_sessions") {
                if (value != "true" && value != "false") fail("claude_sessions must be true or false.");
                result.claude_sessions = value == "true";
            } else if (key == "codex_sessions") {
                if (value != "true" && value != "false") fail("codex_sessions must be true or false.");
                result.codex_sessions = value == "true";
            } else if (key == "terminal_output") {
                if (value != "true" && value != "false") fail("terminal_output must be true or false.");
                result.terminal_output = value == "true";
            } else if (key == "resurrect_processes") result.resurrect_processes = value;
            else if (key == "on_start") result.on_start = value;
            else if (key == "on_stop") result.on_stop = value;
            else fail("Unknown setting: " + key);
        } else {
            if (key == "pane") window->panes.push_back(value);
            else if (key == "layout") {
                if (!window_keys.insert(key).second) fail("Duplicate layout.");
                const std::set<std::string> layouts{"main-vertical", "main-horizontal", "even-vertical", "even-horizontal", "tiled"};
                if (!layouts.contains(value)) fail("Use main-vertical, main-horizontal, even-vertical, even-horizontal or tiled.");
                window->layout = value;
            } else fail("Unknown window setting: " + key);
        }
    }
    if (result.root.empty()) fail("Missing root setting.");
    if (result.windows.empty()) fail("At least one [window NAME] is required.");
    for (const auto& item : result.windows)
        if (item.panes.empty()) fail("Window '" + item.name + "' needs at least one pane = line.");
    return result;
}

std::string project_template(const fs::path& root, const std::string& windows) {
    return "# Project configuration for mtxsave. Values are literal; do not add quotes.\n"
           "# A blank pane value opens a shell. Edit commands to fit your project.\n"
           "# Each window starts full-screen. Add pane lines to split a window.\n"
           "root = " + root.string() + "\n"
           "editor_sessions = true\n"
           "# What was on screen is saved too, in files only you can read. To turn that off:\n"
           "# terminal_output = false\n"
           "# Don't reopen Claude Code or Codex conversations:\n"
           "# claude_sessions = false\n"
           "# codex_sessions = false\n"
           "# Optional: use resurrect's process matching syntax for additional programs.\n"
           "# resurrect_processes = nvim vim tail\n"
           "# Optional: commands to run in the root when the project starts and stops.\n"
           "# on_start = docker compose up -d\n"
           "# on_stop = docker compose down\n\n" +
           (windows.empty() ? "[window code]\npane =\n\n[window tools]\npane =\n" : windows);
}
}
