#include "work/agents.hpp"
#include "work/codex.hpp"
#include "work/history.hpp"
#include "work/picker.hpp"
#include "work/process.hpp"
#include "work/project.hpp"
#include "work/style.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <csignal>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <poll.h>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <thread>
#include <tuple>
#include <vector>
#include <unistd.h>

namespace work {
namespace {
constexpr const char* version = "0.19.0";
// mtxsave keeps its own files private, but that must not reach what the user
// runs or creates. This restores the umask mtxsave was started with.
mode_t user_umask = 0022;  // Set at startup.
class UserUmask {
public:
    UserUmask() : previous_(::umask(user_umask)) {}
    ~UserUmask() { ::umask(previous_); }
    UserUmask(const UserUmask&) = delete;
    UserUmask& operator=(const UserUmask&) = delete;
private:
    mode_t previous_;
};
// Set for on_start and on_stop commands: which project, and the process holding its lock.
constexpr const char* command_variable = "MTXSAVE_COMMAND_OF";
bool inside_command_of(const std::string& name) {
    const char* value = std::getenv(command_variable);  // NAME:PID
    if (!value || !std::string(value).starts_with(name + ":")) return false;
    const auto pid = std::atoi(value + name.size() + 1);
    return pid > 1 && ::kill(pid, 0) == 0;  // Something it left in the background may outlive it.
}
int notice_fd = STDERR_FILENO;  // Where to say what is being waited for, even if errors are collected.
class FileLock {
public:
    explicit FileLock(const fs::path& file, const std::string& own_command_of = "") {
        fs::create_directories(file.parent_path());
        fd_ = ::open(file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (fd_ < 0) throw std::runtime_error("Cannot open lock " + file.string() + ": " + std::strerror(errno));
        int waited = 0;
        while (::flock(fd_, waited < 100 ? LOCK_EX | LOCK_NB : LOCK_EX) < 0) {
            if (errno == EINTR) continue;
            if (errno == EWOULDBLOCK) {
                if (waited == 0 && !own_command_of.empty() && inside_command_of(own_command_of)) {
                    ::close(fd_); fd_ = -1;
                    throw std::runtime_error("An on_start or on_stop command of " + own_command_of + " can't open, save, stop or change " + own_command_of + " itself.");
                }
                // Hooks run this without a terminal, and must stay silent.
                if (waited == 99 && !own_command_of.empty() && ::isatty(notice_fd)) {
                    const auto notice = "Waiting for another mtxsave command on " + own_command_of + " to finish...\n";
                    (void)!::write(notice_fd, notice.data(), notice.size());
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(++waited < 20 ? 2 : 10));
                continue;
            }
            ::close(fd_); fd_ = -1;
            throw std::runtime_error("Cannot lock " + file.string());
        }
    }
    ~FileLock() { if (fd_ >= 0) ::close(fd_); }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
private:
    int fd_{-1};
};
class ProjectLock : public FileLock {
public:
    ProjectLock(const Paths& paths, const std::string& name) : FileLock(paths.project_state(name) / "lock", name) {}
};

std::vector<std::string> tmux_args(const std::string& name, std::vector<std::string> args) {
    std::vector<std::string> result{"tmux", "-L", "mtxsave-" + name};
    result.insert(result.end(), args.begin(), args.end());
    return result;
}
const Environment clean_tmux{{"TMUX", std::nullopt}, {"TMUX_PANE", std::nullopt}};
ProcessResult tmux(const std::string& name, std::vector<std::string> args,
                   OutputCapture capture = OutputCapture::diagnostic, std::optional<std::chrono::milliseconds> timeout = std::nullopt) {
    return run(tmux_args(name, std::move(args)), capture, clean_tmux, timeout);
}
// A tmux server that is suspended or stuck accepts commands but never answers.
constexpr std::chrono::milliseconds answer_time{2000};
enum class Socket { closed, open, suspended };
// Whether something listens on the socket of a project, which is much cheaper than
// starting tmux. A suspended server, for example by kill -STOP, accepts connections but
// never answers. Its state shows that at once. One that is only busy counts as open.
Socket socket_of(const std::string& name, std::chrono::milliseconds patience = answer_time) {
    std::error_code error;
    fs::path folder;
    if (const char* value = std::getenv("TMUX_TMPDIR"); value && *value) folder = fs::canonical(value, error);
    if (folder.empty()) folder = "/tmp";
    folder /= "tmux-" + std::to_string(::getuid());
    const auto path = (folder / ("mtxsave-" + name)).string();
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (!fs::is_directory(folder, error) || path.size() >= sizeof address.sun_path) return Socket::open;  // Let tmux decide.
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return Socket::open;
    // EAGAIN: over a hundred connections wait for the server already. A busy one gets to
    // them, but for a suspended one this would take forever.
    const auto give_up = std::chrono::steady_clock::now() + patience;
    int failed = 0;
    while ((failed = ::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof address) < 0 ? errno : 0) == EAGAIN &&
           std::chrono::steady_clock::now() < give_up) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    auto found = Socket::open;
    ucred server{};
    socklen_t size = sizeof server;
    if (failed == ENOENT || failed == ECONNREFUSED) found = Socket::closed;
    else if (failed == EAGAIN) found = Socket::suspended;
    else if (failed == 0 && ::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &server, &size) == 0 && server.pid > 0 &&
             process_suspended(std::to_string(server.pid))) found = Socket::suspended;
    ::close(fd);
    return found;
}
// Whether it is worth asking tmux about a project, for going through all projects.
// Before changing or deleting anything, use running instead.
bool may_be_running(const std::string& name) { return socket_of(name) != Socket::closed; }
[[noreturn]] void not_responding(const std::string& name) {
    throw std::runtime_error("The tmux server of '" + name + "' isn't responding. It may be suspended, or very busy.\n"
                             "To see it: pgrep -af 'tmux -L mtxsave-" + name + " '");
}
// Returns whether it runs.
bool require_answer(const std::string& name) {
    if (socket_of(name) == Socket::suspended) not_responding(name);
    const auto result = tmux(name, {"has-session"}, OutputCapture::diagnostic, 2 * answer_time);
    if (result.timed_out) not_responding(name);
    return result.exit_code == 0;
}
void require_executable(const std::string& name) {
    if (!executable(name)) throw std::runtime_error("Missing dependency: " + name + ". Install it and make sure it is on PATH.");
}
void check(const ProcessResult& result, const std::string& context) {
    if (result.exit_code != 0)
        throw std::runtime_error(context + " (exit " + std::to_string(result.exit_code) + ")\n" + trim(result.output));
}
void tmux_check(const std::string& name, std::vector<std::string> args, const std::string& context) {
    check(tmux(name, std::move(args)), context);
}
bool running(const std::string& name) {
    if (socket_of(name) == Socket::suspended) not_responding(name);  // Instead of waiting for it forever.
    return tmux(name, {"has-session"}).exit_code == 0;
}

bool is_resurrect_checkout(const fs::path& dir) {
    return fs::is_regular_file(dir / "resurrect.tmux") && fs::is_regular_file(dir / "scripts/save.sh") &&
           fs::is_regular_file(dir / "scripts/restore.sh");
}
// The copy installed with mtxsave, or in a source tree the vendored one.
fs::path bundled_plugin() {
    const auto prefix = fs::read_symlink("/proc/self/exe").parent_path().parent_path();
    for (const auto& dir : {prefix / "share/mtxsave/tmux-resurrect", prefix / "third_party/tmux-resurrect"})
        if (is_resurrect_checkout(dir)) return dir;
    return {};
}
// Finds tmux-resurrect: MTXSAVE_RESURRECT_DIR, then the copy installed with
// mtxsave (or, in a source tree, the vendored one), then the usual plugin folders.
std::optional<fs::path> plugin_directory() {
    if (const char* path = std::getenv("MTXSAVE_RESURRECT_DIR"); path && *path) {
        const auto dir = fs::absolute(path);
        if (is_resurrect_checkout(dir)) return dir;
        throw std::runtime_error("MTXSAVE_RESURRECT_DIR does not point to a tmux-resurrect checkout: " + dir.string());
    }
    const auto prefix = fs::read_symlink("/proc/self/exe").parent_path().parent_path();
    std::vector<fs::path> candidates{prefix / "share/mtxsave/tmux-resurrect", prefix / "third_party/tmux-resurrect"};
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg)
        candidates.push_back(fs::path(xdg) / "tmux/plugins/tmux-resurrect");
    const fs::path user_home(std::getenv("HOME"));
    candidates.push_back(user_home / ".tmux/plugins/tmux-resurrect");
    candidates.push_back(user_home / ".config/tmux/plugins/tmux-resurrect");
    for (const auto& dir : candidates)
        if (is_resurrect_checkout(dir)) return dir;
    return std::nullopt;
}
fs::path require_plugin() {
    const auto dir = plugin_directory();
    if (!dir) throw std::runtime_error("tmux-resurrect was not found. It is installed with mtxsave; if you moved the binary, "
                                       "reinstall it, install tmux-resurrect under ~/.tmux/plugins/tmux-resurrect, or set MTXSAVE_RESURRECT_DIR.");
    require_executable("bash");
    return *dir;
}
std::string own_executable() {
    return fs::read_symlink("/proc/self/exe").string();
}
std::string save_command(const Paths& paths, const std::string& name, const fs::path& plugin) {
    return "env MTXSAVE_CONFIG_HOME=" + shell_quote(paths.config.string()) +
           " MTXSAVE_STATE_HOME=" + shell_quote(paths.state.string()) +
           " MTXSAVE_RESURRECT_DIR=" + shell_quote(plugin.string()) + " " +
           shell_quote(own_executable()) + " save " + shell_quote(name) + " --quiet";
}
// This program as a shell command, keeping any mtxsave settings that are in effect.
std::string own_command() {
    std::string command = "env";
    for (const char* variable : {"MTXSAVE_CONFIG_HOME", "MTXSAVE_STATE_HOME", "MTXSAVE_RESURRECT_DIR"})
        if (const char* value = std::getenv(variable); value && *value)
            command += std::string(" ") + variable + "=" + shell_quote(fs::absolute(value).string());
    return command + " " + shell_quote(own_executable());
}
// tmux puts a backslash before those in the names of sessions and windows, and
// some versions before other characters.
std::string without_escapes(const std::string& name) {
    std::string result;
    for (std::size_t i = 0; i < name.size(); ++i)
        if (name[i] != '\\' || ++i < name.size()) result += name[i];
    return result;
}
// Protects text from tmux format expansion, where # is special.
std::string format_escape(const std::string& text) {
    std::string result;
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] != '#') { result += text[i++]; continue; }
        const auto end = std::min(text.find_first_not_of('#', i), text.size());
        // tmux leaves #[ alone, however many # there are.
        result.append(end < text.size() && text[end] == '[' ? end - i : 2 * (end - i), '#');
        i = end;
    }
    return result;
}
// An argument that ends with ; would end the tmux command there.
std::string argument_escape(std::string argument) {
    if (argument.ends_with(';')) argument.insert(argument.size() - 1, "\\");
    return argument;
}
// The project whose tmux server this process runs in, if any.
std::optional<std::string> enclosing_project() {
    const char* value = std::getenv("TMUX");  // SOCKET,PID,SESSION
    if (!value) return std::nullopt;
    auto socket = std::string(value);
    socket = socket.substr(socket.rfind('/') + 1);
    socket = socket.substr(0, socket.find(','));
    const std::string prefix = "mtxsave-";
    if (!socket.starts_with(prefix) || !is_valid_name(socket.substr(prefix.size()))) return std::nullopt;
    return socket.substr(prefix.size());
}
constexpr const char* menu_key = "C-p";
constexpr const char* back_key = "L";  // Where tmux switches to the last session, which a project has no use for.
constexpr const char* recover_key = "U";
// Configured project names in sorted order. Files with invalid names are skipped,
// with a warning unless `warn` is false.
std::vector<std::string> configured_projects(const Paths& paths, bool warn) {
    std::vector<std::string> names;
    const auto dir = paths.config / "projects";
    if (!fs::is_directory(dir)) return names;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".conf") continue;
        auto name = entry.path().stem().string();
        if (is_valid_name(name)) names.push_back(std::move(name));
        else if (warn) std::cerr << "mtxsave: Skipping " << entry.path().string() << ": invalid project name\n";
    }
    std::sort(names.begin(), names.end());
    return names;
}
// Alerts: tmux marks a window that rings the bell while nobody is looking at it,
// and clears the mark once it is visited. Every project has its own server, so
// mtxsave passes the marks on: hooks run refresh_alerts when they change, which
// puts the names of ringing projects in the status line of all the others. Claude Code
// and Codex needn't ring: while a project is on screen, its status line keeps
// "mtxsave watch" running, which notices when one of them is done or waits.
constexpr const char* alerts_option = "@mtxsave_alerts";    // What the status line shows.
constexpr const char* ringing_option = "@mtxsave_ringing";  // Whether this server has marked windows.
constexpr const char* previous_option = "@mtxsave_previous";  // The project a switch came from.
constexpr const char* configured_option = "@mtxsave_alerts_configured";
constexpr const char* alerts_version = "2";                 // The value of configured_option. Changes with what is configured.
constexpr const char* watch_option = "@mtxsave_watch";      // The command that the status line runs.
constexpr const char* alert_hook_index = "[1977]";          // Leaves room for hooks in the user's tmux.conf.

struct RingingWindow { std::string id, name; };
// Whether any window rings now, which ringing_option remembers from the last time.
constexpr const char* rings_format = "#{m:*1*,#{S:#{W:#{window_bell_flag}}}}";
struct ServerState {
    bool running{false}, alerts_configured{false}, stuck{false};  // Stuck: it doesn't answer.
    bool attached{false}, quiet{false};  // On screen somewhere, and bell-action none, which turns alerts off.
    std::int64_t arrived{0};  // When a terminal last came to it, in seconds since 1970.
    std::string alerts;  // The value of alerts_option.
    std::vector<RingingWindow> ringing;
    bool needs_agent_alerts() const { return running && !quiet && !attached; }
};
// Asks everything in one command. Also updates ringing_option, in the same step so
// that no change is missed in between, but only if it is out of date: setting an
// option makes tmux redraw every client. Asks all projects at the same time.
std::vector<ServerState> server_states(const std::vector<std::string>& names, std::chrono::milliseconds timeout = answer_time) {
    std::vector<ServerState> states(names.size());
    std::vector<std::size_t> asked;
    std::vector<std::vector<std::string>> commands;
    const std::string rings = rings_format;
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto socket = socket_of(names[i], timeout);
        states[i].stuck = socket == Socket::suspended;
        if (socket != Socket::open) continue;
        asked.push_back(i);
        commands.push_back(tmux_args(names[i], {
            "if-shell", "-F", std::string("#{!=:#{") + ringing_option + "}," + rings + "}",
                std::string("set-option -gF ") + ringing_option + " " + tmux_quote(rings), ";",
            "display-message", "-p", std::string("#{?#{m:*[1-9]*,#{S:#{session_attached}}},1,0} #{?#{==:#{bell-action},none},1,0} /#{S:#{session_last_attached}/} #{") +
                configured_option + "} #{" + alerts_option + "}", ";",
            "list-windows", "-a", "-F", "#{window_bell_flag} #{window_id} #{=20:window_name}"}));
    }
    const auto results = run_all(commands, clean_tmux, timeout);
    for (std::size_t i = 0; i < asked.size(); ++i) {
        auto& state = states[asked[i]];
        state.stuck = results[i].timed_out;
        if (state.stuck || results[i].exit_code != 0) continue;
        state.running = true;
        std::istringstream lines(results[i].output);
        std::string line;
        std::getline(lines, line);
        state.attached = line.starts_with("1");
        state.quiet = line.size() > 2 && line[2] == '1';
        line.erase(0, std::min<std::size_t>(line.size(), 4));
        std::istringstream arrivals(line.substr(0, line.find(' ')));
        for (std::string time; std::getline(arrivals, time, '/');) state.arrived = std::max<std::int64_t>(state.arrived, std::atoll(time.c_str()));
        line.erase(0, line.find(' ') == std::string::npos ? line.size() : line.find(' ') + 1);
        const auto space = line.find(' ');
        state.alerts_configured = line.substr(0, space) == alerts_version;
        if (space != std::string::npos) state.alerts = line.substr(space + 1);
        while (std::getline(lines, line)) {
            std::istringstream fields(line);
            std::string rang;
            RingingWindow window;
            if (fields >> rang >> window.id && rang == "1") {
                std::getline(fields >> std::ws, window.name);
                state.ringing.push_back(std::move(window));
            }
        }
    }
    return states;
}
std::string describe(const std::vector<RingingWindow>& windows) {
    return windows.front().name + (windows.size() > 1 ? " +" + std::to_string(windows.size() - 1) : "") + " needs you";
}
std::string server_option(const std::string& name, const std::string& option) {
    auto value = tmux(name, {"show-options", "-gqv", option}, OutputCapture::complete).output;
    while (!value.empty() && value.back() == '\n') value.pop_back();
    return value;
}
// Runs tmux commands on one particular server.
using TmuxServer = std::function<ProcessResult(std::vector<std::string>)>;
constexpr std::size_t tmux_batch_limit = 12000;  // Leave room for tmux's message header.
// Runs commands separated by ";" together, or in a few parts if they are longer than
// the 16 KB that tmux accepts at once. Stops at the first part that fails.
ProcessResult tmux_together(const TmuxServer& server, const std::vector<std::string>& commands) {
    ProcessResult all;
    std::vector<std::string> part;
    const auto run_part = [&] {
        const auto result = server(part);
        all.exit_code = result.exit_code;
        all.output += result.output;
        return result.exit_code == 0;
    };
    std::size_t length = 0;
    for (auto start = commands.begin(); start != commands.end();) {
        const auto end = std::find(start, commands.end(), ";");
        std::size_t size = 2;
        for (auto argument = start; argument != end; ++argument) size += argument->size() + 1;
        if (!part.empty() && length + size > tmux_batch_limit) {
            if (!run_part()) return all;
            part.clear();
            length = 0;
        }
        if (!part.empty()) part.push_back(";");
        part.insert(part.end(), start, end);
        length += size;
        start = end == commands.end() ? end : end + 1;
    }
    (void)run_part();
    return all;
}
ProcessResult tmux_together(const std::string& name, const std::vector<std::string>& commands) {
    return tmux_together([&](std::vector<std::string> args) { return tmux(name, std::move(args)); }, commands);
}
// Best effort, as hooks beside the user's own need tmux 3.0. `status` and `length`
// are the values of status-right and status-right-length.
void configure_alerts(const std::string& name, const std::string& status, const std::string& length) {
    const auto refresh = "run-shell -b " + tmux_quote(format_escape(own_command()) + " alerts >/dev/null 2>&1 || true");
    std::vector<std::string> setup{"set-option", "-g", configured_option, alerts_version, ";",
                                   "set-option", "-g", watch_option, argument_escape("exec " + own_command() + " watch 2>/dev/null")};
    const auto hook = [&](const std::string& event, const std::string& condition) {
        setup.insert(setup.end(), {";", "set-hook", "-g", event + alert_hook_index, "if-shell -F " + tmux_quote(condition) + " " + tmux_quote(refresh)});
    };
    const std::string ringing = std::string("#{") + ringing_option + "}";
    // A program can ring many times a second. Only the first one is news.
    hook("alert-bell", "#{&&:#{window_bell_flag},#{!=:" + ringing + ",1}}");
    // Going to another window matters only if it was the last one that rang.
    for (const char* event : {"client-session-changed", "session-window-changed", "window-unlinked"})
        hook(event, "#{&&:" + ringing + ",#{!=:" + ringing + "," + rings_format + "}}");

    hook("client-attached", "1");
    setup.insert(setup.end(), {";", "set-hook", "-g", std::string("client-detached") + alert_hook_index,
                               "run-shell -b " + tmux_quote(format_escape(own_command()) + " alerts --left " + name + " >/dev/null 2>&1 || true")});

    // Leave the alerts where they are if the user's tmux.conf already places them.
    const bool placed = status.find(alerts_option) != std::string::npos, watched = status.find(watch_option) != std::string::npos;
    if (!length.empty() && !(placed && watched)) {
        // The option holds the command, as the status line would change any % and # in it.
        const auto added = (watched ? "" : std::string("#(#{") + watch_option + "})") + (placed ? "" : std::string("#{") + alerts_option + "}");
        setup.insert(setup.end(), {";", "set-option", "-g", "status-right", argument_escape(added + status)});
        if (!placed) setup.insert(setup.end(), {";", "set-option", "-g", "status-right-length", std::to_string(std::atoi(length.c_str()) + 40)});
    }
    (void)tmux_together(name, setup);
}
// Its time is when a terminal last left the project. What agents did well before was seen.
fs::path left_file(const Paths& paths, const std::string& name) { return paths.project_state(name) / "left"; }
void note_left(const Paths& paths, const std::string& name) {
    if (fs::is_directory(paths.project_state(name))) std::ofstream(left_file(paths, name)) << "\n";
}
void refresh_alerts(const Paths& paths, std::chrono::milliseconds timeout = answer_time) {
    // One at a time, so the last to finish has seen the newest state.
    const FileLock lock(paths.state / "alerts.lock");
    std::vector<std::pair<std::string, const ServerState*>> active;
    std::vector<std::pair<std::string, std::string>> alerting;  // Name and color.
    const auto names = configured_projects(paths, false);
    const auto states = server_states(names, timeout);
    // Reading a Codex title asks tmux again. Never wait on a server that didn't answer.
    std::vector<std::string> targets;
    for (std::size_t i = 0; i < names.size(); ++i)
        if (states[i].needs_agent_alerts() && states[i].ringing.empty()) targets.push_back(names[i]);
    const auto agents = agents_in(targets);
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto& name = names[i];
        const auto& state = states[i];
        if (!state.running) continue;
        active.emplace_back(name, &state);
        // A project that has been running since before mtxsave had alerts.
        if (!state.alerts_configured) configure_alerts(name, server_option(name, "status-right"), server_option(name, "status-right-length"));
        bool waiting = !state.ringing.empty(), done = false;
        if (state.needs_agent_alerts()) {
            const auto file = left_file(paths, name);
            if (!fs::exists(file)) note_left(paths, name);  // What was done before mtxsave kept track isn't news.
            std::error_code error;
            const auto written = fs::last_write_time(file, error);
            const auto left = error ? std::chrono::milliseconds::max() :
                std::chrono::duration_cast<std::chrono::milliseconds>(fs::file_time_type::clock::to_sys(written).time_since_epoch());
            // Someone who leaves just as an agent ends hasn't seen that, unless they came because of it.
            const auto seen = std::max((left - std::chrono::seconds(10)).count(), std::min<std::int64_t>(left.count(), state.arrived * 1000));
            if (const auto found = agents.find(name); found != agents.end())
                for (const auto& agent : found->second) {
                    waiting = waiting || agent.state == AgentStatus::State::waiting;
                    done = done || (agent.state == AgentStatus::State::done && agent.since > seen);
                }
        }
        if (waiting || done) alerting.emplace_back(name, waiting ? "yellow" : "green");
    }
    std::vector<std::vector<std::string>> changes;
    for (const auto& [name, state] : active) {
        std::string alerts;
        for (const auto& [other, color] : alerting)
            if (other != name) alerts += "#[fg=black,bg=" + color + "] ● " + other + " #[default] ";
        if (alerts != state->alerts) changes.push_back(tmux_args(name, {"set-option", "-g", alerts_option, alerts}));
    }
    (void)run_all(changes, clean_tmux, timeout);
}
// Alerts are an extra: failing to update them must not fail the command.
void try_refresh_alerts(const Paths& paths, std::chrono::milliseconds timeout = answer_time) {
    try { refresh_alerts(paths, timeout); } catch (const std::exception&) {}
}
// Runs in the status line of every project that is on screen. One of them looks at what
// the agents do, which is cheap, and asks the tmux servers only when that has changed.
void watch_agents(const Paths& paths) {
    std::cout << std::endl;  // Until it has printed something, tmux shows that it isn't ready.
    fs::create_directories(paths.state);
    const int lock = ::open((paths.state / "watch.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock < 0) return;
    using Clock = std::chrono::steady_clock;
    bool chosen = false;
    std::string before;
    auto checked = Clock::now();
    for (;;) {
        chosen = chosen || ::flock(lock, LOCK_EX | LOCK_NB) == 0;
        const bool check_all = Clock::now() - checked > std::chrono::minutes(1);
        if (check_all) {
            checked = Clock::now();
            std::error_code error;
            // After an update or when nobody looks, stop. tmux starts it again with the status line.
            if (fs::read_symlink("/proc/self/exe", error).string().ends_with(" (deleted)") || error) return;
            const auto attached = run({"tmux", "display-message", "-p", "#{S:#{session_attached}}"}, OutputCapture::complete);
            if (attached.exit_code != 0 || attached.output.find_first_of("123456789") == std::string::npos) return;
        }
        if (chosen) try {
            std::string now;
            for (const auto& [name, agents] : agents_in(configured_projects(paths, false)))
                for (const auto& agent : agents) now += name + " " + std::to_string(static_cast<int>(agent.state)) + " " + std::to_string(agent.since) + "\n";
            if (now != before || check_all) {
                refresh_alerts(paths);
                before = std::move(now);
            }
        } catch (const std::exception&) {}  // Try again.
        pollfd output{STDOUT_FILENO, 0, 0};
        if (::poll(&output, 1, 2000) > 0) return;  // The tmux server has exited.
    }
}
void prepare_snapshot_directory(const Paths& paths, const std::string& name) {
    const auto snapshot_path = paths.snapshots(name).string();
    // Upstream resurrect currently uses unquoted file redirections for this path.
    if (snapshot_path.find_first_of(" \t\r\n") != std::string::npos)
        throw std::runtime_error("tmux-resurrect requires a state path without whitespace. Set MTXSAVE_STATE_HOME to a suitable directory.");
    fs::create_directories(snapshot_path);
}
// Set while a server is being filled. One that still has it was interrupted
// half-way, so it must be neither used nor saved.
constexpr const char* starting_option = "@mtxsave_starting";
void prepare_config(const Paths& paths, const Project& project) {
    prepare_snapshot_directory(paths, project.name);
    const auto dir = paths.project_state(project.name);
    const auto snapshot_path = paths.snapshots(project.name).string();
    std::ostringstream config;
    config << "# Generated by mtxsave. Shared preferences belong in " << (paths.config / "tmux.conf").string() << "\n"
           << "source-file -q " << tmux_quote((paths.config / "tmux.conf").string()) << "\n"
           << "set-environment -g MTXSAVE_PROJECT " << tmux_quote(project.name) << "\n"
           << "set-option -g @resurrect-dir " << tmux_quote(snapshot_path) << "\n";
    write_atomic(dir / "tmux.conf", config.str());
    // Versions before 0.4.0 generated a tmuxinator file here.
    std::error_code ignored;
    fs::remove(dir / "tmuxinator.yml", ignored);
}
constexpr const char* capture_option = "@resurrect-capture-pane-contents";
// What opening a project needs to know about its server, asked in one command.
struct ServerSettings {
    bool running{false}, starting{false}, replaying{false}, own_plugin_keys{false};
    bool bell{false}, attached{false};  // Of the current window and session.
    std::string status, status_length;
    std::map<std::string, std::string> keys;  // The user's commands after the prefix key.
    std::vector<std::string> ringing;         // Ids of windows.
};
ServerSettings server_settings(const std::string& name) {
    ServerSettings settings;
    if (!may_be_running(name)) return settings;
    const std::string separator = "mtxsave-" + std::to_string(std::random_device{}());
    // Without any keys the last one fails, so only what it printed counts.
    const auto result = tmux(name, {
        "display-message", "-p", std::string("server\t#{") + starting_option + "}\t#{?@mtxsave_default_command,1,}\t#{?@resurrect-save,1,}#{?@resurrect-restore,1,}\t"
            "#{window_bell_flag}\t#{session_attached}\t#{session_id}", ";",
        "list-windows", "-a", "-F", "#{window_bell_flag} #{window_id}", ";", "display-message", "-p", separator, ";",
        "show-options", "-gv", "status-right-length", ";", "show-options", "-gv", "status-right", ";", "display-message", "-p", separator, ";",
        "if-shell", "-F", "1", "list-keys -T prefix"}, OutputCapture::complete);  // By itself, list-keys would start a server.
    std::istringstream lines(result.output);
    std::string line;
    std::getline(lines, line);
    const auto fields = split_tabs(line);
    if (fields.size() != 7 || fields[0] != "server") {
        // Filling a server that is in use would add a second copy of everything.
        if (running(name)) throw std::runtime_error("Cannot read the settings of the project's tmux server");
        return settings;
    }
    if (fields[6].empty()) return settings;  // With exit-empty off, a server stays when its last session closes.
    settings.running = true;
    settings.starting = !fields[1].empty();
    settings.replaying = !fields[2].empty();
    settings.own_plugin_keys = !fields[3].empty();
    settings.bell = fields[4] == "1";
    settings.attached = fields[5] != "0";
    while (std::getline(lines, line) && line != separator)
        if (line.starts_with("1 ")) settings.ringing.push_back(line.substr(2));
    std::getline(lines, settings.status_length);
    while (std::getline(lines, line) && line != separator) settings.status += (settings.status.empty() ? "" : "\n") + line;
    while (std::getline(lines, line)) {  // bind-key [-r] -T prefix KEY COMMAND
        std::istringstream words(line);
        std::string word, key;
        while (words >> word && word != "prefix") {}
        if (words >> key) std::getline(words >> std::ws, settings.keys[key]);
    }
    return settings;
}
void configure_server(const Paths& paths, const Project& project, const fs::path& plugin, const ServerSettings& found) {
    const auto& name = project.name;
    // All in one command, which stops at the first error. -q accepts unsetting what isn't set.
    std::vector<std::string> setup{"set-option", "-g", "@resurrect-dir", paths.snapshots(name).string()};
    const auto option = [&](const std::string& key, const std::string& value) {
        setup.insert(setup.end(), {";", "set-option", value.empty() ? "-gqu" : "-g", key});
        if (!value.empty()) setup.push_back(argument_escape(value));
    };
    for (const char* editor : {"@resurrect-strategy-vim", "@resurrect-strategy-nvim"}) option(editor, project.editor_sessions ? "session" : "");
    option(capture_option, "off");  // mtxsave saves terminal output itself, and turns this on only to restore it.
    auto programs = project.resurrect_processes;
    for (const auto& [wanted, agent] : {std::pair{project.claude_sessions, "claude"}, std::pair{project.codex_sessions, "codex"}})
        if (wanted && programs != ":all:" && programs != "false") programs += (programs.empty() ? "" : " ") + std::string(agent);
    option("@resurrect-processes", programs);
    const auto command = save_command(paths, name, plugin);
    const auto scripts = plugin / "scripts";
    if (plugin == bundled_plugin() && !found.own_plugin_keys) {
        // What the plugin's own setup does, which starts a dozen processes. Its key for saving is replaced below.
        setup.insert(setup.end(), {";", "bind-key", "C-r", "run-shell", argument_escape((scripts / "restore.sh").string()),
                                   ";", "set-option", "-gq", "@resurrect-strategy-irb", "default_strategy",
                                   ";", "set-option", "-gq", "@resurrect-strategy-mosh-client", "default_strategy",
                                   ";", "set-option", "-gq", "@resurrect-save-script-path", argument_escape((scripts / "save.sh").string()),
                                   ";", "set-option", "-gq", "@resurrect-restore-script-path", argument_escape((scripts / "restore.sh").string())});
    } else setup.insert(setup.end(), {";", "run-shell", "bash " + shell_quote((plugin / "resurrect.tmux").string())});
    setup.insert(setup.end(), {";", "set-hook", "-g", "client-detached", "run-shell -b " + tmux_quote(command),
                               ";", "bind-key", "C-s", "run-shell", command + " && tmux display-message " + shell_quote("Saved " + name)});
    // Leave the key alone if the user's tmux.conf binds it.
    const auto bound = [&](const char* key) { const auto at = found.keys.find(key); return at == found.keys.end() ? std::string{} : at->second; };
    const std::string menu_marker = " menu --client ", back_marker = " open - --client ", recover_marker = " recover --client ";
    // run-shell drops stderr, and would add its own message for a failed command.
    if (const auto menu = bound(menu_key); menu.empty() || menu.find(menu_marker) != std::string::npos)
        setup.insert(setup.end(), {";", "bind-key", menu_key, "run-shell", "-b", format_escape(own_command()) + menu_marker + "'#{client_name}' 2>&1 || true"});
    if (const auto recovery = bound(recover_key); recovery.empty() || recovery.find(recover_marker) != std::string::npos)
        setup.insert(setup.end(), {";", "bind-key", recover_key, "run-shell", "-b", format_escape(own_command()) + recover_marker + "'#{client_name}' 2>&1 || true"});
    if (const auto back = bound(back_key); back.find("switch-client -l") != std::string::npos || back.find(back_marker) != std::string::npos)
        setup.insert(setup.end(), {";", "bind-key", back_key, "run-shell", "-b", format_escape(own_command()) + back_marker + "'#{client_name}' 2>&1 || true"});
    check(tmux_together(name, setup), "Cannot configure the project's tmux server");
    configure_alerts(name, found.status, found.status_length);
    if (!fs::exists(left_file(paths, name))) note_left(paths, name);
}
Environment plugin_environment(const std::string& name) {
    const auto context = tmux(name, {"display-message", "-p", "#{socket_path},#{pid},0"}, OutputCapture::complete);
    check(context, "Cannot identify project tmux server");
    const auto pane = tmux(name, {"display-message", "-p", "#{pane_id}"}, OutputCapture::complete);
    check(pane, "Cannot identify active pane");
    return {{"TMUX", trim(context.output)}, {"TMUX_PANE", trim(pane.output)}};
}
// Quotes an argument only if a shell would change it, so that commands stay readable.
std::string quote_if_needed(const std::string& argument) {
    const bool plain = !argument.empty() && std::all_of(argument.begin(), argument.end(), [](unsigned char c) {
        return c >= 128 || std::isalnum(c) || std::string("/._-+,:@%").find(static_cast<char>(c)) != std::string::npos;
    });
    return plain ? argument : shell_quote(argument);
}
// The arguments of a command written with quote_if_needed. Nothing if it has other
// special characters: versions before 0.11.0 saved commands without quotes, so
// part of a file name could run as a command.
std::optional<std::vector<std::string>> split_quoted(const std::string& command) {
    std::vector<std::string> arguments;
    bool inside = false;
    for (std::size_t i = 0; i < command.size(); ++i) {
        const char c = command[i];
        if (c == ' ') { inside = false; continue; }
        if (!inside) { arguments.emplace_back(); inside = true; }
        if (c == '\'') {
            const auto end = command.find('\'', i + 1);
            if (end == std::string::npos) return std::nullopt;
            arguments.back().append(command, i + 1, end - i - 1);
            i = end;
        } else if (command.compare(i, 2, "\\'") == 0) { arguments.back() += '\''; ++i; }
        else if (command.compare(i, 3, "\"'\"") == 0) { arguments.back() += '\''; i += 2; }
        else if (std::string(";&|<>()$`\"\\!").find(c) != std::string::npos || static_cast<unsigned char>(c) < 32 || c == 127) return std::nullopt;
        else arguments.back() += c;
    }
    return arguments;
}
// The options to start Claude Code with again. Prompts are left out, so that they
// aren't sent again. If an option that may restrict it can't be kept, neither are
// those that give it more freedom.
std::vector<std::string> claude_options(const std::vector<std::string>& arguments) {
    const std::set<std::string> flags{"--dangerously-skip-permissions", "--verbose", "--ide", "--strict-mcp-config", "--restricted",
                                      "--safe-mode", "--bare", "--disable-slash-commands", "--chrome", "--no-chrome"};
    const std::set<std::string> with_value{"--model", "--permission-mode", "--effort", "--agent", "--settings", "--setting-sources",
                                           "--append-system-prompt", "--system-prompt"};
    // These take every argument up to the next option, so a prompt could be among them.
    const std::set<std::string> with_values{"--disallowedTools", "--disallowed-tools", "--allowedTools", "--allowed-tools", "--tools",
                                            "--add-dir", "--mcp-config"};
    const std::set<std::string> freedom{"--dangerously-skip-permissions", "--permission-mode", "--allowedTools", "--allowed-tools"};
    // Which conversation to open, which is known already, and others without consequences.
    const std::set<std::string> dropped{"-c", "--continue", "-r", "--resume", "--session-id", "--fork-session", "--from-pr", "--teleport",
                                        "-n", "--name", "-d", "--debug", "--debug-file"};
    std::vector<std::vector<std::string>> options;
    bool complete = true;
    for (std::size_t i = 0; i < arguments.size() && arguments[i] != "--"; ++i) {
        const auto& argument = arguments[i];
        const auto option = argument.substr(0, argument.find('='));
        const bool has_value = option != argument, value_follows = i + 1 < arguments.size();
        if (flags.contains(argument)) options.push_back({argument});
        else if (has_value && (with_value.contains(option) || with_values.contains(option))) options.push_back({argument});
        else if ((with_value.contains(option) && value_follows) ||
                 (with_values.contains(option) && value_follows && (i + 2 == arguments.size() || arguments[i + 2].starts_with("-")))) {
            options.push_back({argument, arguments[i + 1]});
            ++i;
        } else if (argument.starts_with("-") && !dropped.contains(option)) complete = false;
    }
    std::vector<std::string> kept;
    for (const auto& option : options)
        if (complete || !freedom.contains(option.front().substr(0, option.front().find('=')))) kept.insert(kept.end(), option.begin(), option.end());
    return kept;
}
// Whether a saved command can be typed into a shell again: it must do what it did,
// and not send a prompt to Claude Code or Codex.
bool safe_to_restore(const std::string& command) {
    // tmux types these into a terminal. Even inside quotes, control characters
    // such as carriage return can submit input or edit the command line.
    if (std::any_of(command.begin(), command.end(), [](unsigned char c) { return c < 32 || c == 127; })) return false;
    const auto arguments = split_quoted(command);
    if (!arguments) return false;
    if (!arguments->empty() && fs::path(arguments->front()).filename() == "codex") return reopens_codex(*arguments);
    if (arguments->empty() || fs::path(arguments->front()).filename() != "claude" || command == "claude") return true;
    const auto size = arguments->size();
    if (arguments->front() != "claude" || size < 3 || (*arguments)[size - 2] != "--resume" || !is_session_id(arguments->back())) return false;
    const std::vector<std::string> options(arguments->begin() + 1, arguments->end() - 2);
    return claude_options(options) == options;
}
// How to get back to the conversation that a Claude Code process has open, or
// nothing if this isn't one. Claude Code describes each running process in
// sessions/PID.json.
std::optional<std::string> claude_command(pid_t pid, const std::vector<std::string>& arguments) {
    const fs::path process = "/proc/" + std::to_string(pid);
    try {
        fs::path folder;
        std::string home;
        std::istringstream environment(read_file(process / "environ"));
        for (std::string line; std::getline(environment, line, '\0');) {
            if (line.starts_with("CLAUDE_CONFIG_DIR=")) folder = line.substr(18);
            else if (line.starts_with("HOME=")) home = line.substr(5);
        }
        if (folder.empty()) folder = fs::path(home) / ".claude";
        const auto file = folder / "sessions" / (std::to_string(pid) + ".json");
        if (!fs::is_regular_file(file)) return std::nullopt;
        const auto description = read_file(file);
        const auto value_of = [&](const std::string& key) -> std::string {
            const auto at = description.find('"' + key + '"');
            if (at == std::string::npos) return "";
            const auto start = description.find('"', description.find(':', at + key.size() + 2));
            if (start == std::string::npos) return "";
            return description.substr(start + 1, description.find('"', start + 1) - start - 1);
        };
        // The file may be left from an older process with the same number.
        const auto status = read_file(process / "stat");
        std::istringstream fields(status.substr(status.rfind(')') + 1));
        std::string started;
        for (int i = 0; i < 20; ++i) fields >> started;
        if (value_of("procStart") != started) return std::nullopt;
        const auto session = value_of("sessionId");
        if (!is_session_id(session)) return std::nullopt;

        // Answers one prompt and exits, so there is nothing to go back to.
        for (const auto& argument : arguments) if (argument == "-p" || argument == "--print") return std::nullopt;
        std::string command = "claude";
        for (const auto& option : claude_options({arguments.begin() + 1, arguments.end()})) command += " " + quote_if_needed(option);
        if (command.find_first_of("\n\t") != std::string::npos) command = "claude";
        // There is nothing to go back to until something has been said.
        std::error_code error;
        for (const auto& project : fs::directory_iterator(folder / "projects", error))
            if (fs::is_regular_file(project.path() / (session + ".jsonl"), error)) return command + " --resume " + session;
        return "claude";
    } catch (const std::exception&) { return std::nullopt; }
}
// The conversation that a saved command goes back to, if any.
std::string conversation_of(const std::string& command) {
    if (command.starts_with("codex resume ")) {
        const auto session = command.substr(command.rfind(' ') + 1);
        return is_session_id(session) ? session : "";
    }
    const std::string option = " --resume ";
    const auto at = command.rfind(option);
    if (!command.starts_with("claude ") || at == std::string::npos) return "";
    const auto session = command.substr(at + option.size());
    return is_session_id(session) ? session : "";
}
// How to get back to the conversation that a Claude Code or Codex process has open, or
// nothing if this is neither. Empty if there is none to get back to.
std::optional<std::string> agent_command(pid_t pid, const std::vector<std::string>& arguments) {
    if (const auto command = claude_command(pid, arguments)) return command;
    const auto codex = codex_command(pid, arguments);
    if (!codex) return std::nullopt;
    std::string command;
    for (const auto& argument : *codex) command += (command.empty() ? "" : " ") + quote_if_needed(argument);
    return command;
}
// Conversations that a Claude Code or Codex process has open in any terminal.
std::set<std::string> open_conversations() {
    std::set<std::string> result;
    std::error_code error;
    for (const auto& process : fs::directory_iterator("/proc", error)) {
        const auto pid = process.path().filename().string();
        if (pid.find_first_not_of("0123456789") != std::string::npos) continue;
        try {
            const auto status = read_file(process.path() / "stat");
            std::istringstream fields(status.substr(status.rfind(')') + 1));
            std::string state;
            long parent = 0, group = 0, session = 0, terminal = 0;
            // Without a terminal, its window was just closed and it is about to exit.
            if (!(fields >> state >> parent >> group >> session >> terminal) || terminal == 0) continue;
            std::vector<std::string> arguments;
            std::istringstream line(read_file(process.path() / "cmdline"));
            for (std::string argument; std::getline(line, argument, '\0');) arguments.push_back(argument);
            if (arguments.empty()) continue;
            if (const auto command = agent_command(static_cast<pid_t>(std::stol(pid)), arguments))
                if (const auto conversation = conversation_of(*command); !conversation.empty()) result.insert(conversation);
        } catch (const std::exception&) {}  // It exited, or belongs to someone else.
    }
    return result;
}
// The command in the foreground of the terminal of a pane's first process, or an
// empty one for a waiting shell, or if the system can't tell. That includes a
// pipeline whose first command has ended: the rest would do something else alone.
std::string foreground_command(const std::string& pane_pid) {
    const fs::path proc = "/proc";
    std::vector<std::string> arguments;
    pid_t leader = 0;
    try {
        const auto status = read_file(proc / pane_pid / "stat");
        std::istringstream fields(status.substr(status.rfind(')') + 1));
        std::string state;
        long parent = 0, group = 0, session = 0, terminal = 0;
        if (!(fields >> state >> parent >> group >> session >> terminal >> leader) || leader <= 0) return "";
        std::istringstream line(read_file(proc / std::to_string(leader) / "cmdline"));
        for (std::string argument; std::getline(line, argument, '\0');) arguments.push_back(argument);
    } catch (const std::exception&) { return ""; }
    if (arguments.empty()) return "";
    if (leader == ::getpid()) return "";  // This very command.
    if (const auto command = agent_command(leader, arguments)) return *command;
    const std::set<std::string> shells{"bash", "zsh", "fish", "sh", "dash", "ksh", "mksh", "tcsh", "csh", "nu", "xonsh"};
    auto program = fs::path(arguments.front()).filename().string();
    if (program.starts_with("-")) program.erase(0, 1);
    if (program == "claude") return "";  // Without knowing its conversation, this could repeat a prompt.
    if (shells.contains(program)) {
        bool waiting = true;
        for (std::size_t i = 1; waiting && i < arguments.size(); ++i) {
            if (arguments[i] == "--rcfile" || arguments[i] == "--init-file") ++i;
            else waiting = arguments[i].starts_with("-") && (arguments[i].starts_with("--") ? arguments[i] != "--command" : arguments[i].find('c') == std::string::npos);
        }
        if (waiting) return "";
    }
    std::string command;
    for (const auto& argument : arguments) {
        if (std::any_of(argument.begin(), argument.end(), [](unsigned char c) { return c < 32 || c == 127; })) return "";  // Can't be typed.
        command += (command.empty() ? "" : " ") + quote_if_needed(argument);
    }
    return command;
}
// A folder that was deleted while a shell was in it can't be opened again, but
// the closest one above it can.
std::string existing_directory(std::string directory) {
    std::error_code error;
    if (fs::is_directory(directory, error) || !directory.starts_with("/")) return directory;
    const std::string deleted = " (deleted)";
    if (directory.ends_with(deleted)) directory.resize(directory.size() - deleted.size());
    fs::path path(directory);
    while (path.has_relative_path() && !fs::is_directory(path, error)) path = path.parent_path();
    return path.string();
}
std::set<std::string> saved_panes(const fs::path& last, bool check_directories) {
    const auto text = read_file(last);
    std::istringstream input(text);
    std::string line;
    std::set<std::string> result;
    while (std::getline(input, line)) {
        const auto fields = split_tabs(line);
        if (fields.empty() || fields.front() != "pane") continue;
        if (fields.size() < 11 || fields[1].empty() || fields[2].empty() || fields[5].empty() ||
            fields[7].empty() || fields[7][0] != ':')
            throw std::runtime_error("Invalid pane record in " + last.string() + ". The saved file was left untouched.");
        const auto dir = fields[7].substr(1);
        if (check_directories && !fs::is_directory(dir))
            throw std::runtime_error("Saved working directory no longer exists: " + dir + ". Use --fresh to open the project configuration instead.");
        result.insert(fields[1] + "\t" + fields[2] + "\t" + fields[5]);
    }
    if (result.empty()) throw std::runtime_error("Snapshot has no valid panes: " + last.string() + ". Use --fresh to open the project configuration instead.");
    return result;
}
// The panes that `snapshot` should have. Of sessions that share their windows (tmux
// new-session -t), the plugin saves the panes of one, and lists the others.
std::set<std::string> live_panes(const std::string& name, const fs::path& snapshot) {
    std::set<std::string> result, copies;
    std::istringstream saved(read_file(snapshot));
    for (std::string line; std::getline(saved, line);)
        if (const auto fields = split_tabs(line); fields[0] == "grouped_session" && fields.size() >= 2) copies.insert(fields[1]);
    const auto response = tmux(name, {"list-panes", "-a", "-F", "#{session_name}\t#{window_index}\t#{pane_index}"}, OutputCapture::complete);
    check(response, "Cannot inspect restored panes");
    std::istringstream input(response.output);
    for (std::string line; std::getline(input, line);)
        if (!line.empty() && !copies.contains(line.substr(0, line.find('\t')))) result.insert(line);
    return result;
}
// For a moment, tmux doesn't know the current folder of a pane it has just created.
const std::string pane_folder = "#{?pane_current_path,#{pane_current_path},#{pane_start_path}}";
// Corrects what the plugin wrote about each pane: it escapes spaces in folders,
// drops backslashes from titles, and finds commands by the first digits of their process id, without quotes.
void normalize_snapshot(const std::string& name, const fs::path& last) {
    const auto response = tmux(name, {"list-panes", "-a", "-F",
        "#{session_name}\t#{window_index}\t#{pane_index}\t#{pane_pid}\t#{pane_title}\t" + pane_folder}, OutputCapture::complete);
    check(response, "Cannot inspect saved directories");
    struct Live { std::string pid, title, directory; };
    std::map<std::string, Live> panes;
    std::istringstream live(response.output);
    std::string line;
    while (std::getline(live, line)) {
        const auto fields = split_tabs(line);
        if (fields.size() != 6) throw std::runtime_error("Unsupported tab in a pane name or directory.");
        panes[fields[0] + "\t" + fields[1] + "\t" + fields[2]] = {fields[3], fields[4], fields[5]};
    }
    const auto original = read_file(last);
    std::istringstream input(original);
    std::ostringstream output;
    while (std::getline(input, line)) {
        auto fields = split_tabs(line);
        if (fields.size() >= 11 && fields[0] == "pane") {
            const auto found = panes.find(fields[1] + "\t" + fields[2] + "\t" + fields[5]);
            if (found == panes.end()) throw std::runtime_error("A saved pane no longer exists.");
            if (!found->second.title.empty()) fields[6] = found->second.title;
            fields[7] = ":" + existing_directory(found->second.directory);
            fields.resize(11);
            fields[10] = ":" + foreground_command(found->second.pid);
            for (std::size_t i = 0; i < fields.size(); ++i) {
                if (i) output << '\t';
                output << fields[i];
            }
            output << '\n';
        } else output << line << '\n';
    }
    if (output.str() != original) write_atomic(fs::canonical(last), output.str());
}
// The plugin restores from copies in this folder instead of the snapshot itself.
fs::path restoring_directory(const Paths& paths, const std::string& name) { return paths.project_state(name) / "restoring"; }
constexpr const char* restore_hook = "@resurrect-hook-pre-restore-pane-processes";
struct Restoring {
    int width{80}, height{24};
    // Sessions that the plugin creates under another name, because it can't handle
    // their own: tmux would run a #(command) in it, or take $NAME for an id.
    std::map<std::string, std::string> stand_ins;
    int pane_base{0};
};
// Folders, names and titles reach tmux through the plugin, which drops their
// backslashes, and tmux would run a #(command) in them. The first copy has them
// escaped. The second doesn't, and takes its place before programs are started.
Restoring prepare_restore(const Paths& paths, const std::string& name) {
    const auto directory = restoring_directory(paths, name);
    fs::remove_all(directory);
    fs::create_directories(directory);
    const auto text = read_file(paths.snapshots(name) / "last");
    const auto backslashes = [](const std::string& value, int times) {
        std::string result;
        for (const char c : value) result += c == '\\' ? std::string(static_cast<std::size_t>(times), c) : std::string(1, c);
        return result;
    };
    Restoring size;
    size.pane_base = std::numeric_limits<int>::max();
    std::map<std::string, int> panes;
    std::istringstream input(text);
    std::ostringstream escaped, plain;
    for (std::string line; std::getline(input, line);) {
        auto fields = split_tabs(line);
        if (fields[0] == "pane" && fields.size() >= 11 && !safe_to_restore(fields[10].substr(std::min<std::size_t>(1, fields[10].size())))) fields[10] = ":";
        // The plugin creates these from the second copy.
        if (fields[0] == "grouped_session" && fields.size() >= 2) fields[1] = format_escape(fields[1]);
        for (std::size_t i = 0; i < fields.size(); ++i) plain << (i ? "\t" : "") << fields[i];
        plain << '\n';
        if (fields.size() >= 2 && (fields[0] == "pane" || fields[0] == "window") && !fields[1].empty() &&
            (fields[1] == "0" || fields[1].ends_with(';') || fields[1].find_first_of("#\\") != std::string::npos || std::string("$@%=").find(fields[1].front()) != std::string::npos))
            fields[1] = size.stand_ins.try_emplace(fields[1], "mtxsave-restoring-" + std::to_string(size.stand_ins.size())).first->second;
        if (fields[0] == "pane" && fields.size() >= 11) {  // Read twice by the plugin.
            size.pane_base = std::min(size.pane_base, std::atoi(fields[5].c_str()));
            for (const std::size_t i : {6, 7}) fields[i] = backslashes(format_escape(fields[i]), 4);
            // Panes are first split one below the other, each with a line in between.
            size.height = std::max(size.height, 2 * ++panes[fields[1] + "\t" + fields[2]] + 2);
        } else if (fields[0] == "window" && fields.size() >= 7) {
            fields[3] = backslashes(format_escape(fields[3]), 2);
            int width = 0, height = 0;
            if (const auto comma = fields[6].find(','); comma != std::string::npos &&
                std::sscanf(fields[6].c_str() + comma, ",%dx%d", &width, &height) == 2) {
                size.width = std::clamp(width, size.width, 1000);
                size.height = std::clamp(height, size.height, 1000);
            }
        }
        for (std::size_t i = 0; i < fields.size(); ++i) escaped << (i ? "\t" : "") << fields[i];
        escaped << '\n';
    }
    write_atomic(directory / "last", escaped.str());
    write_atomic(directory / "plain", plain.str());
    return size;
}
void restore_selection(const std::string& name, const fs::path& last) {
    // Resurrect normally runs inside an attached client. Its switch-client calls
    // cannot select windows during our headless restore, so apply selections
    // with explicit session/window/pane targets before attaching.
    std::map<std::string, std::string> ids;  // tmux would take a name like $HOME for an id.
    std::istringstream sessions(tmux(name, {"list-sessions", "-F", "#{session_id} #{session_name}"}, OutputCapture::complete).output);
    for (std::string id, session; sessions >> id && sessions.get() && std::getline(sessions, session);) ids[session] = id;
    std::istringstream input(read_file(last));
    std::vector<std::string> windows;
    std::string line;
    while (std::getline(input, line)) {
        const auto fields = split_tabs(line);
        if (fields.size() >= 11 && fields[0] == "pane" && fields[8] == "1") {
            tmux_check(name, {"select-pane", "-t", ids[fields[1]] + ":" + fields[2] + "." + fields[5]},
                       "Cannot restore active pane");
            if (fields[4].find('Z') != std::string::npos) {  // Selecting a pane ends the zoom.
                const auto target = ids[fields[1]] + ":" + fields[2] + "." + fields[5];
                if (trim(tmux(name, {"display-message", "-p", "-t", target, "#{window_zoomed_flag}"}, OutputCapture::complete).output) == "0")
                    (void)tmux(name, {"resize-pane", "-Z", "-t", target});
            }
        } else if (fields.size() >= 8 && fields[0] == "window" &&
                   (fields[4] == "1" || fields[5].find('*') != std::string::npos)) {
            windows.push_back(ids[fields[1]] + ":" + fields[2]);
        }
    }
    for (const auto& target : windows)
        tmux_check(name, {"select-window", "-t", target}, "Cannot restore active window");
}
std::string current_project(const Paths& paths) {
    if (const char* project = std::getenv("MTXSAVE_PROJECT"); project && *project) {
        validate_name(project);
        return project;
    }
    const auto file = paths.state / "last-project";
    if (!fs::is_regular_file(file))
        throw std::runtime_error("No previous project. Start with: mtxsave init NAME --root DIRECTORY");
    const auto name = trim(read_file(file));
    validate_name(name);
    return name;
}
// Terminal output: the text of every pane is kept in output/SESSION:WINDOW.PANE,
// for the most recent save only. The bundled plugin could save it too, but would
// include the screens of programs like Vim, and lose the text of renamed projects.
fs::path output_directory(const Paths& paths, const std::string& name) { return paths.project_state(name) / "output"; }
// Where the plugin expects the text while it restores.
fs::path replay_directory(const Paths& paths, const std::string& name) { return restoring_directory(paths, name) / "restore/pane_contents"; }
// Names the snapshot the text belongs to. With any other one, it could end up in the wrong panes.
constexpr const char* output_snapshot = "snapshot";
constexpr const char* saved_line = "── Saved ";

// The tmux commands that print everything a pane should bring back.
std::vector<std::string> capture_commands(const std::string& pane, bool full_screen, bool history) {
    constexpr const char* oldest = "-5000";
    const std::vector<std::string> capture{"capture-pane", "-e", "-p", "-J", "-t", pane};
    auto args = capture;
    if (!full_screen) { args.insert(args.end(), {"-S", oldest}); return args; }
    if (history) {
        args.insert(args.end(), {"-S", oldest, "-E", "-1", ";"});
        args.insert(args.end(), capture.begin(), capture.end());
    }
    args.push_back("-a");  // While a full-screen program runs, the screen it will return to.
    return args;
}
std::string saved_text(const std::string& raw) {
    std::string text;
    std::vector<std::size_t> ends;  // Where each line that isn't blank ends.
    std::size_t saved_at = std::string::npos, lines_since_saved = 0;
    // tmux carries colors and line drawing over from line to line. Here each line
    // starts and ends them itself, so that they can't spread or be cut off.
    Style style;
    bool drawing = false;
    std::istringstream input(raw);
    for (std::string line; std::getline(input, line);) {
        const auto start = text.size();
        if (!style.plain()) text += style.sequence();
        if (drawing) text += "\033(0";
        bool blank = true;
        for (std::size_t i = 0; i < line.size(); ++i) {
            const char c = line[i];
            if (c == '\016' || c == '\017') { drawing = c == '\016'; text += drawing ? "\033(0" : "\033(B"; continue; }
            if (c == '\033' && i + 1 < line.size() && line[i + 1] == '[') {
                const auto end = line.find('m', i);
                if (end != std::string::npos) {
                    style.apply(line.substr(i + 2, end - i - 2));
                    text.append(line, i, end - i + 1);
                    i = end;
                    continue;
                }
            }
            if (c != ' ') blank = false;
            text += c;
        }
        if (!style.has_background()) while (text.size() > start && text.back() == ' ') text.pop_back();
        if (drawing) text += "\033(B";
        if (!style.plain()) text += "\033[0m";
        if (!blank) { ends.push_back(text.size()); ++lines_since_saved; }
        if (line.find(saved_line) != std::string::npos) { saved_at = start; lines_since_saved = 0; }
        text += '\n';
    }
    if (ends.empty()) return "";
    text.resize(ends.back());
    // Nothing but a new prompt, of up to two lines, since the last restore: don't pile up more of them.
    if (saved_at != std::string::npos && lines_since_saved <= 2) text.resize(saved_at);
    else text += "\n";
    const auto now = std::time(nullptr);
    char date[64]{};
    if (std::tm local{}; ::localtime_r(&now, &local)) std::strftime(date, sizeof date, "%Y-%m-%d %H:%M", &local);
    return text + "\033(B\033[0;2m" + saved_line + date + " ──\033[0m\n";
}
void write_output(const fs::path& directory, const std::string& file, const std::string& text) {
    if (file.find('/') != std::string::npos || file.size() > 240) return;  // Can't be a file name.
    std::ofstream out(directory / file);
    out << text;
    out.close();
    if (!out) throw std::runtime_error("Cannot write to " + directory.string());
}
// Removes what interrupted saves and restores left behind.
void remove_output_leftovers(const Paths& paths, const std::string& name) {
    std::error_code ignored;
    fs::remove_all(restoring_directory(paths, name), ignored);
    fs::remove_all(paths.snapshots(name) / "restore", ignored);  // Where versions before 0.10.1 kept it.
    fs::remove(paths.snapshots(name) / "pane_contents.tar.gz", ignored);  // From the plugin's own option.
    std::vector<fs::path> partial;
    for (const auto& entry : fs::directory_iterator(paths.project_state(name), ignored))
        if (entry.path().filename().string().starts_with("output.new-")) partial.push_back(entry.path());
    for (const auto& path : partial) fs::remove_all(path, ignored);
}
// How many panes have started since the restore, each of which adds a line.
std::size_t started_panes(const Paths& paths, const std::string& name) {
    std::ifstream done(replay_directory(paths, name) / "done");
    std::size_t count = 0;
    for (std::string line; std::getline(done, line);) ++count;
    return count;
}
std::string captured_text(const TmuxServer& server, const std::string& pane, bool full_screen, bool history) {
    const auto result = server(capture_commands(pane, full_screen, history));
    check(result, "Cannot read the text of pane " + pane);
    return saved_text(result.output);
}
void save_output(const Paths& paths, const std::string& name) {
    const auto directory = output_directory(paths, name);
    if (!read_project(paths, name).terminal_output) {
        remove_output_leftovers(paths, name);
        fs::remove_all(directory);
        return;
    }
    // Shells that take long to start may not have shown the restored text yet.
    if (const auto expected = server_option(name, "@mtxsave_replaying"); !expected.empty()) {
        std::error_code error;
        const auto since = fs::last_write_time(replay_directory(paths, name), error);
        if (!error && started_panes(paths, name) < static_cast<std::size_t>(std::atoi(expected.c_str())) &&
            fs::file_time_type::clock::now() - since < std::chrono::minutes(1)) return;
        (void)tmux(name, {"set-option", "-gu", "@mtxsave_replaying"});
    }
    remove_output_leftovers(paths, name);
    const auto panes = tmux(name, {"list-panes", "-a", "-F",
        "#{pane_id} #{alternate_on} #{history_size} #{window_index}.#{pane_index} #{session_name}"}, OutputCapture::complete);
    check(panes, "Cannot list panes");
    const TmuxServer server = [&](std::vector<std::string> args) { return tmux(name, std::move(args), OutputCapture::complete); };
    const auto fresh = directory.string() + ".new-" + std::to_string(::getpid());
    try {
        fs::create_directories(fresh);
        struct Pane { std::string id, file; bool full_screen, history; };
        std::vector<Pane> batch;
        std::vector<std::string> commands;
        std::size_t bytes = 0;
        int history_lines = 0;
        std::random_device random;
        const auto separator = "mtxsave-" + std::to_string(random()) + "-" + std::to_string(random()) + "\n";
        const auto save_batch = [&] {
            const auto result = server(std::move(commands));
            std::size_t start = 0;
            for (const auto& pane : batch) {
                std::string text;
                try {
                    if (result.exit_code == 0) {
                        const auto end = result.output.find(separator, start);
                        if (end == std::string::npos) throw std::runtime_error("Cannot read the text of the panes");
                        text = saved_text(result.output.substr(start, end - start));
                        start = end + separator.size();
                    } else {  // A pane may have closed. Retry just this batch one pane at a time.
                        text = captured_text(server, pane.id, pane.full_screen, pane.history);
                    }
                } catch (const std::exception&) {
                    if (!running(name)) throw;  // Keep what was saved before.
                    continue;                   // Only this pane has closed.
                }
                if (!text.empty()) write_output(fresh, pane.file, text);
            }
            batch.clear();
            commands.clear();
            bytes = 0;
            history_lines = 0;
        };
        std::istringstream lines(panes.output);
        for (std::string line; std::getline(lines, line);) {
            std::istringstream fields(line);
            std::string id, position, session;
            int full_screen = 0, history = 0;
            if (!(fields >> id >> full_screen >> history >> position) || !fields.get() || !std::getline(fields, session)) continue;
            // Keep each pane's captures and separator together. Write long histories
            // as we go so that the entire project's scrollback never has to fit in memory.
            auto capture = capture_commands(id, full_screen != 0, history > 0);
            capture.insert(capture.end(), {";", "display-message", "-p", separator.substr(0, separator.size() - 1)});
            std::size_t size = 2;  // Including the ";" between panes.
            for (const auto& arg : capture) size += arg.size() + 1;
            const auto count = std::min(history, 5000);
            if (!batch.empty() && (bytes + size > tmux_batch_limit || history_lines + count > 20000)) save_batch();
            if (!commands.empty()) commands.push_back(";");
            commands.insert(commands.end(), capture.begin(), capture.end());
            batch.push_back({id, session + ":" + position, full_screen != 0, history > 0});
            bytes += size;
            history_lines += count;
        }
        if (!batch.empty()) save_batch();
        write_output(fresh, output_snapshot, fs::read_symlink(paths.snapshots(name) / "last").string() + "\n");
        fs::remove_all(directory);
        fs::rename(fresh, directory);
    } catch (...) {
        std::error_code ignored;
        fs::remove_all(fresh, ignored);
        throw;
    }
}
// Puts back the settings that prepare_output changes for the duration of a restore.
void reset_output_options(const std::string& name) {
    (void)tmux(name, {"set-option", "-g", capture_option, "off"});
    if (const auto original = server_option(name, "@mtxsave_default_command"); !original.empty())
        (void)tmux(name, {"set-option", "-g", "default-command", original.substr(1), ";", "set-option", "-gu", "@mtxsave_default_command"});
}
std::string start_shell(const std::string& shell, const std::string& command) {
    const std::set<std::string> known{"bash", "zsh", "fish", "sh", "dash", "ksh", "mksh"};
    return "exec " + shell_quote(shell) + (!command.empty() ? " -c " + shell_quote(command)
                                         : known.contains(fs::path(shell).filename().string()) ? " -l" : "");
}
// Has the next restore of `panes` panes replay saved output. The plugin starts
// each pane with a command that prints its file and then runs default-command.
void prepare_output(const Paths& paths, const std::string& name, std::size_t panes, const std::map<std::string, std::string>& stand_ins) {
    const auto target = replay_directory(paths, name);
    const auto directory = output_directory(paths, name);
    // From the plugin's own option, which someone may have used before mtxsave saved output.
    if (!fs::is_directory(directory)) {
        const auto archive = paths.snapshots(name) / "pane_contents.tar.gz";
        if (!fs::exists(archive)) return;
        fs::copy_file(archive, restoring_directory(paths, name) / "pane_contents.tar.gz");
    }
    if (fs::is_regular_file(directory / output_snapshot) &&
        trim(read_file(directory / output_snapshot)) != fs::read_symlink(paths.snapshots(name) / "last").string()) return;
    if (target.string().find('\'') != std::string::npos) return;  // The plugin puts it in single quotes.
    fs::create_directories(target);
    if (fs::is_directory(directory))
        for (const auto& entry : fs::directory_iterator(directory))
            if (const auto file = entry.path().filename().string(); file != output_snapshot && file.find('\'') == std::string::npos)
            {
                const auto colon = file.rfind(':');
                const auto stand_in = stand_ins.find(file.substr(0, colon));
                fs::copy_file(entry.path(), target / ("pane-" + (stand_in == stand_ins.end() ? file : stand_in->second + file.substr(colon))));
            }
    // The plugin puts "exec" before default-command, which only a plain command
    // survives. This script runs it the way tmux does, and tells when the text has been printed.
    const auto shell = server_option(name, "default-shell"), command = server_option(name, "default-command");
    const auto script = paths.project_state(name) / "start-shell";
    write_atomic(script, "# Starts the shell of a restored pane.\n{ echo >> " + shell_quote((target / "done").string()) + "; } 2>/dev/null\n" +
                         start_shell(shell, command) + "\n");
    tmux_check(name, {"set-option", "-g", "@mtxsave_default_command", "=" + command, ";",
                      "set-option", "-g", "default-command", "/bin/sh " + shell_quote(script.string()), ";",
                      "set-option", "-g", "@mtxsave_replaying", std::to_string(panes), ";",
                      "set-option", "-g", capture_option, "on"}, "Cannot restore terminal output");
}
void finish_output(const Paths& paths, const std::string& name) {
    reset_output_options(name);
    const auto expected = server_option(name, "@mtxsave_replaying");
    std::error_code ignored;
    if (expected.empty()) { fs::remove_all(restoring_directory(paths, name), ignored); return; }
    // Usually over at once. Otherwise a later save cleans up.
    for (int i = 0; i < 100; ++i) {
        if (started_panes(paths, name) >= static_cast<std::size_t>(std::atoi(expected.c_str()))) {
            (void)tmux(name, {"set-option", "-gu", "@mtxsave_replaying"});
            fs::remove_all(restoring_directory(paths, name), ignored);
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}
// Runs one of the plugin's scripts. If it is interrupted, the script it uses to
// show progress would go on forever, so this stops that too.
ProcessResult run_plugin(const std::string& name, const fs::path& script) {
    const auto environment = plugin_environment(name);
    const auto result = run({"bash", script.string()}, OutputCapture::diagnostic, environment);
    if (result.exit_code == 0) return result;
    const auto server = "TMUX=" + environment.front().second.value_or("");
    std::error_code error;
    for (const auto& process : fs::directory_iterator("/proc", error)) {
        const auto pid = std::atoi(process.path().filename().c_str());
        if (pid <= 1) continue;
        try {
            if (read_file(process.path() / "cmdline").find("tmux_spinner.sh") != std::string::npos &&
                ('\0' + read_file(process.path() / "environ")).find('\0' + server + '\0') != std::string::npos) ::kill(pid, SIGKILL);
        } catch (const std::exception&) {}  // Gone, or someone else's.
    }
    return result;
}
// Joins tmux commands so that few processes are needed to run them. One process
// can't take more than 16 KB, so this makes as many as it needs.
class TmuxCommands {
public:
    void add(std::vector<std::string> command) {
        std::size_t size = 2;
        for (auto& argument : command) {
            argument = argument_escape(argument);
            size += argument.size() + 1;
        }
        if (batches_.empty() || length_ + size > tmux_batch_limit) { batches_.emplace_back(); length_ = 0; }
        else batches_.back().push_back(";");
        batches_.back().insert(batches_.back().end(), command.begin(), command.end());
        length_ += size;
    }
    const std::vector<std::vector<std::string>>& batches() const { return batches_; }
private:
    std::vector<std::vector<std::string>> batches_;
    std::size_t length_{0};
};
// Does what tmux-resurrect's restore.sh would, which starts dozens of processes for
// every pane, with a few tmux commands. The plugin still decides which programs to
// start again. Returns false, having put everything back, for setups that need
// the script itself: hooks, sessions that share windows, or if anything fails.
bool restore_directly(const Paths& paths, const std::string& name, const fs::path& plugin, const std::map<std::string, std::string>& stand_ins,
                      const std::string& user_hook) {
    if (!user_hook.empty() || plugin != bundled_plugin()) return false;
    const auto options = tmux(name, {"display-message", "-p",
        "#{@resurrect-hook-pre-restore-all}#{@resurrect-hook-post-restore-all}#{@resurrect-never-overwrite}\t#{base-index}\t#{" + std::string(capture_option) + "}"},
        OutputCapture::complete);
    const auto settings = split_tabs(options.output.substr(0, options.output.find('\n')));
    if (options.exit_code != 0 || settings.size() != 3 || !settings[0].empty()) return false;
    const auto replay = replay_directory(paths, name);
    if (settings[2] == "on" && !fs::is_directory(output_directory(paths, name))) return false;  // The script unpacks its own archive.
    const auto shell = settings[2] == "on" ? server_option(name, "default-command") : "";

    TmuxCommands commands;
    std::set<std::string> sessions, windows;
    std::ostringstream programs;
    std::istringstream input(read_file(restoring_directory(paths, name) / "plain"));
    for (std::string line; std::getline(input, line);) {
        const auto fields = split_tabs(line);
        if (fields[0] == "grouped_session") return false;
        if (fields[0] != "pane" && fields[0] != "window") continue;
        if (fields.size() < (fields[0] == "pane" ? 11U : 8U) || fields[fields[0] == "pane" ? 7 : 3].empty()) return false;
        const auto stand_in = stand_ins.find(fields[1]);
        const auto session = stand_in == stand_ins.end() ? fields[1] : stand_in->second;
        const auto window = "=" + session + ":" + fields[2];
        if (fields[0] == "window") {
            commands.add({"select-layout", "-t", window, fields[6]});
            commands.add({"rename-window", "-t", window, "--", format_escape(fields[3].substr(1))});
            if (fields[7] == ":") commands.add({"set-option", "-w", "-u", "-t", window, "automatic-rename"});
            else commands.add({"set-option", "-w", "-t", window, "automatic-rename", fields[7]});
            continue;
        }
        std::vector<std::string> create;
        const bool new_session = sessions.insert(session).second, new_window = windows.insert(window).second;
        if (new_session) create = {"new-session", "-d", "-s", session};
        else if (new_window) create = {"new-window", "-d", "-t", window};
        else create = {"split-window", "-t", window};
        create.insert(create.end(), {"-c", format_escape(fields[7].substr(1))});
        if (const auto file = replay / ("pane-" + session + ":" + fields[2] + "." + fields[5]); !shell.empty() && fs::is_regular_file(file))
            create.push_back("cat " + shell_quote(file.string()) + "; exec " + shell);
        commands.add(create);
        if (new_session && fields[2] != settings[1]) commands.add({"move-window", "-s", "=" + session + ":" + settings[1], "-t", window});
        if (!new_session && !new_window) commands.add({"resize-pane", "-t", window, "-U", "999"});  // Leaves room for more.
        commands.add({"select-pane", "-t", window + "." + fields[5], "-T", format_escape(fields[6])});
        if (fields[10].size() > 1) programs << session << '\t' << fields[2] << '\t' << fields[5] << '\t' << fields[7].substr(1) << '\t' << fields[10].substr(1) << '\n';
    }
    if (sessions.empty()) return false;
    const auto environment = plugin_environment(name);
    for (const auto& command : commands.batches()) {
        if (tmux(name, command).exit_code == 0) continue;
        for (const auto& session : sessions) (void)tmux(name, {"kill-session", "-t", argument_escape("=" + session)});
        std::error_code ignored;
        fs::remove(replay / "done", ignored);
        return false;
    }
    tmux_check(name, {"kill-session", "-t", "=0"}, "Cannot finish restoring");  // What the server was started with.
    if (!programs.str().empty()) {
        const auto list = restoring_directory(paths, name) / "programs";
        write_atomic(list, programs.str());
        check(run({"bash", "-c",
            "CURRENT_DIR=$1; . \"$1/variables.sh\"; . \"$1/helpers.sh\"; . \"$1/process_restore_helpers.sh\"\n"
            "is_pane_registered_as_existing() { false; }; pane_exists() { true; }\n"
            "restore_pane_processes_enabled || exit 0\n"
            "while IFS=$'\\t' read -r session window pane dir command <&3; do\n"
            "  restore_pane_process \"$command\" \"$session\" \"$window\" \"$pane\" \"$dir\" &\n"
            "  (( ++started % 8 )) || wait\n"  // This takes a tenth of a second each.
            "done 3< \"$2\"; wait", "bash", (plugin / "scripts").string(), list.string()}, OutputCapture::diagnostic, environment), "Starting the saved programs failed");
    }
    for (const auto& [session, stand_in] : stand_ins)
        tmux_check(name, {"rename-session", "-t", "=" + stand_in, "--", argument_escape(format_escape(without_escapes(session)))}, "Cannot restore a session's name");
    return true;
}
// Fills a new server from the snapshot.
void restore_snapshot(const Paths& paths, const Project& project, const fs::path& plugin, std::size_t panes) {
    const auto& name = project.name;
    const auto size = prepare_restore(paths, name);
    const auto directory = restoring_directory(paths, name);
    const auto user_hook = server_option(name, restore_hook), user_size = server_option(name, "default-size");
    // The hook runs in the plugin's shell. Its cleanup would delete the output before a slow shell has shown it.
    auto hook = "cleanup_restored_pane_contents() { :; }; mv -f " + shell_quote((directory / "plain").string()) + " " +
                shell_quote((directory / "last").string()) + "; ";
    for (const auto& [session, stand_in] : size.stand_ins)
        hook += "tmux rename-session -t =" + stand_in + " " + shell_quote(argument_escape(format_escape(without_escapes(session)))) + "; ";
    hook += user_hook;
    // Panes are found by their numbers, so count from where the saved ones did until they are all back.
    if (size.pane_base <= 1)
        tmux_check(name, {"set-option", "-g", "@mtxsave_pane_base",
                          trim(tmux(name, {"show-options", "-gwv", "pane-base-index"}, OutputCapture::complete).output), ";",
                          "set-option", "-gw", "pane-base-index", std::to_string(size.pane_base)}, "Cannot prepare restoring");
    tmux_check(name, {"set-option", "-g", restore_hook, hook, ";", "set-option", "-g", "@resurrect-dir", directory.string()}, "Cannot prepare restoring");
    // As large as the windows were, so that all their panes fit. Needs tmux 3.1.
    if (!user_size.empty())
        (void)tmux(name, {"set-option", "-g", "default-size", std::to_string(size.width) + "x" + std::to_string(size.height)});
    if (project.terminal_output) {
        try { prepare_output(paths, name, panes, size.stand_ins); }
        catch (const std::exception& error) {
            reset_output_options(name);
            std::error_code ignored;
            fs::remove_all(replay_directory(paths, name), ignored);
            std::cerr << "mtxsave: Restoring without the terminal output: " << error.what() << "\n";
        }
    }
    if (!restore_directly(paths, name, plugin, size.stand_ins, user_hook))
        check(run_plugin(name, plugin / "scripts/restore.sh"), "Restoration failed");
    if (!user_size.empty()) (void)tmux(name, {"set-option", "-g", "default-size", user_size});
    if (user_hook.empty()) (void)tmux(name, {"set-option", "-gu", restore_hook});
    else (void)tmux(name, {"set-option", "-g", restore_hook, user_hook});
    tmux_check(name, {"set-option", "-g", "@resurrect-dir", paths.snapshots(name).string()}, "Cannot set snapshot directory");
    finish_output(paths, name);
}
// Points the `last` snapshot link at target, replacing the link atomically.
void point_last_at(const fs::path& last, const fs::path& target) {
    const auto temporary = last.string() + ".relink-" + std::to_string(::getpid());
    std::error_code ignored;
    fs::remove(temporary, ignored);
    fs::create_symlink(target, temporary);
    fs::rename(temporary, last);
}
// Holds back Ctrl-C and other termination signals while a save has changed the
// server's hooks, so they are always put back. A signal that arrives meanwhile
// is delivered when the guard ends. Child processes get an empty signal mask
// (see run), so Ctrl-C still stops tmux-resurrect itself.
class TerminationSignalsHeld {
public:
    TerminationSignalsHeld() {
        sigset_t signals;
        sigemptyset(&signals);
        for (const int signal : {SIGINT, SIGTERM, SIGHUP, SIGQUIT}) sigaddset(&signals, signal);
        ::sigprocmask(SIG_BLOCK, &signals, &previous_);
    }
    ~TerminationSignalsHeld() { ::sigprocmask(SIG_SETMASK, &previous_, nullptr); }
    TerminationSignalsHeld(const TerminationSignalsHeld&) = delete;
    TerminationSignalsHeld& operator=(const TerminationSignalsHeld&) = delete;
private:
    sigset_t previous_{};
};
// A snapshot without the numbers that tmux gives panes, which are part of the
// layouts, along with a checksum. They change whenever a project is restored.
std::string without_pane_ids(const std::string& snapshot) {
    std::string result;
    std::istringstream input(snapshot);
    for (std::string line; std::getline(input, line);) {
        auto fields = split_tabs(line);
        if (fields[0] == "window" && fields.size() >= 7) {
            // CHECKSUM,80x24,0,0,ID or, with panes in it, CHECKSUM,80x24,0,0{40x24,0,0,ID,...}
            const auto layout = fields[6];
            fields[6].clear();
            int commas = 0;  // Since the last size.
            for (auto i = std::min(layout.find(','), layout.size()); i < layout.size(); ++i) {
                if (layout[i] == 'x') commas = 0;
                if (layout[i] == ',' && ++commas == 3)
                    i = std::min(layout.find_first_not_of("0123456789", i + 1), layout.size());
                if (i < layout.size()) fields[6] += layout[i];
            }
        }
        for (const auto& field : fields) result += field + '\t';
        result += '\n';
    }
    return result;
}
// Writes the snapshot that tmux-resurrect's save.sh would, which starts more than
// ten processes for every pane. Returns false, having changed nothing, for setups
// that need the script itself: hooks, other options, or grouped sessions.
bool save_directly(const Paths& paths, const std::string& name) {
    // Everything in one command, so all of it describes the same moment.
    const auto dump = tmux(name, {
        "display-message", "-p", "options\t#{@resurrect-hook-post-save-all}#{@resurrect-hook-post-save-layout}#{@resurrect-delete-backup-after}"
            "#{?#{==:#{@resurrect-capture-pane-contents},on},on,}", ";",
        "list-panes", "-a", "-F", "pane\t#{session_name}\t#{window_index}\t#{window_active}\t:#{window_flags}\t#{pane_index}\t#{pane_title}\t"
            ":" + pane_folder + "\t#{pane_active}\t#{pane_current_command}\t#{pane_pid}\t#{session_grouped}", ";",
        "list-windows", "-a", "-F", "window\t#{session_name}\t#{window_index}\t:#{window_name}\t#{window_active}\t:#{window_flags}\t#{window_layout}\t#{window_id}", ";",
        "display-message", "-p", "state\t#{client_session}\t#{client_last_session}"}, OutputCapture::complete);
    if (dump.exit_code != 0) return false;
    std::vector<std::vector<std::string>> records;
    std::istringstream input(dump.output);
    for (std::string line; std::getline(input, line);) records.push_back(split_tabs(line));
    if (records.empty() || records.front() != std::vector<std::string>{"options", ""}) return false;
    std::vector<std::string> names;
    for (const auto& record : records)
        if (record.front() == "window" && record.size() == 8)
            names.insert(names.end(), {"show-options", "-w", "-v", "-t", record[7], "automatic-rename", ";", "display-message", "-p", "=", ";"});
    if (names.empty()) return false;
    names.pop_back();
    const auto renames = tmux_together([&](std::vector<std::string> args) {
        return tmux(name, std::move(args), OutputCapture::complete);
    }, names);
    if (renames.exit_code != 0) return false;  // A window was closed meanwhile.
    std::istringstream rename_lines(renames.output);
    std::string text;
    std::size_t panes = 0;
    for (std::size_t i = 1; i < records.size(); ++i) {
        auto record = records[i];
        if (record[0] == "pane") {
            if (record.size() != 12 || record[11] != "0") return false;
            if (record[6].empty()) record[6] = " ";  // The restore script skips empty fields.
            record[7] = ":" + existing_directory(record[7].substr(1));
            record[10] = ":" + foreground_command(record[10]);
            record.pop_back();
            ++panes;
        } else if (record[0] == "window") {
            if (record.size() != 8) return false;
            std::string value;
            for (std::string line; std::getline(rename_lines, line) && line != "=";) value = line;
            if (!rename_lines) return false;  // Missing the end of a window's answer.
            record[7] = value.empty() ? ":" : value;
            record[3] = without_escapes(record[3]);  // Like the script.
        } else if (record[0] != "state" || record.size() != 3) return false;
        if (record[0] != "state" && std::any_of(record.begin(), record.end(), [](const auto& field) { return field.empty(); })) return false;
        for (std::size_t n = 0; n < record.size(); ++n) text += (n ? "\t" : "") + record[n];
        text += '\n';
    }
    if (panes == 0) return false;

    const auto directory = paths.snapshots(name);
    const auto last = directory / "last";
    std::error_code ignored;
    // Nothing changed. A folder that can't be written to is still reported, below.
    if (fs::is_regular_file(last) && ::access(directory.c_str(), W_OK) == 0 &&
        without_pane_ids(read_file(last)) == without_pane_ids(text)) return true;
    const TerminationSignalsHeld signals_held;
    fs::path file;
    for (;;) {  // File names have one-second resolution. Never replace another snapshot.
        const auto now = std::time(nullptr);
        std::tm local{};
        char stamp[64]{};
        ::localtime_r(&now, &local);
        std::strftime(stamp, sizeof stamp, "tmux_resurrect_%Y%m%dT%H%M%S", &local);
        file = directory / (std::string(stamp) + ".txt");
        // The next ones in the same second are numbered. These sort after the first, as '_' does after '.'.
        const auto taken = [&] { return fs::exists(fs::symlink_status(file)); };
        for (int n = 1; n < 100 && taken(); ++n) file = directory / (std::string(stamp) + (n < 10 ? "_0" : "_") + std::to_string(n) + ".txt");
        if (!taken()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    write_atomic(file, text);
    try {
        if (read_file(file) != text || saved_panes(file, false).size() != panes)
            throw std::runtime_error("Snapshot does not contain all current panes. Saving was not verified.");
        point_last_at(last, file.filename());
    } catch (...) { fs::remove(file, ignored); throw; }

    // Like the script, keep a month of snapshots, and always the newest five.
    std::vector<std::pair<fs::file_time_type, fs::path>> old;
    for (const auto& entry : fs::directory_iterator(directory, ignored))
        if (const auto base = entry.path().filename().string(); base.starts_with("tmux_resurrect_") && base.ends_with(".txt"))
            old.emplace_back(entry.last_write_time(ignored), entry.path());
    std::sort(old.rbegin(), old.rend());
    const auto oldest = fs::file_time_type::clock::now() - std::chrono::hours(24 * 31);
    for (std::size_t i = 5; i < old.size(); ++i)
        if (old[i].first < oldest) fs::remove(old[i].second, ignored);
    return true;
}
void save_project(const Paths& paths, const std::string& name, bool quiet, bool stopping = false) {
    validate_name(name);
    require_executable("tmux");
    const auto plugin = require_plugin();
    const auto not_running = "Project '" + name + "' is not running; its previous snapshot was left untouched.";
    // Check before locking, which creates the state folder, so a typo leaves nothing behind.
    if (!fs::exists(paths.project_state(name)) && !running(name)) throw std::runtime_error(not_running);
    ProjectLock lock(paths, name);
    if (!running(name)) throw std::runtime_error(not_running);
    if (!server_option(name, starting_option).empty())
        throw std::runtime_error("Opening '" + name + "' was interrupted, so it wasn't saved. Open it again to restore it.");
    prepare_snapshot_directory(paths, name);
    const auto finish = [&] {
        // The snapshot is safe by now, so this must not turn the save into a failure.
        try { save_output(paths, name); }
        catch (const std::exception& error) {
            if (stopping) throw std::runtime_error("Not stopped, because its terminal output can't be saved: " + std::string(error.what()) +
                                                   "\nTo stop it anyway, use: mtxsave kill " + name);
            if (!quiet) std::cerr << "mtxsave: Terminal output was not saved: " << error.what() << "\n";
        }
        if (!quiet) std::cout << "Saved " << name << "\n";
    };
    if (plugin == bundled_plugin() && save_directly(paths, name)) { finish(); return; }
    tmux_check(name, {"set-option", "-g", "@resurrect-dir", paths.snapshots(name).string()}, "Cannot set snapshot directory");
    const auto last = paths.snapshots(name) / "last";
    const bool previous_link = fs::is_symlink(last);
    const auto previous_target = previous_link ? fs::read_symlink(last) : fs::path{};
    const bool previous_file = fs::is_regular_file(last);
    const auto previous_path = previous_file ? fs::canonical(last) : fs::path{};
    const auto previous_content = previous_file ? read_file(last) : std::string{};
    const auto snapshot_files = [&] {
        std::set<fs::path> files;
        std::error_code ignored;
        for (const auto& entry : fs::directory_iterator(paths.snapshots(name), ignored))
            if (entry.path().filename().string().starts_with("tmux_resurrect_")) files.insert(entry.path());
        return files;
    };
    const auto previous_files = snapshot_files();
    const auto read_hook = [&](const std::string& option) {
        const auto result = tmux(name, {"show-option", "-gqv", option}, OutputCapture::complete);
        check(result, "Cannot inspect save hooks");
        return trim(result.output);
    };
    // Resurrect runs each hook as `HOOK ARGS...`. The post-save-all hook marks
    // that saving finished. The post-save-layout hook receives the newly written
    // snapshot before resurrect drops it as a duplicate, so its marker proves a
    // snapshot was written even when `last` is unchanged.
    const std::string completion_option = "@resurrect-hook-post-save-all";
    const std::string layout_option = "@resurrect-hook-post-save-layout";
    // A save that was killed before 0.4.1 could leave its hooks behind. Those are
    // mtxsave's own, never the user's, so they are dropped rather than chained.
    const auto marker_folder = paths.project_state(name).string() + "/save-";
    auto old_completion_hook = read_hook(completion_option);
    auto old_layout_hook = read_hook(layout_option);
    if (old_completion_hook.find(marker_folder) != std::string::npos) old_completion_hook.clear();
    if (old_layout_hook.find("_work_layout_written") != std::string::npos) old_layout_hook.clear();
    const auto marker_prefix = "save-" + std::to_string(::getpid());
    const auto marker = paths.project_state(name) / (marker_prefix + "-completed");
    const auto layout_marker = paths.project_state(name) / (marker_prefix + "-written");
    const auto remove_markers = [&] {
        std::error_code ignored;
        fs::remove(marker, ignored);
        fs::remove(layout_marker, ignored);
    };
    remove_markers();
    const auto completion = "printf done > " + shell_quote(marker.string());
    const auto completion_hook = old_completion_hook.empty() ? completion
        : "( " + old_completion_hook + "\n) &&\n" + completion;
    const auto layout_hook = "_work_layout_written() { test -s \"$1\" && printf done > " +
        shell_quote(layout_marker.string()) + (old_layout_hook.empty() ? "" : "; " + old_layout_hook + " \"$@\"") +
        "; }; _work_layout_written";
    const auto reset_hooks = [&] {
        for (const auto& [option, old_hook] : {std::pair{completion_option, old_completion_hook},
                                               std::pair{layout_option, old_layout_hook}}) {
            try {
                if (old_hook.empty()) (void)tmux(name, {"set-option", "-gu", option});
                else (void)tmux(name, {"set-option", "-g", option, old_hook});
            } catch (...) { /* Best-effort cleanup if the server exited meanwhile. */ }
        }
        remove_markers();
    };
    const TerminationSignalsHeld signals_held;
    try {
        tmux_check(name, {"set-option", "-g", completion_option, completion_hook}, "Cannot configure save completion check");
        tmux_check(name, {"set-option", "-g", layout_option, layout_hook}, "Cannot configure snapshot write check");
    } catch (...) { reset_hooks(); throw; }
    try {
        // Upstream snapshot filenames have one-second resolution. Avoid
        // overwriting (and subsequently deleting) a save of the same second.
        // After `open --at` that need not be the one `last` points to.
        using namespace std::chrono;
        const auto now = system_clock::now();
        if (std::any_of(previous_files.begin(), previous_files.end(), [&](const fs::path& file) {
                std::error_code ignored;
                return floor<seconds>(fs::file_time_type::clock::to_sys(fs::last_write_time(file, ignored))) == floor<seconds>(now);
            })) std::this_thread::sleep_until(floor<seconds>(now) + seconds(1) + milliseconds(20));
        check(run_plugin(name, plugin / "scripts/save.sh"), "Saving failed");
        if (!fs::is_regular_file(marker))
            throw std::runtime_error("Resurrect did not complete saving. The previous snapshot was retained.");
        if (!fs::is_regular_file(layout_marker))
            throw std::runtime_error("Resurrect could not write a new snapshot to " + paths.snapshots(name).string() +
                                     ". The previous snapshot was retained.");
        if (!fs::is_regular_file(last))
            throw std::runtime_error("Resurrect did not produce a snapshot. Check the plugin and tmux versions.");
        normalize_snapshot(name, last);
        const auto expected = live_panes(name, last);
        if (saved_panes(last, false) != expected)
            throw std::runtime_error("Snapshot does not contain all current panes. Saving was not verified.");
        // Resurrect drops a snapshot identical to the previous one, but compares
        // before the normalization above. For a pane with an empty title its tab
        // parsing shifts the fields, so its output never matches the normalized
        // file and every save was kept. Drop the duplicate here instead.
        if (previous_link && fs::is_symlink(last) && fs::read_symlink(last) != previous_target &&
            fs::is_regular_file(previous_path) && without_pane_ids(read_file(last)) == without_pane_ids(previous_content)) {
            const auto duplicate = fs::canonical(last);
            point_last_at(last, previous_target);
            fs::remove(duplicate);
        }
        reset_hooks();
    } catch (...) {
        reset_hooks();
        // A failing plugin must not replace the last usable text snapshot.
        // Rollback is best effort: when the snapshot directory itself is
        // unwritable it fails too, and must not hide the original error.
        try {
            const bool link_unchanged = previous_link && fs::is_symlink(last) && fs::read_symlink(last) == previous_target;
            const bool content_unchanged = previous_file && fs::is_regular_file(previous_path) &&
                                           read_file(previous_path) == previous_content;
            if (previous_file && !content_unchanged) write_atomic(previous_path, previous_content);
            if (previous_link) {
                if (!link_unchanged) point_last_at(last, previous_target);
            } else if (previous_file && !content_unchanged) write_atomic(last, previous_content);
            else if (!previous_file) { std::error_code last_error; fs::remove(last, last_error); }
            // An unfinished snapshot must not show up in the history.
            for (const auto& file : snapshot_files()) if (!previous_files.contains(file)) fs::remove(file);
        } catch (...) { /* Keep reporting the original failure. */ }
        throw;
    }
    finish();
}
// Runs an on_start or on_stop command in the project's root. Returns its exit code.
int run_project_command(const Project& project, const std::string& command) {
    std::cout << "$ " << command << std::endl;
    const UserUmask restored;
    return run({"bash", "-c", "cd -- \"$1\" && eval \"$2\"", "bash", project.root.string(), command}, OutputCapture::inherit,
               {{"TMUX", std::nullopt}, {"TMUX_PANE", std::nullopt}, {"MTXSAVE_PROJECT", project.name},
                {command_variable, project.name + ":" + std::to_string(::getpid())}}).exit_code;
}
void kill_project(const Paths& paths, const std::string& name, const std::string& done = "Killed", bool update_alerts = true) {
    validate_name(name);
    require_executable("tmux");
    // Check before locking, which creates the state folder, so a typo leaves nothing behind.
    if (!fs::exists(paths.project_state(name)) && !running(name))
        throw std::runtime_error("Project '" + name + "' is not running.");
    ProjectLock lock(paths, name);
    if (!running(name)) throw std::runtime_error("Project '" + name + "' is not running.");
    // A broken configuration must not keep a project from being stopped.
    std::optional<Project> project;
    try { project = read_project(paths, name); }
    catch (const std::exception& error) { std::cerr << "mtxsave: An on_stop command won't run: " << error.what() << "\n"; }
    // From here on the rest must happen too, such as on_stop, even if the terminal
    // closes. tmux also ends the commands it runs itself when it stops. Commands
    // started from here get the default back, except for the closing terminal.
    std::signal(SIGHUP, SIG_IGN);
    for (const int signal : {SIGTERM, SIGPIPE}) std::signal(signal, [](int) {});
    tmux_check(name, {"kill-server"}, "Cannot stop project '" + name + "'");
    // Run from inside the project, this loses its terminal together with the server.
    if (enclosing_project() == name)
        if (const int null = ::open("/dev/null", O_RDWR | O_CLOEXEC); null >= 0)
            for (const int fd : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO})
                if (struct stat file{}; ::fstat(fd, &file) < 0 || !S_ISREG(file.st_mode)) ::dup2(null, fd);
    if (update_alerts) try_refresh_alerts(paths);
    std::cout << done << " " << name << "\n";
    if (project && !project->on_stop.empty())
        if (const int code = run_project_command(*project, project->on_stop))
            throw std::runtime_error(name + " has stopped, but its on_stop command failed (exit " + std::to_string(code) + ").");
}
// Saves a project, and stops it if that worked.
void stop_project(const Paths& paths, const std::string& name, bool update_alerts = true) {
    save_project(paths, name, true, true);
    kill_project(paths, name, "Stopped", update_alerts);
}
struct Totals { int done{0}, failed{0}; };
// Does something with one of several projects, if it is still running.
void do_one(const Paths& paths, const std::string& name, const std::function<void(const std::string&)>& action, Totals& totals) {
    try {
        // Another command may be stopping it. That is over once this gets the lock.
        { const ProjectLock wait(paths, name); }
        if (!require_answer(name)) return;
        action(name);
        ++totals.done;
    } catch (const std::exception& error) {
        std::cerr << "mtxsave: " << name << ": " << error.what() << "\n";
        ++totals.failed;
    }
}
// Does something with several projects at the same time, each in a process of its
// own. What those print is shown in the order of `names`, never mixed. Ctrl-C and
// others that end this end them too. Then this returns the signal, once they have.
int do_all(const Paths& paths, const std::vector<std::string>& names, const std::function<void(const std::string&)>& action, Totals& totals) {
    const auto limit = static_cast<std::size_t>(std::clamp(::sysconf(_SC_NPROCESSORS_ONLN), 1L, 8L));
    if (names.size() < 2 || limit < 2) {
        for (const auto& name : names) do_one(paths, name, action, totals);
        return 0;
    }
    struct Job { pid_t pid{0}; int out{-1}, err{-1}; std::optional<int> status; };
    std::vector<Job> jobs(names.size());
    std::size_t started = 0, active = 0, shown = 0;
    int ended_by = 0;  // A signal.
    std::cout.flush();
    // These are collected below instead of interrupting something. Not those that are ignored.
    sigset_t signals, previous;
    sigemptyset(&signals);
    sigaddset(&signals, SIGCHLD);
    for (const int signal : {SIGINT, SIGTERM, SIGHUP, SIGQUIT}) {
        struct sigaction current{};
        if (::sigaction(signal, nullptr, &current) == 0 && current.sa_handler == SIG_DFL) sigaddset(&signals, signal);
    }
    ::sigprocmask(SIG_BLOCK, &signals, &previous);
    const auto start = [&](std::size_t i) {
        auto& job = jobs[i];
        job.out = ::memfd_create("mtxsave", MFD_CLOEXEC);
        job.err = ::memfd_create("mtxsave", MFD_CLOEXEC);
        const auto pid = job.out < 0 || job.err < 0 ? -1 : ::fork();
        if (pid > 0) { job.pid = pid; return true; }
        if (pid < 0) {
            for (int* fd : {&job.out, &job.err}) if (*fd >= 0) { ::close(*fd); *fd = -1; }
            return false;
        }
        std::signal(SIGPIPE, [](int) {});  // Finishes even if nobody reads what it prints.
        ::sigprocmask(SIG_SETMASK, &previous, nullptr);
        if (const int terminal = ::fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3); terminal >= 0) notice_fd = terminal;
        ::dup2(job.out, STDOUT_FILENO);
        ::dup2(job.err, STDERR_FILENO);
        for (const auto& other : jobs)
            for (const int fd : {other.out, other.err}) if (fd >= 0) ::close(fd);
        Totals own;
        do_one(paths, names[i], action, own);
        std::cout.flush();
        ::_exit(own.failed ? 1 : own.done ? 0 : 2);
    };
    const auto show = [](int fd, std::ostream& stream) {
        char buffer[4096];
        for (off_t at = 0;;) {
            const auto count = ::pread(fd, buffer, sizeof buffer, at);
            if (count <= 0) break;
            stream.write(buffer, count);
            at += count;
        }
        stream.flush();
        ::close(fd);
    };
    while (shown < started || (started < names.size() && !ended_by)) {
        while (started < names.size() && active < limit && !ended_by && start(started)) { ++started; ++active; }
        if (active == 0 && started < names.size() && !ended_by) {  // Too many files or processes.
            ::sigprocmask(SIG_SETMASK, &previous, nullptr);
            do_one(paths, names[started], action, totals);
            std::cout.flush();
            ::sigprocmask(SIG_BLOCK, &signals, nullptr);
            jobs[started++].status = -1;
        }
        if (active > 0) {
            const int signal = ::sigwaitinfo(&signals, nullptr);
            if (signal > 0 && signal != SIGCHLD) {
                ended_by = signal;
                for (const auto& job : jobs) if (job.pid > 0 && !job.status) ::kill(job.pid, signal);
            }
            for (auto& job : jobs) {
                int status{};
                if (job.pid > 0 && !job.status && ::waitpid(job.pid, &status, WNOHANG) == job.pid) { job.status = status; --active; }
            }
        }
        for (; shown < started && jobs[shown].status; ++shown) {
            auto& job = jobs[shown];
            if (job.pid == 0) continue;
            show(job.err, std::cerr);
            show(job.out, std::cout);
            job.err = job.out = -1;
            if (WIFEXITED(*job.status)) {
                if (WEXITSTATUS(*job.status) == 0) ++totals.done;
                else if (WEXITSTATUS(*job.status) == 1) ++totals.failed;
            } else if (!ended_by) {
                std::cerr << "mtxsave: " << names[shown] << ": Ended by signal " << WTERMSIG(*job.status) << "\n";
                ++totals.failed;
            }
        }
    }
    ::sigprocmask(SIG_SETMASK, &previous, nullptr);
    return ended_by;
}
int stop_all_projects(const Paths& paths) {
    require_executable("tmux");
    Totals totals;
    // Those with an on_stop command, which may use the terminal, and the one this
    // runs in, which takes the terminal with it, come one at a time after the others.
    std::vector<std::string> together, in_turn;
    const auto current = enclosing_project();
    for (const auto& name : configured_projects(paths, true)) {
        if (!may_be_running(name)) continue;
        bool alone = name == current;
        try { alone = alone || !read_project(paths, name).on_stop.empty(); } catch (const std::exception&) {}  // Reported when it is stopped.
        (alone ? in_turn : together).push_back(name);
    }
    if (current && std::erase(in_turn, *current)) in_turn.push_back(*current);
    // As when stopping one project, closing the terminal doesn't leave the rest running.
    if (!together.empty()) {
        std::signal(SIGHUP, SIG_IGN);
        for (const int signal : {SIGTERM, SIGPIPE}) std::signal(signal, [](int) {});
        const int ended_by = do_all(paths, together, [&](const std::string& name) { stop_project(paths, name, false); }, totals);
        if (ended_by) {  // End at once, even if a server doesn't answer.
            if (totals.done && ::fork() == 0) {
                if (const int null = ::open("/dev/null", O_RDWR); null >= 0)
                    for (const int fd : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO}) ::dup2(null, fd);
                try_refresh_alerts(paths);
                ::_exit(0);
            }
            ::raise(ended_by);
        }
        if (totals.done) try_refresh_alerts(paths);
    }
    for (const auto& name : in_turn) do_one(paths, name, [&](const std::string& project) { stop_project(paths, project); }, totals);
    if (totals.done == 0 && totals.failed == 0) std::cout << "No running projects.\n";
    return totals.failed == 0 ? 0 : 1;
}
// Stopping the project this runs in would end this process half-way. Lets the
// terminal showing the project do it instead, after detaching. Returns whether it could.
bool stop_from_terminal(const std::string& name, const std::string& arguments) {
    const auto attached = tmux(name, {"display-message", "-p", "#{session_attached}"}, OutputCapture::complete);
    if (attached.exit_code != 0 || trim(attached.output) == "0") return false;
    return run({"tmux", "detach-client", "-E", "exec " + own_command() + " stop " + arguments}).exit_code == 0;
}
// Deletes a stopped project's configuration and its saved state (snapshots and
// generated files). Also cleans up state left behind without a configuration.
// Branch workspaces are ordinary projects whose root is in a git worktree. This
// record in the state folder says which branch, and of which project.
struct BranchRecord { std::string parent, branch, worktree; };
fs::path branch_file(const Paths& paths, const std::string& name) { return paths.project_state(name) / "branch"; }
std::optional<BranchRecord> read_branch_record(const Paths& paths, const std::string& name) {
    if (!fs::is_regular_file(branch_file(paths, name))) return std::nullopt;
    std::istringstream input(read_file(branch_file(paths, name)));
    BranchRecord record;
    if (!std::getline(input, record.parent) || !std::getline(input, record.branch) || !std::getline(input, record.worktree)) return std::nullopt;
    return record;
}
ProcessResult git(const fs::path& directory, std::vector<std::string> args, OutputCapture capture = OutputCapture::complete) {
    args.insert(args.begin(), {"git", "-C", directory.string()});
    const UserUmask restored;  // Git creates the user's files.
    return run(args, capture, {{"GIT_DIR", std::nullopt}, {"GIT_WORK_TREE", std::nullopt}, {"GIT_INDEX_FILE", std::nullopt}});
}
void delete_project(const Paths& paths, const std::string& name, bool with_worktree = false) {
    validate_name(name);
    const auto file = paths.project(name);
    const auto state = paths.project_state(name);
    // Check before locking, which creates the state folder, so a typo leaves nothing behind.
    if (!fs::exists(fs::symlink_status(file)) && !fs::exists(fs::symlink_status(state)))
        (void)existing_project_file(paths, name);
    ProjectLock lock(paths, name);
    // A running server would write a new snapshot when a client detaches.
    if (executable("tmux") && running(name))
        throw std::runtime_error("Project '" + name + "' is running. Stop it first with: mtxsave stop " + name);
    const auto branch = read_branch_record(paths, name);
    if (with_worktree) {
        if (!branch) throw std::runtime_error("'" + name + "' is not a branch workspace. Nothing was deleted.");
        if (!fs::is_directory(branch->worktree))
            throw std::runtime_error("Nothing was deleted, because the worktree is no longer in " + branch->worktree +
                                     ".\nTo delete only the project: mtxsave delete " + name);
        const auto worktree = fs::canonical(branch->worktree);
        for (const auto& other : configured_projects(paths, false)) {
            if (other == name) continue;
            fs::path root;
            try { root = fs::weakly_canonical(read_project(paths, other).root); } catch (const std::exception&) { continue; }
            const auto inside = root.lexically_relative(worktree);
            if (!inside.empty() && *inside.begin() != "..")
                throw std::runtime_error("Nothing was deleted, because the project '" + other + "' uses the worktree too.");
        }
        const auto loose = git(worktree, {"rev-list", "-n", "1", "HEAD", "--not", "--branches", "--tags", "--remotes"});
        if (loose.exit_code == 0 && !trim(loose.output).empty())
            throw std::runtime_error("Nothing was deleted, because the worktree has commits that aren't on any branch.\nTo keep them, run this in " +
                                     branch->worktree + ": git branch NAME");
        // Without --force, git keeps a worktree that has changes or untracked files.
        if (const auto result = git(worktree, {"-c", "status.showUntrackedFiles=normal", "worktree", "remove", branch->worktree}); result.exit_code != 0)
            throw std::runtime_error("Nothing was deleted, because git kept the worktree:\n" + trim(result.output));
    }
    if (fs::exists(fs::symlink_status(file)) && !fs::remove(file))
        throw std::runtime_error("Cannot delete project configuration: " + file.string());
    for (const auto& entry : fs::directory_iterator(state))
        if (entry.path().filename() != "lock") fs::remove_all(entry.path());
    const auto last_project = paths.state / "last-project";
    if (fs::is_regular_file(last_project) && trim(read_file(last_project)) == name) fs::remove(last_project);
    const auto previous = paths.state / "previous-project";
    if (fs::is_regular_file(previous) && trim(read_file(previous)) == name) fs::remove(previous);
    // Best effort: the state folder now holds only its lock file.
    std::error_code ignored;
    fs::remove(state / "lock", ignored);
    fs::remove(state, ignored);
    std::cout << "Deleted " << name << " and its snapshots\n";
    if (branch && with_worktree) std::cout << "Removed the worktree " << branch->worktree << ". The branch " << branch->branch << " still exists.\n";
    else if (branch && fs::is_directory(branch->worktree))
        std::cout << "Its files are still in " << branch->worktree << "\nTo remove them too: git -C " << shell_quote(branch->worktree)
                  << " worktree remove " << shell_quote(branch->worktree) << "\n";
}
// Makes an earlier save the one that opening the project restores.
void go_back_to(const Paths& paths, const std::string& name, const fs::path& save) {
    // Keeps it from being deleted as an old one, which saving does.
    fs::last_write_time(save, fs::file_time_type::clock::now());
    if (running(name)) {
        try { stop_project(paths, name); }  // Saves it, so that nothing is lost.
        catch (const std::exception& error) {
            if (running(name)) throw;
            std::cerr << "mtxsave: " << error.what() << "\n";  // Only on_stop failed.
        }
    }
    ProjectLock lock(paths, name);
    if (running(name)) throw std::runtime_error("'" + name + "' was opened in the meantime. Try again.");
    if (!fs::is_regular_file(save)) throw std::runtime_error("That save was deleted, as it was too old.");
    point_last_at(paths.snapshots(name) / "last", save.filename());
}

struct RecoveryTarget {
    std::string server, session;
    std::set<std::string> windows;
};
bool decimal(const std::string& text) {
    return !text.empty() && text.find_first_not_of("0123456789") == std::string::npos;
}
RecoveryTarget recovery_target(const std::string& name) {
    if (socket_of(name) == Socket::suspended) not_responding(name);
    // Keep TMUX_PANE only when it belongs to this project, so that a project
    // with several sessions gets the new window in the one we are using.
    const auto result = run(tmux_args(name, {"list-windows", "-F", "#{pid}\t#{session_id}\t#{@mtxsave_starting}\t#{window_name}"}),
                            OutputCapture::complete, enclosing_project() == name ? Environment{} : clean_tmux, answer_time);
    if (result.timed_out) not_responding(name);
    if (result.exit_code != 0 || result.output.empty())
        throw std::runtime_error("Project '" + name + "' is not running. Open it with: mtxsave open " + name);
    RecoveryTarget target;
    std::istringstream input(result.output);
    for (std::string line; std::getline(input, line);) {
        const auto fields = split_tabs(line);
        if (fields.size() < 4 || !decimal(fields[0]) || !fields[1].starts_with('$') || !decimal(fields[1].substr(1)))
            throw std::runtime_error("Cannot identify the current tmux session.");
        if (!fields[2].empty()) throw std::runtime_error("Project '" + name + "' hasn't finished opening. Open it again before recovering a window.");
        target.server = fields[0];
        target.session = fields[1];
        target.windows.insert(without_escapes(fields[3]));
    }
    return target;
}

// The plugin's full restore switches clients and selects panes by index. Here
// only its process list and strategies apply. Type into new pane IDs exclusively.
// Returns how many panes were left with a shell as their conversation is open elsewhere.
std::size_t restart_window_programs(const Project& project, const SavedWindow& window, const std::vector<std::string>& ids) {
    if (project.resurrect_processes == "false") return 0;
    std::vector<std::vector<std::string>> commands;
    std::optional<std::set<std::string>> conversations;
    std::set<std::string> queued;
    std::size_t already_open = 0;
    const auto scripts = require_plugin() / "scripts";
    for (std::size_t i = 0; i < window.panes.size(); ++i) {
        const auto& pane = window.panes[i];
        if (pane.command.empty() || !safe_to_restore(pane.command)) continue;
        if (!project.claude_sessions && (pane.command == "claude" || pane.command.starts_with("claude "))) continue;
        if (!project.codex_sessions && (pane.command == "codex" || pane.command.starts_with("codex "))) continue;
        if (const auto conversation = conversation_of(pane.command); !conversation.empty()) {
            // One whose window was just closed needs a moment to go away.
            for (int tries = 0; !conversations || (!queued.contains(conversation) && conversations->contains(conversation) && tries < 10); ++tries) {
                if (conversations) std::this_thread::sleep_for(std::chrono::milliseconds(50));
                conversations = open_conversations();
            }
            if (conversations->contains(conversation) || !queued.insert(conversation).second) { ++already_open; continue; }
        }
        commands.push_back({"bash", "-c", R"sh(
            CURRENT_DIR=$1
            . "$1/variables.sh" && . "$1/helpers.sh" && . "$1/process_restore_helpers.sh" || exit 1
            restore_pane_processes_enabled || exit 0
            _restore_all_processes || _process_on_the_restore_list "$2" || exit 0
            command=$(_get_inline_strategy "$2")
            [ -n "$command" ] || command=$2
            if _strategy_exists "$command"; then
                command=$("$(_get_strategy_file "$command")" "$2" "$3") || exit 1
            fi
            tmux send-keys -t "$4" -l -- "$command" \; send-keys -t "$4" Enter
        )sh", "bash", scripts.string(), pane.command, pane.directory, ids[i]});
    }
    if (!commands.empty())
        for (const auto& result : run_all(commands, plugin_environment(project.name)))
            check(result, "Cannot start a recovered program");
    return already_open;
}

std::size_t check_window(const Recovery& choice) {
    const auto& window = choice.window;
    const auto invalid = std::runtime_error("Invalid window layout or pane in save " + std::to_string(choice.save.number) + ". Nothing was recovered.");
    // tmux can silently drop cells of a layout if given too few panes. Each
    // WxH is a cell, and every [ or { makes one of those cells a container.
    const auto cells = std::count(window.layout.begin(), window.layout.end(), 'x');
    const auto containers = std::count_if(window.layout.begin(), window.layout.end(), [](char c) { return c == '[' || c == '{'; });
    if (window.session.empty() || !decimal(window.index) || window.panes.empty() || window.layout.find(',') != 4 ||
        cells - containers != static_cast<std::ptrdiff_t>(window.panes.size()) ||
        (window.automatic_rename != ":" && window.automatic_rename != "on" && window.automatic_rename != "off")) throw invalid;
    std::set<std::string> indexes;
    std::optional<std::size_t> active;
    for (std::size_t i = 0; i < window.panes.size(); ++i) {
        const auto& pane = window.panes[i];
        if (!decimal(pane.index) || !indexes.insert(pane.index).second || !pane.directory.starts_with('/')) throw invalid;
        if (!fs::is_directory(pane.directory)) throw std::runtime_error("Saved working directory no longer exists: " + pane.directory);
        if (pane.active) {
            if (active) throw invalid;
            active = i;
        }
    }
    if (!active) throw invalid;
    return *active;
}
void recover_window(const Paths& paths, const std::string& name, const std::optional<std::string>& wanted, const std::string& at) {
    (void)existing_project_file(paths, name);
    require_executable("tmux");
    const auto before = recovery_target(name);
    const auto choice = choose_window(saves_of(paths, name), name, wanted, at, before.windows);
    if (!choice) return;

    // A save may run while the picker is open. Never resolve a history number
    // again after that: pruning old snapshots can change the numbering.
    ProjectLock lock(paths, name);
    const auto project = read_project(paths, name);
    const auto target = recovery_target(name);
    const auto& window = choice->window;
    const auto& save = choice->save;
    if (target.server != before.server || target.session != before.session || !fs::is_regular_file(save.file))
        throw std::runtime_error("The session or saved window changed. Try recovering it again.");
    const auto windows = saved_windows(save.file);
    if (std::find(windows.begin(), windows.end(), window) == windows.end())
        throw std::runtime_error("The saved window changed. Try recovering it again.");
    const auto active = check_window(*choice);
    auto label = window.name;
    if (target.windows.contains(label)) {
        const auto base = label + "-recovered";
        label = base;
        for (int n = 2; target.windows.contains(label); ++n) label = base + "-" + std::to_string(n);
    }
    // Only the most recent output is kept. Never replay a different save's
    // text, even if it happens to have exactly the same pane numbers.
    const auto output = output_directory(paths, name);
    std::string shell;
    if (project.terminal_output && fs::is_regular_file(output / output_snapshot) &&
        trim(read_file(output / output_snapshot)) == save.file.filename().string())
        shell = start_shell(server_option(name, "default-shell"), server_option(name, "default-command"));

    const TerminationSignalsHeld signals_held;
    std::string id;
    std::vector<std::string> panes;
    bool across = false, tiled = false;
    std::size_t already_open = 0;
    try {
        for (const auto& pane : window.panes) {
            std::vector<std::string> args;
            if (panes.empty())
                args = {"new-window", "-d", "-t", target.session + ":", "-n", argument_escape(format_escape(label))};
            else args = {"split-window", across ? "-dh" : "-dv", "-t", panes.back()};
            args.insert(args.end(), {"-P", "-F", "#{window_id} #{pane_id} #{window_width} #{window_height}",
                                     "-c", argument_escape(format_escape(pane.directory))});
            const auto file = window.session + ":" + window.index + "." + pane.index;
            if (!shell.empty() && file.find('/') == std::string::npos && file.size() <= 240 && fs::is_regular_file(fs::symlink_status(output / file)))
                args.insert(args.end(), {"/bin/sh", "-c", "cat -- " + shell_quote((output / file).string()) + "; " + shell});
            const auto result = tmux(name, std::move(args));
            check(result, "Cannot create a recovered pane");
            std::string created, pane_id;
            std::size_t width = 0, height = 0;
            std::istringstream fields(result.output);
            if (!(fields >> created >> pane_id >> width >> height) || !created.starts_with('@') || !decimal(created.substr(1)) ||
                !pane_id.starts_with('%') || !decimal(pane_id.substr(1)) ||
                (!id.empty() && created != id)) throw std::runtime_error("Cannot identify the recovered pane.");
            id = created;
            panes.push_back(pane_id);
            // Split along the longer axis and give the last pane all available
            // space for the next split. A divider costs one more cell per pane.
            if (panes.size() == 1) {
                across = width >= height;
                tiled = 2 * window.panes.size() - 1 > std::max(width, height);
            } else if (panes.size() < window.panes.size()) {
                if (tiled) tmux_check(name, {"select-layout", "-t", id, "tiled"}, "Cannot tile the recovered panes");
                else tmux_check(name, {"resize-pane", "-t", pane_id, across ? "-L" : "-U", std::to_string(std::max(width, height))},
                                "Cannot make room for a recovered pane");
            }
        }
        TmuxCommands commands;
        commands.add({"select-layout", "-t", id, "--", window.layout});
        for (std::size_t i = 0; i < panes.size(); ++i)
            commands.add({"select-pane", "-t", panes[i], "-T", format_escape(window.panes[i].title)});
        if (label == window.name && window.automatic_rename == ":")
            commands.add({"set-option", "-wu", "-t", id, "automatic-rename"});
        else if (label == window.name && window.automatic_rename == "on")
            commands.add({"set-option", "-w", "-t", id, "automatic-rename", "on"});
        commands.add({"select-pane", "-t", panes[active]});
        if (window.zoomed) commands.add({"resize-pane", "-Z", "-t", panes[active]});
        for (const auto& batch : commands.batches()) tmux_check(name, batch, "Cannot restore the saved layout");
        already_open = restart_window_programs(project, window, panes);
        if (enclosing_project() == name) tmux_check(name, {"select-window", "-t", id}, "Cannot select the recovered window");
    } catch (...) {
        if (!id.empty()) (void)tmux(name, {"kill-window", "-t", id});
        throw;
    }
    std::cout << "Recovered " << label << " from save " << save.number << " in " << name << "\n";
    if (already_open) std::cout << "A conversation in it is already open, so its pane has a shell instead.\n";
}
// The tmux session is named after the project when it is created. Rename it
// in the snapshot the next open restores, so tmux shows the new name. Sessions
// the user renamed themselves are left alone.
bool has_session(const std::string& snapshot, const std::string& session) {
    std::istringstream input(snapshot);
    for (std::string line; std::getline(input, line);)
        if (line.starts_with("pane\t") && split_tabs(line)[1] == session) return true;
    return false;
}
std::string rename_snapshot_session(const std::string& snapshot, const std::string& old_name, const std::string& new_name) {
    if (has_session(snapshot, new_name)) return snapshot;  // Two sessions must not become one.
    std::istringstream input(snapshot);
    std::ostringstream output;
    std::string line;
    while (std::getline(input, line)) {
        auto fields = split_tabs(line);
        // pane and window lines name their session in field 1; state and
        // grouped_session lines name two sessions, in fields 1 and 2.
        const std::size_t end = (fields[0] == "state" || fields[0] == "grouped_session") ? 3
                              : (fields[0] == "pane" || fields[0] == "window") ? 2 : 1;
        for (std::size_t i = 1; i < end && i < fields.size(); ++i)
            if (fields[i] == old_name) fields[i] = new_name;
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (i) output << '\t';
            output << fields[i];
        }
        output << '\n';
    }
    return output.str();
}
// Renames a stopped project: its configuration, its snapshots, and the
// most-recent-project record. A running server keeps the old name in its
// socket and save hooks, so it must be stopped first.
void rename_project(const Paths& paths, const std::string& old_name, const std::string& new_name) {
    validate_name(old_name);
    validate_name(new_name);
    if (old_name == new_name) throw std::runtime_error("The new name is the same as the old one.");
    // Check before locking, which creates state folders, so a typo leaves nothing behind.
    (void)existing_project_file(paths, old_name);
    // Lock in name order, so that two renames cannot deadlock.
    ProjectLock first_lock(paths, std::min(old_name, new_name));
    ProjectLock second_lock(paths, std::max(old_name, new_name));
    const auto old_file = existing_project_file(paths, old_name);
    const auto new_file = paths.project(new_name);
    if (fs::exists(fs::symlink_status(new_file)))
        throw std::runtime_error("Project already exists: " + new_name + ". Nothing was renamed.");
    if (executable("tmux")) {
        for (const auto& name : {old_name, new_name})
            if (socket_of(name) == Socket::suspended) not_responding(name);
        const auto answers = run_all({tmux_args(old_name, {"has-session"}), tmux_args(new_name, {"has-session"})}, clean_tmux);
        if (answers[0].exit_code == 0)
            throw std::runtime_error("Project '" + old_name + "' is running. Stop it first with: mtxsave stop " + old_name);
        if (answers[1].exit_code == 0)
            throw std::runtime_error("A tmux server for '" + new_name + "' is running. Stop it with: mtxsave stop " + new_name);
    }
    const auto old_state = paths.project_state(old_name);
    const auto new_state = paths.project_state(new_name);
    // Locking created new_state with only its lock file. Anything else there
    // belongs to a deleted project of that name and must not be mixed in.
    for (const auto& entry : fs::directory_iterator(new_state))
        if (entry.path().filename() != "lock")
            throw std::runtime_error("Saved state from a deleted project named '" + new_name + "' is still in " +
                                     new_state.string() + ". Remove it with: mtxsave delete " + new_name + ". Nothing was renamed.");
    std::vector<fs::path> entries;
    for (const auto& entry : fs::directory_iterator(old_state))
        if (entry.path().filename() != "lock") entries.push_back(entry.path().filename());
    const auto last = paths.snapshots(old_name) / "last";
    const bool name_taken = fs::is_regular_file(last) && has_session(read_file(last), new_name);
    std::set<fs::path> saves;
    if (fs::is_regular_file(last)) saves.insert(fs::canonical(last));
    for (const auto& save : saves_of(paths, old_name)) saves.insert(fs::canonical(save.file));
    std::vector<Rewrite> rewrites;
    for (const auto& save : saves) {
        const auto original = read_file(save);
        if (auto renamed = rename_snapshot_session(original, old_name, new_name); renamed != original)
            rewrites.push_back({save, std::move(renamed), fs::last_write_time(save)});  // The time decides when old saves are deleted.
    }
    std::optional<TerminationSignalsHeld> signals_held(std::in_place);  // Ctrl-C waits, instead of leaving half a project.
    std::vector<fs::path> moved;
    bool configured = false;
    try {
        // This takes the longest and can fail, for example if the disk is full. So nothing is changed before.
        write_new_versions(rewrites);
        const auto old_folder = fs::canonical(old_state);
        for (const auto& entry : entries) {
            fs::rename(old_state / entry, new_state / entry);
            moved.push_back(entry);
        }
        fs::rename(old_file, new_file);
        configured = true;
        for (const auto& rewrite : rewrites) {
            const auto inside = rewrite.path.lexically_relative(old_folder);  // Unless the user has linked it to somewhere else.
            const auto save = *inside.begin() == ".." ? rewrite.path : new_state / inside;
            fs::rename(new_version(save), save);
        }
        if (const auto output = output_directory(paths, new_name); !name_taken && fs::is_directory(output)) {
            std::vector<std::string> files;
            for (const auto& entry : fs::directory_iterator(output)) files.push_back(entry.path().filename().string());
            for (const auto& file : files)
                if (file.starts_with(old_name + ":")) fs::rename(output / file, output / (new_name + file.substr(old_name.size())));
        }
    } catch (...) {
        // Put back whatever was moved, so the old project stays usable.
        std::error_code ignored;
        if (configured) fs::rename(new_file, old_file, ignored);
        for (const auto& entry : moved) fs::rename(new_state / entry, old_state / entry, ignored);
        for (const auto& rewrite : rewrites) fs::remove(new_version(rewrite.path), ignored);
        throw;
    }
    for (const char* record : {"last-project", "previous-project"})
        if (const auto file = paths.state / record; fs::is_regular_file(file) && trim(read_file(file)) == old_name)
            write_atomic(file, new_name + "\n");
    for (const auto& name : configured_projects(paths, false))  // Its branch workspaces.
        if (const auto record = read_branch_record(paths, name); record && record->parent == old_name)
            write_atomic(branch_file(paths, name), new_name + "\n" + record->branch + "\n" + record->worktree + "\n");
    signals_held.reset();
    if (executable("tmux"))  // Running projects remember which one a terminal came from.
        for (const auto& name : configured_projects(paths, false)) {
            if (socket_of(name) != Socket::open || !running(name)) continue;
            std::istringstream options(tmux(name, {"show-options", "-g"}, OutputCapture::complete).output);
            for (std::string line; std::getline(options, line);)
                if (const auto space = line.find(' '); line.starts_with(previous_option) && line.substr(space + 1) == old_name)
                    (void)tmux(name, {"set-option", "-g", line.substr(0, space), new_name});
        }
    // Best effort: the old state folder now holds only its lock file.
    std::error_code ignored;
    fs::remove(old_state / "lock", ignored);
    fs::remove(old_state, ignored);
    std::cout << "Renamed " << old_name << " to " << new_name << "\n";
}
// Builds the configured windows and panes in a new detached session named
// after the project, the way tmuxinator did before 0.4.0. Windows and panes are
// targeted by their ids (@1, %1), so base-index and pane-base-index settings in
// tmux.conf don't matter.
void create_workspace(const Paths& paths, const Project& project) {
    const auto& name = project.name;
    const auto& windows = project.windows;
    const auto root = format_escape(project.root.string());
    const std::string printed = "id ", finished = "finished";
    std::vector<std::vector<std::string>> panes(windows.size());
    std::vector<std::string> window_ids;
    // Runs steps that each belong to a window, and returns the ids they print. Each
    // ends by printing `finished`, which tells the window of one that failed.
    const auto run_steps = [&](const TmuxCommands& commands, const std::vector<std::size_t>& steps) {
        std::vector<std::string> ids;
        std::size_t done = 0;
        for (const auto& batch : commands.batches()) {
            auto result = tmux(name, batch, OutputCapture::complete);
            std::istringstream lines(result.output);
            result.output.clear();
            for (std::string line; std::getline(lines, line);) {
                if (line == finished) ++done;
                else if (line.starts_with(printed)) ids.push_back(line.substr(printed.size()));
                else result.output += line + "\n";
            }
            check(result, ids.empty() && window_ids.empty() ? "Cannot create the project session"
                                      : "Cannot create window " + windows[steps[std::min(done, steps.size() - 1)]].name);
        }
        return ids;
    };
    {
        TmuxCommands commands;
        std::vector<std::size_t> steps;
        for (std::size_t w = 0; w < windows.size(); ++w) {
            if (w == 0) {
                commands.add({"-f", (paths.project_state(name) / "tmux.conf").string(),
                              "new-session", "-d", "-s", name, "-n", windows[w].name, "-c", root, "-P", "-F", printed + "#{window_id}"});
                commands.add({"set-option", "-g", starting_option, "1"});
            } else commands.add({"new-window", "-d", "-t", "=" + name + ":", "-n", windows[w].name, "-c", root, "-P", "-F", printed + "#{window_id}"});
            commands.add({"display-message", "-p", finished});
            steps.push_back(w);
        }
        // Asked for last, as hooks in the user's tmux.conf may have added panes.
        commands.add({"list-panes", "-a", "-F", printed + "#{window_id} #{pane_active} #{pane_id}"});
        // The first command starts the server, so it loads the project's tmux.conf.
        const UserUmask restored;  // The server passes its umask on to every pane.
        const auto ids = run_steps(commands, steps);
        std::map<std::string, std::string> active;
        for (const auto& id : ids) {
            std::istringstream fields(id);
            std::string window, is_active, pane;
            fields >> window >> is_active >> pane;
            if (pane.empty()) window_ids.push_back(window);
            else if (is_active == "1") active[window] = pane;
        }
        for (std::size_t w = 0; w < windows.size(); ++w) {
            if (w >= window_ids.size() || !active.contains(window_ids[w])) throw std::runtime_error("Cannot create window " + windows[w].name + "\nIt has closed.");
            panes[w].push_back(active[window_ids[w]]);
        }
    }
    // Every split needs the id of the pane before it, so each round adds one pane to every window.
    for (std::size_t i = 1;; ++i) {
        TmuxCommands commands;
        std::vector<std::size_t> steps;
        for (std::size_t w = 0; w < windows.size(); ++w) {
            if (i >= windows[w].panes.size()) continue;
            // Splitting the newest pane keeps panes in configuration order.
            commands.add({"split-window", "-d", "-t", panes[w].back(), "-c", root, "-P", "-F", printed + "#{pane_id}"});
            // Applying the layout after each split leaves room for the next one.
            commands.add({"select-layout", "-t", window_ids[w], windows[w].layout});
            commands.add({"display-message", "-p", finished});
            steps.push_back(w);
        }
        if (steps.empty()) break;
        const auto ids = run_steps(commands, steps);
        if (ids.size() != steps.size()) throw std::runtime_error("Cannot create the panes of " + name);
        for (std::size_t n = 0; n < steps.size(); ++n) panes[steps[n]].push_back(ids[n]);
    }
    TmuxCommands commands;
    std::vector<std::size_t> steps;
    for (std::size_t w = 0; w < windows.size(); ++w) {
        commands.add({"select-layout", "-t", window_ids[w], windows[w].layout});
        for (std::size_t i = 0; i < panes[w].size(); ++i) {
            if (windows[w].panes[i].empty()) continue;  // A blank pane is a shell.
            commands.add({"send-keys", "-t", panes[w][i], "-l", "--", windows[w].panes[i]});
            commands.add({"send-keys", "-t", panes[w][i], "Enter"});
        }
        commands.add({"select-pane", "-t", panes[w].front()});
        commands.add({"display-message", "-p", finished});
        steps.push_back(w);
    }
    commands.add({"select-window", "-t", window_ids.front()});
    (void)run_steps(commands, steps);
}
// Replaces this process with a tmux client, so switching between projects
// doesn't leave a chain of waiting processes behind.
[[noreturn]] void attach(const std::string& name) {
    std::cout.flush();
    ::unsetenv("TMUX");
    ::unsetenv("TMUX_PANE");
    const UserUmask restored;  // When switching, the client runs mtxsave again.
    auto args = tmux_args(name, {"attach-session"});
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    ::execvp(argv[0], argv.data());
    throw std::runtime_error("Attaching failed: " + std::string(std::strerror(errno)));
}
// The shell command a client of project `from` runs in place of itself to show
// project `to`. Opening there rather than here gives a new server the
// environment of the terminal, not the one of a pane in another project.
std::string switch_command(const std::string& from, const std::string& to, bool fresh) {
    return "exec " + own_command() + " open " + to + (fresh ? " --fresh" : "") + " --return-to " + from;
}
// Moves the client this was run from to another project. Its detach hook saves
// the project it leaves, which keeps running.
void switch_project(const Paths& paths, const std::string& from, const std::string& to, bool fresh,
                    const std::string& client = "") {
    if (from == to) { std::cout << "Already in " << to << "\n"; return; }
    // Report what can be checked now, while the current project is still on screen.
    (void)read_project(paths, to);
    (void)require_plugin();
    (void)require_answer(to);
    std::vector<std::string> args{"tmux", "detach-client", "-E", switch_command(from, to, fresh)};
    if (!client.empty()) args.insert(args.end(), {"-t", client});
    check(run(args), "Cannot switch to " + to);
}
// Where a terminal came from is kept for each one, as several can show the same project.
std::string previous_option_of(const std::string& terminal) {
    std::string option = std::string(previous_option) + "_";
    for (const char c : terminal) option += std::isalnum(static_cast<unsigned char>(c)) ? c : '_';
    return option;
}
// The project to go back to: inside one, where it was switched to from, or else
// the one used before.
std::string previous_project(const Paths& paths, std::string client) {
    const auto current = enclosing_project();
    std::vector<std::string> candidates;
    const auto record = [&](const char* name) {
        const auto file = paths.state / name;
        return fs::is_regular_file(file) ? trim(read_file(file)) : "";
    };
    const auto last = record("last-project");
    if (current) {
        // TMUX and TMUX_PANE are kept, so tmux finds the terminal this was run from.
        if (client.empty()) client = trim(run({"tmux", "display-message", "-p", "#{client_name}"}, OutputCapture::complete).output);
        candidates = {server_option(*current, previous_option_of(client)), server_option(*current, previous_option), last};
    }
    candidates.push_back(record("previous-project"));
    for (const auto& name : candidates)  // Outside a project, plain mtxsave opens the last one.
        if (is_valid_name(name) && name != current && (current || name != last) && fs::is_regular_file(paths.project(name))) return name;
    throw std::runtime_error("There is no previous project yet.");
}
// `client` is the terminal to switch, if not the one this runs in. `from` is the
// project it is coming from.
// Ctrl-C ends what is running in the terminal, but not this process, while this exists.
class InterruptsNoted {
public:
    InterruptsNoted() {
        noted_ = 0;
        struct sigaction action{};
        action.sa_handler = [](int) { noted_ = 1; };  // Without SA_RESTART, so that waiting for a key ends.
        ::sigaction(SIGINT, &action, &previous_);
    }
    ~InterruptsNoted() { ::sigaction(SIGINT, &previous_, nullptr); }
    InterruptsNoted(const InterruptsNoted&) = delete;
    InterruptsNoted& operator=(const InterruptsNoted&) = delete;
    bool noted() const { return noted_ != 0; }
private:
    static inline volatile std::sig_atomic_t noted_ = 0;
    struct sigaction previous_{};
};
// Waits for Enter. Returns false on Ctrl-C and Ctrl-D.
bool wait_for_enter() {
    const InterruptsNoted interrupts;
    for (char c = 0; ::read(STDIN_FILENO, &c, 1) == 1;)
        if (c == '\n') return true;
    return false;
}
void open_project(const Paths& paths, const std::string& name, bool no_attach, bool fresh,
                  const std::string& client = "", const std::string& from = "") {
    validate_name(name);
    if (!no_attach) {
        if (const auto current = enclosing_project()) { switch_project(paths, *current, name, fresh, client); return; }
    }
    // Check before locking, which creates the state folder, so a typo leaves nothing behind.
    (void)existing_project_file(paths, name);
    if (executable("tmux")) (void)require_answer(name);
    {
        ProjectLock lock(paths, name);
        const auto project = read_project(paths, name);
        require_executable("tmux");
        if (!no_attach) {
            if (!::isatty(STDIN_FILENO) || !::isatty(STDOUT_FILENO))
                throw std::runtime_error("Opening interactively needs a terminal. Use --no-attach for headless startup.");
            if (const char* value = std::getenv("TMUX"); value && *value)
                throw std::runtime_error("This tmux server doesn't belong to mtxsave. Open projects from a regular terminal, or from inside another project.");
        }
        const auto plugin = require_plugin();
        prepare_config(paths, project);
        auto found = server_settings(name);
        if (found.running && found.starting) {
            tmux_check(name, {"kill-server"}, "Cannot stop a tmux server that was interrupted while starting");
            // Until it has gone, a new one can't start.
            for (int i = 0; i < 500 && may_be_running(name); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
            found.running = false;
        }
        if (found.running) {
            if (found.replaying) reset_output_options(name);
            configure_server(paths, project, plugin, found);
            // Go to the window that rang, unless someone is using the project in another terminal.
            if (!no_attach && !found.ringing.empty() && !found.bell && !found.attached)
                (void)tmux(name, {"select-window", "-t", found.ringing.front()});
            std::cout << "Reusing running project " << name << "\n";
        } else {
            const auto last = paths.snapshots(name) / "last";
            const bool restore = !fresh && (fs::exists(last) || fs::is_symlink(last));
            const auto expected = restore ? saved_panes(last, true) : std::set<std::string>{};
            if (!restore && !fs::is_directory(project.root))
                throw std::runtime_error("Project root does not exist: " + project.root.string());
            if (!project.on_start.empty()) {
                const InterruptsNoted interrupts;
                const int code = run_project_command(project, project.on_start);
                if (interrupts.noted()) throw std::runtime_error("Opening " + name + " was cancelled.");
                if (code != 0) {
                    std::cerr << "mtxsave: The on_start command failed (exit " << code << ").\n";
                    if (!no_attach) {
                        std::cerr << "Press Enter to open " << name << " anyway, or Ctrl-C to cancel." << std::flush;
                        if (!wait_for_enter()) throw std::runtime_error("Opening " + name + " was cancelled.");
                    }
                }
            }
            // Ctrl-C from here on takes effect when the project is either complete or gone.
            const TerminationSignalsHeld signals_held;
            if (restore) {
                {
                    const UserUmask restored;  // The server passes its umask on to every pane.
                    tmux_check(name, {"-f", (paths.project_state(name) / "tmux.conf").string(),
                                     "new-session", "-d", "-s", "0", ";", "set-option", "-g", starting_option, "1"},
                               "Cannot start restoration server");
                }
                try {
                    configure_server(paths, project, plugin, server_settings(name));
                    restore_snapshot(paths, project, plugin, expected.size());
                    if (live_panes(name, last) != expected)
                        throw std::runtime_error("Restoration did not recreate the saved panes. The snapshot was left untouched.");
                    restore_selection(name, last);
                    if (const auto base = server_option(name, "@mtxsave_pane_base"); !base.empty())
                        tmux_check(name, {"set-option", "-gw", "pane-base-index", base, ";", "set-option", "-gu", "@mtxsave_pane_base"}, "Cannot finish restoring");
                } catch (...) {
                    (void)tmux(name, {"kill-server"});
                    std::error_code ignored;
                    fs::remove_all(restoring_directory(paths, name), ignored);
                    throw;
                }
                std::cout << "Restored " << name << "\n";
            } else {
                try {
                    create_workspace(paths, project);
                    configure_server(paths, project, plugin, server_settings(name));
                } catch (...) {
                    (void)tmux(name, {"kill-server"});
                    throw;
                }
                std::cout << "Created workspace for " << name << "\n";
            }
            tmux_check(name, {"set-option", "-gu", starting_option}, "Cannot finish starting " + name);
        }
        const auto last_project = paths.state / "last-project";
        if (const auto before = fs::is_regular_file(last_project) ? trim(read_file(last_project)) : ""; !before.empty() && before != name)
            write_atomic(paths.state / "previous-project", before + "\n");
        write_atomic(last_project, name + "\n");
        const char* terminal = no_attach ? nullptr : ::ttyname(STDIN_FILENO);
        if (!from.empty() && from != name) {
            (void)tmux(name, {"set-option", "-g", previous_option, from});
            if (terminal) (void)tmux(name, {"set-option", "-g", previous_option_of(terminal), from});
        } else if (terminal) (void)tmux(name, {"set-option", "-gu", previous_option_of(terminal)});  // From an older terminal.
    } // Release the lock before attaching: the detach hook needs it to save.
    try_refresh_alerts(paths);
    if (!no_attach) attach(name);
}
// Saves every running project. A failure in one project does not stop the
// others; returns 1 if any save failed.
int save_all_projects(const Paths& paths, bool quiet) {
    require_executable("tmux");
    Totals totals;
    auto names = configured_projects(paths, !quiet);
    std::erase_if(names, [](const std::string& name) { return !may_be_running(name); });
    if (const int ended_by = do_all(paths, names, [&](const std::string& name) { save_project(paths, name, quiet); }, totals)) ::raise(ended_by);
    if (!quiet && totals.done == 0 && totals.failed == 0) std::cout << "No running projects.\n";
    return totals.failed == 0 ? 0 : 1;
}
// Gives running projects what this version sets up when it opens one, such as new keys.
// Unlike opening them, this doesn't change which project was used last.
int refresh_projects(const Paths& paths) {
    if (!executable("tmux")) return 0;
    auto names = configured_projects(paths, false);
    std::erase_if(names, [](const std::string& name) { return !may_be_running(name); });
    Totals totals;
    const auto refresh = [&](const std::string& name) {
        const ProjectLock lock(paths, name);
        const auto project = read_project(paths, name);
        const auto plugin = require_plugin();
        const auto found = server_settings(name);
        if (!found.running || found.starting) return;  // Opening it does the same.
        prepare_config(paths, project);
        if (found.replaying) reset_output_options(name);
        configure_server(paths, project, plugin, found);
    };
    if (const int ended_by = do_all(paths, names, refresh, totals)) ::raise(ended_by);
    try_refresh_alerts(paths);
    if (totals.done) std::cout << "Refreshed " << totals.done << " running project" << (totals.done == 1 ? "" : "s") << ". Nothing was closed.\n";
    if (totals.failed) std::cerr << "To refresh those later, run mtxsave update again.\n";
    return totals.failed == 0 ? 0 : 1;
}
constexpr const char* releases = "https://github.com/riccardoori11/mtxsave/releases";
// The numbers of a version such as 0.14.1, or nothing if it isn't one.
std::vector<int> version_numbers(const std::string& text) {
    std::vector<int> numbers;
    std::istringstream input(text);
    for (std::string part; std::getline(input, part, '.');) {
        if (part.empty() || part.size() > 6 || part.find_first_not_of("0123456789") != std::string::npos) return {};
        numbers.push_back(std::stoi(part));
    }
    return numbers.size() == 3 ? numbers : std::vector<int>{};
}
// Replaces the files of this installation with those in `staged`. First puts all of them
// next to the old ones, which can fail, for example if the disk is full.
void install_files(const fs::path& staged, const fs::path& prefix) {
    std::vector<std::pair<fs::path, fs::path>> files;  // The new version, and where it goes.
    const auto forget = [&] {
        std::error_code ignored;
        for (const auto& file : files) fs::remove(file.first, ignored);
    };
    const TerminationSignalsHeld signals_held;
    try {
        const UserUmask restored;  // For new folders.
        for (const auto& entry : fs::recursive_directory_iterator(staged)) {
            if (entry.is_symlink() || !entry.is_regular_file()) continue;
            const auto target = prefix / entry.path().lexically_relative(staged);
            fs::create_directories(target.parent_path());
            files.emplace_back(target.parent_path() / ("." + target.filename().string() + ".mtxsave-update"), target);
            fs::copy_file(entry.path(), files.back().first, fs::copy_options::overwrite_existing);
        }
        // The program goes last, so that an old one never has to do with missing files.
        std::stable_partition(files.begin(), files.end(), [&](const auto& file) { return file.second != prefix / "bin/mtxsave"; });
        for (const auto& [from, to] : files) fs::rename(from, to);
    } catch (...) { forget(); throw; }
}
// Installs the newest release over this one, then refreshes running projects.
int update(const Paths& paths) {
    const fs::path self = own_executable();
    const auto prefix = self.parent_path().parent_path();
    const auto by_hand = std::string("To install it yourself, see ") + releases + "/latest";
    if (self.filename() != "mtxsave" || self.parent_path().filename() != "bin" || !fs::is_directory(prefix / "share/mtxsave/tmux-resurrect"))
        throw std::runtime_error("This copy was not installed from a release, so it can't update itself: " + self.string() + "\n" + by_hand);
    for (const auto& folder : {prefix / "bin", prefix / "share/mtxsave"})
        if (::access(folder.c_str(), W_OK) != 0)
            throw std::runtime_error("You can't change files in " + folder.string() + ". Update mtxsave the way it was installed.\n" + by_hand);
    for (const char* program : {"curl", "tar", "gzip", "sha256sum"}) require_executable(program);

    const FileLock lock(paths.state / "update.lock");
    const InterruptsNoted interrupts;
    const auto step = [&](const std::vector<std::string>& args, const std::string& problem) {
        auto result = run(args);
        if (interrupts.noted()) throw std::runtime_error("The update was cancelled. Nothing was changed.");
        if (result.exit_code != 0) throw std::runtime_error(problem + " Nothing was changed.\n" + trim(result.output));
        return trim(result.output);
    };
    const std::vector<std::string> curl{"curl", "-fsSL", "--fail-early", "--proto", "=https", "--connect-timeout", "15", "--speed-limit", "1", "--speed-time", "30"};
    const auto with = [&](std::vector<std::string> args) { args.insert(args.begin(), curl.begin(), curl.end()); return args; };
    // This address leads to the one of the newest release, which ends in its tag.
    const auto address = step(with({"-I", "-o", "/dev/null", "-w", "%{url_effective}", std::string(releases) + "/latest"}), "Cannot check for a new version.");
    const auto tag = address.substr(address.rfind('/') + 1);
    const auto newest = tag.starts_with("v") ? tag.substr(1) : "";
    if (version_numbers(newest).empty()) throw std::runtime_error("Cannot tell what the newest version is. Nothing was changed.\n" + by_hand);
    if (version_numbers(newest) <= version_numbers(version)) {
        std::cout << "mtxsave " << version << " is the newest version.\n" << std::flush;
        return refresh_projects(paths);  // It may have been installed without that.
    }

    std::cout << "Downloading mtxsave " << newest << "...\n" << std::flush;
    struct Folder {
        fs::path path;
        explicit Folder(fs::path where) : path(std::move(where)) { fs::remove_all(path); fs::create_directories(path / "files"); }
        ~Folder() { std::error_code ignored; fs::remove_all(path, ignored); }
        Folder(const Folder&) = delete;
        Folder& operator=(const Folder&) = delete;
    } const folder(paths.state / "update");
    struct utsname machine{};
    ::uname(&machine);
    const auto archive = std::string("mtxsave-linux-") + machine.machine + ".tar.gz";
    const auto from = std::string(releases) + "/download/" + tag + "/";
    step(with({"-o", (folder.path / archive).string(), from + archive, "-o", (folder.path / "SHA256SUMS").string(), from + "SHA256SUMS"}),
         "Cannot download mtxsave " + newest + " for " + machine.machine + ".");
    std::string expected;
    std::istringstream sums(read_file(folder.path / "SHA256SUMS"));
    for (std::string sum, file; sums >> sum >> file;) if (file == archive) expected = sum;
    if (const auto actual = step({"sha256sum", (folder.path / archive).string()}, "Cannot check the download.");
        expected.size() != 64 || !actual.starts_with(expected + " "))
        throw std::runtime_error("The download is damaged. Nothing was changed. Try again.");
    {
        const UserUmask restored;  // tar applies it to the files.
        step({"tar", "-xzf", (folder.path / archive).string(), "--no-same-owner", "-C", (folder.path / "files").string()}, "Cannot unpack the download.");
    }
    if (const auto answer = step({(folder.path / "files/bin/mtxsave").string(), "--version"}, "The new version doesn't run on this computer."); answer != "mtxsave " + newest)
        throw std::runtime_error("The download is not mtxsave " + newest + ". Nothing was changed.");
    try { install_files(folder.path / "files", prefix); }
    catch (const std::exception& error) { throw std::runtime_error("Cannot install the update: " + std::string(error.what()) + "\nRun mtxsave update again."); }
    std::cout << "Updated mtxsave from " << version << " to " << newest << ". What's new: " << releases << "/tag/" << tag << "\n" << std::flush;
    // Only the new version knows what it sets up.
    return run({self.string(), "update", "--refresh"}, OutputCapture::inherit).exit_code;
}
void list_projects(const Paths& paths) {
    if (!fs::is_directory(paths.config / "projects")) { std::cout << "No projects. Create one with mtxsave init NAME --root DIRECTORY\n"; return; }
    const auto names = configured_projects(paths, true);
    const bool has_tmux = executable("tmux").has_value();
    const auto states = has_tmux ? server_states(names) : std::vector<ServerState>(names.size());
    // The colors of the menu, but only for people: other programs read this too.
    const char* no_color = std::getenv("NO_COLOR");
    const bool colors = ::isatty(STDOUT_FILENO) && !(no_color && *no_color);
    const auto colored = [&](const char* color, const std::string& text) { return colors ? std::string("\033[") + color + "m" + text + "\033[0m" : text; };
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto& name = names[i];
        const auto& state = states[i];
        const bool snapshot = fs::is_regular_file(paths.snapshots(name) / "last");
        std::cout << name << "\t" << (state.running ? colored("32", "running") : state.stuck ? colored("31", "not responding") :
                                      snapshot ? colored("94", "saved") : colored("2", "configured"));
        if (!state.ringing.empty()) std::cout << "\t" << colored("33", describe(state.ringing));
        if (!has_tmux) std::cout << " (tmux unavailable)";
        std::cout << "\n";
    }
}
fs::path checked_root(fs::path root) {
    if (!fs::is_directory(root)) throw std::runtime_error("Project root does not exist: " + root.string());
    root = fs::canonical(root);
    if (root.string().find_first_of("\r\n") != std::string::npos)
        throw std::runtime_error("Project root cannot contain a newline.");
    if (trim(root.string()) != root.string())
        throw std::runtime_error("Project root cannot end in whitespace; project configuration values are trimmed.");
    return root;
}
void create_project(const Paths& paths, const std::string& name, fs::path root) {
    validate_name(name);
    root = checked_root(root);
    ProjectLock lock(paths, name);
    if (fs::exists(paths.project(name))) throw std::runtime_error("Project already exists: " + name + ". Existing configuration was left untouched.");
    write_atomic(paths.project(name), project_template(root));
}
// Puts backslashes before spaces and other special characters, the way Bash's
// Tab completion writes them. Bytes above ASCII belong to UTF-8 letters.
std::string backslash_escape(const std::string& text) {
    std::string result;
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 128 && !std::isalnum(byte) && std::string("/._-~+,:@%=").find(c) == std::string::npos) result += '\\';
        result += c;
    }
    return result;
}
// Asks for a line of input, starting from `initial`. Bash reads it, for line
// editing and Tab completion of paths. Without -r it removes the backslashes
// that completion adds. Returns nothing on Ctrl-C or Ctrl-D.
std::optional<std::string> ask(const Paths& paths, const std::string& prompt, const std::string& initial) {
    const auto file = paths.state / ("answer-" + std::to_string(::getpid()));
    fs::create_directories(paths.state);
    const auto result = run({"bash", "-c", "IFS= read -e -p \"$1\" -i \"$2\" answer && printf %s \"$answer\" > \"$3\"",
                             "bash", prompt, backslash_escape(initial), file.string()}, OutputCapture::inherit);
    std::optional<std::string> answer;
    if (result.exit_code == 0) answer = trim(read_file(file));
    std::error_code ignored;
    fs::remove(file, ignored);
    return answer;
}
// Turns text into a valid project or window name, or nothing if none of it can be used.
std::string name_from(const std::string& text) {
    std::string name;
    for (const char c : text) {
        const bool valid = is_valid_name("a" + std::string(1, c));
        if (valid && !(name.empty() && (c == '-' || c == '_'))) name += c;
        else if (!valid && !name.empty() && name.back() != '-') name += '-';
    }
    name = name.substr(0, 48);
    while (!name.empty() && name.back() == '-') name.pop_back();
    return name;
}
// The project for a branch of `parent`, created with its worktree if necessary.
std::string branch_workspace(const Paths& paths, std::string parent, const std::string& branch) {
    if (!executable("git")) throw std::runtime_error("Branch workspaces need git.");
    validate_name(parent);
    const auto start = read_project(paths, parent);  // New branches start from its commit.
    // A branch of a branch workspace belongs to the project that one is from.
    // Unless another project has that name by now.
    const auto repository = [&](const fs::path& directory) {
        const auto result = git(directory, {"rev-parse", "--git-common-dir"});
        std::error_code error;
        return result.exit_code == 0 ? fs::canonical(directory / result.output.substr(0, result.output.find('\n')), error) : fs::path{};
    };
    if (const auto record = read_branch_record(paths, parent); record && fs::is_regular_file(paths.project(record->parent)))
        if (const auto common = repository(start.root); !common.empty() && repository(read_project(paths, record->parent).root) == common) parent = record->parent;
    const auto ask_git = [&](std::vector<std::string> args, const std::string& context) {
        const auto result = git(start.root, std::move(args));
        check(result, context);
        auto text = result.output;
        while (!text.empty() && text.back() == '\n') text.pop_back();
        return text;
    };
    if (branch.empty() || branch.front() == '-' || git(start.root, {"check-ref-format", "--branch", branch}).exit_code != 0)
        throw std::runtime_error("Not a valid branch name: " + branch);
    const fs::path top = ask_git({"rev-parse", "--show-toplevel"}, start.root.string() + " is not in a git repository");
    const auto prefix = ask_git({"rev-parse", "--show-prefix"}, "Cannot find the project's place in its repository");
    const auto name = name_from(parent + "-" + branch);

    if (fs::is_regular_file(paths.project(name))) {
        const auto record = read_branch_record(paths, name);
        if (!record || record->branch != branch)
            throw std::runtime_error("The name for this workspace is taken: " + name + (record ? " is for the branch " + record->branch : " is another project") + ".");
        if (fs::is_directory(record->worktree)) return name;
    }
    // Use the worktree the branch is checked out in, if there is one.
    fs::path worktree, main_worktree;
    bool registered = false;
    std::istringstream list(ask_git({"worktree", "list", "--porcelain"}, "Cannot list git worktrees"));
    fs::path listed;
    for (std::string line; std::getline(list, line);) {
        if (line.starts_with("worktree ")) {
            listed = line.substr(9);
            if (main_worktree.empty()) main_worktree = listed;
        } else if (line == "branch refs/heads/" + branch) { worktree = listed; registered = true; }
    }
    if (registered && worktree == main_worktree)
        throw std::runtime_error("The branch " + branch + " is already checked out in " + worktree.string() + ".");
    if (registered)  // It may have a workspace under another name, after renaming one.
        for (const auto& other : configured_projects(paths, false))
            if (const auto record = read_branch_record(paths, other); record && record->branch == branch && record->worktree == worktree.string() && fs::is_directory(worktree))
                return other;
    if (!registered) worktree = main_worktree.parent_path() / name_from(main_worktree.filename().string() + "-" + branch);
    if (!fs::is_directory(worktree) || !registered) {
        std::vector<std::string> args{"worktree", "add"};
        if (registered) args.push_back("--force");  // Its folder was removed without telling git.
        const bool exists = git(start.root, {"show-ref", "--verify", "--quiet", "refs/heads/" + branch}).exit_code == 0 ||
                            !trim(git(start.root, {"for-each-ref", "refs/remotes/*/" + branch}).output).empty();
        if (exists) args.insert(args.end(), {worktree.string(), branch});  // Git finds a remote one by itself.
        else args.insert(args.end(), {"-b", branch, worktree.string()});
        check(git(start.root, args, OutputCapture::inherit), "Cannot create the worktree " + worktree.string());
    }
    const auto root = (worktree / prefix).lexically_normal();
    if (!fs::is_directory(root)) throw std::runtime_error("The branch " + branch + " doesn't have the folder " + prefix + ". Its worktree is in " + worktree.string());

    ProjectLock lock(paths, name);
    write_atomic(branch_file(paths, name), parent + "\n" + branch + "\n" + worktree.string() + "\n");
    if (fs::is_regular_file(paths.project(name))) return name;
    // The same configuration as the project, in the other folder.
    std::istringstream input(read_file(paths.project(parent)));
    std::ostringstream configuration;
    bool replaced = false;
    for (std::string line; std::getline(input, line);) {
        const auto equal = line.find('=');
        if (!replaced && equal != std::string::npos && trim(line.substr(0, equal)) == "root") {
            auto text = root.string();
            if (text.size() > 1 && text.back() == '/') text.pop_back();
            line = "root = " + text;
            replaced = true;
        }
        configuration << line << '\n';
    }
    write_atomic(paths.project(name), configuration.str());
    std::cout << "Created " << name << " for the branch " << branch << " in " << worktree.string() << "\n";
    return name;
}
// Creates a project from the ordinary tmux session this runs in: a snapshot in
// the plugin's format, with the text on screen, and a configuration with the
// same windows. The session itself is only read.
void adopt_session(const Paths& paths, std::string name) {
    require_executable("tmux");
    const char* inside = std::getenv("TMUX");
    if (!inside || !*inside) throw std::runtime_error("Run this inside the tmux session you want to turn into a project.");
    if (const auto current = enclosing_project()) throw std::runtime_error("This session already belongs to the project '" + *current + "'.");
    (void)require_plugin();
    const TmuxServer server = [](std::vector<std::string> args) {
        args.insert(args.begin(), "tmux");
        return run(args, OutputCapture::complete);  // TMUX leads to the right server.
    };
    // tmux prints this line after each answer, which can contain anything else.
    std::random_device random;
    const auto separator = "mtxsave-" + std::to_string(random()) + "-" + std::to_string(random());
    // Leaves what comes after the last answer, which is the error if there was one.
    const auto take_answers = [&](std::string& output) {
        std::vector<std::string> answers;
        std::size_t start = 0;
        for (std::size_t at = 0; (at = output.find(separator + "\n", at)) != std::string::npos;) {
            if (at > 0 && output[at - 1] != '\n') { ++at; continue; }  // A list of processes in a pane can show it too.
            answers.push_back(output.substr(start, at - start));
            start = at += separator.size() + 1;
        }
        output.erase(0, start);
        return answers;
    };
    const auto ask_tmux = [&](const std::vector<std::string>& commands) {
        auto result = tmux_together(server, commands);
        auto answers = take_answers(result.output);
        check(result, "Cannot read this tmux session");
        for (auto& answer : answers) while (answer.ends_with('\n')) answer.pop_back();
        return answers;
    };
    // TMUX ends in the number of the session. Without it tmux would guess, and
    // take the one used last. A pane may have moved to another session since.
    const std::string context = inside;
    auto session = "$" + context.substr(context.rfind(',') + 1);
    if (const char* own_pane = std::getenv("TMUX_PANE"); own_pane && *own_pane) {
        const auto panes = "\n" + server({"list-panes", "-s", "-t", session, "-F", "#{pane_id}"}).output;
        if (panes.find("\n" + std::string(own_pane) + "\n") == std::string::npos)
            session = ask_tmux({"display-message", "-p", "-t", own_pane, "#{session_id}\n" + separator}).at(0);
    }
    // Everything in one command, so all of it describes the same moment. An empty answer ends the windows.
    const auto answers = ask_tmux({
        "display-message", "-p", "-t", session + ":", "#{session_name}\n" + separator + "\n#{session_path}\n" + separator, ";",
        "show-options", "-gwv", "automatic-rename", ";", "display-message", "-p", separator, ";",
        "list-windows", "-t", session, "-F", "#{window_index}\n#{window_id}\n#{window_active}\n:#{window_flags}\n#{window_layout}\n:#{window_name}\n" + separator, ";",
        "display-message", "-p", separator, ";",
        "list-panes", "-s", "-t", session, "-F", "#{window_index}\n#{pane_id}\n#{pane_active}\n#{alternate_on}\n#{history_size}\n#{pane_pid}\n"
            ":#{pane_current_command}\n:#{pane_title}\n:" + std::string("#{pane_current_path}\n") + separator});
    if (answers.size() < 6) throw std::runtime_error("Cannot read this tmux session.");
    const auto& session_name = answers[0];
    fs::path root = answers[1];
    std::error_code error;
    if (!fs::is_directory(root, error)) root = fs::current_path();
    root = checked_root(root);
    if (name.empty()) {
        // tmux numbers sessions that weren't given a name. The folder says more.
        const bool numbered = std::all_of(session_name.begin(), session_name.end(), [](unsigned char c) { return std::isdigit(c); });
        name = name_from(numbered ? root.filename().string() : session_name);
        if (name.empty()) throw std::runtime_error("Choose a name: mtxsave adopt NAME");
    }
    validate_name(name);
    if (fs::exists(paths.project(name)))
        throw std::runtime_error("Project already exists: " + name + ". Choose another name: mtxsave adopt NAME");

    struct Pane { std::string id, title, directory, command, full_command; bool active, full_screen; int history; };
    struct SourceWindow { std::string index, name, flags, layout, automatic_rename; bool active; std::vector<Pane> panes; };
    std::vector<SourceWindow> windows;
    // One field per line: any of them may contain spaces or tabs.
    const auto lines_of = [](const std::string& answer) {
        std::vector<std::string> lines;
        std::istringstream input(answer);
        for (std::string line; std::getline(input, line);) {
            std::replace(line.begin(), line.end(), '\t', ' ');
            lines.push_back(line);
        }
        return lines;
    };
    const bool names_kept = answers[2] == "off";
    std::vector<std::string> own_settings;
    std::size_t next = 3;
    for (; next < answers.size() && !answers[next].empty(); ++next) {
        const auto fields = lines_of(answers[next]);
        if (fields.size() != 6) throw std::runtime_error("Cannot read a window of this tmux session.");
        windows.push_back({fields[0], fields[5].substr(1), fields[3], fields[4], "", fields[2] == "1", {}});
        if (!own_settings.empty()) own_settings.push_back(";");
        own_settings.insert(own_settings.end(), {"show-options", "-wv", "-t", fields[1], "automatic-rename", ";", "display-message", "-p", separator});
    }
    const auto renames = ask_tmux(own_settings);
    if (renames.size() != windows.size()) throw std::runtime_error("Cannot read a window of this tmux session.");
    for (std::size_t i = 0; i < windows.size(); ++i) windows[i].automatic_rename = renames[i].empty() && names_kept ? "off" : renames[i];
    // Panes come in the order of the windows. These are told apart by number, as the same one can be in a session twice.
    std::size_t pane_count = 0;
    auto owner = windows.begin();
    while (++next < answers.size()) {
        const auto values = lines_of(answers[next]);
        if (values.size() < 9) throw std::runtime_error("Cannot read a pane of this tmux session.");
        while (owner != windows.end() && owner->index != values[0]) ++owner;
        if (owner == windows.end()) throw std::runtime_error("Cannot read a window of this tmux session.");
        Pane pane{values[1], values[7].substr(1), values[8].substr(1), values[6].substr(1), foreground_command(values[5]),
                  values[2] == "1", values[3] == "1", std::atoi(values[4].c_str())};
        pane.directory = existing_directory(pane.directory);
        if (values.size() > 9 || !fs::is_directory(pane.directory, error)) pane.directory = root.string();  // Has a newline or tab in it.
        owner->panes.push_back(std::move(pane));
        ++pane_count;
    }

    const auto already_running = "A tmux server for '" + name + "' is running. Stop it with: mtxsave stop " + name;
    // Check before locking, which creates the state folder.
    if (running(name)) throw std::runtime_error(already_running);
    const TerminationSignalsHeld signals_held;  // Ctrl-C waits, instead of leaving half a project.
    ProjectLock lock(paths, name);
    if (fs::exists(paths.project(name))) throw std::runtime_error("Project already exists: " + name);
    if (running(name)) throw std::runtime_error(already_running);
    for (const auto& entry : fs::directory_iterator(paths.project_state(name)))
        if (entry.path().filename() != "lock")
            throw std::runtime_error("Saved state from a deleted project named '" + name + "' still exists. Remove it with: mtxsave delete " + name);
    try {
        Project project;
        project.name = name;
        prepare_config(paths, project);
        // Panes are found by number, and the first number depends on the settings projects use.
        tmux_check(name, {"-f", (paths.project_state(name) / "tmux.conf").string(), "new-session", "-d", "-s", "0"}, "Cannot start a tmux server for the project");
        // Not together with the above, which can run hooks that change this.
        const auto asked = tmux(name, {"show-options", "-gwv", "pane-base-index", ";", "kill-server"}, OutputCapture::complete);
        check(asked, "Cannot stop the temporary tmux server");
        const auto first_pane = std::atoi(asked.output.c_str());

        std::ostringstream snapshot, window_lines, configuration;
        std::set<std::string> used;
        const auto output = output_directory(paths, name);
        fs::create_directories(output);
        std::vector<std::string> captures, texts;
        bool complete = true;
        int lines = 0;
        const auto read_texts = [&] {
            auto captured = tmux_together(server, captures);
            for (auto& text : take_answers(captured.output)) texts.push_back(std::move(text));
            complete = captured.exit_code == 0;
            captures.clear();
            lines = 0;
        };
        for (const auto& window : windows)
            for (const auto& pane : window.panes) {
                if (!complete) break;
                // The session can't be used while tmux prints a lot of text, so let it do something else in between.
                if (lines >= 20000) read_texts();
                if (!captures.empty()) captures.push_back(";");
                const auto capture = capture_commands(pane.id, pane.full_screen, pane.history > 0);
                captures.insert(captures.end(), capture.begin(), capture.end());
                captures.insert(captures.end(), {";", "display-message", "-p", separator});
                lines += std::min(pane.history, 5000);
            }
        if (complete) read_texts();
        // This fails if a pane has just closed. One by one, the error tells which.
        complete = complete && texts.size() == pane_count;
        auto text_of = texts.begin();
        for (const auto& window : windows) {
            window_lines << "window\t" << name << '\t' << window.index << "\t:" << window.name << '\t' << window.active << '\t' << window.flags
                         << '\t' << window.layout << '\t' << (window.automatic_rename.empty() ? ":" : window.automatic_rename) << '\n';
            // Window names in configurations are more restricted, and unique.
            auto label = name_from(window.name);
            if (label.empty()) label = "window";
            label = label.substr(0, 40);
            const auto base = label;
            for (int n = 2; !used.insert(label).second; ++n) label = base + "-" + std::to_string(n);
            configuration << (used.size() > 1 ? "\n" : "") << "[window " << label << "]\n";
            if (window.panes.size() > 1) {
                const bool beside = window.layout.find('{') != std::string::npos, below = window.layout.find('[') != std::string::npos;
                configuration << "layout = " << (beside && below ? "tiled" : beside ? "even-horizontal" : "even-vertical") << '\n';
            }
            int number = first_pane;
            for (const auto& pane : window.panes) {
                const auto position = window.index + "." + std::to_string(number);
                snapshot << "pane\t" << name << '\t' << window.index << '\t' << window.active << '\t' << window.flags << '\t' << number << '\t'
                         << (pane.title.empty() ? name : pane.title) << "\t:" << pane.directory << '\t' << pane.active << '\t' << pane.command
                         << "\t:" << pane.full_command << '\n';
                // Panes start in the project's root.
                auto command = pane.full_command;
                // --fresh starts a new conversation.
                if (const auto resume = command.find(" --resume "); command.starts_with("claude") && resume != std::string::npos) command.resize(resume);
                if (command == "codex resume" || command.starts_with("codex resume ")) {
                    if (!conversation_of(command).empty()) command.resize(command.rfind(' '));
                    command.erase(5, 7);
                }
                if (pane.directory != root.string()) {
                    const auto relative = pane.directory.starts_with(root.string() + "/") ? pane.directory.substr(root.string().size() + 1) : pane.directory;
                    command = "cd " + quote_if_needed(relative.starts_with("-") ? "./" + relative : relative) + (command.empty() ? "" : " && " + command);
                }
                configuration << "pane =" << (command.empty() ? "" : " " + command) << '\n';
                if (const auto text = complete ? saved_text(*text_of++) : captured_text(server, pane.id, pane.full_screen, pane.history > 0); !text.empty())
                    write_output(output, name + ":" + position, text);
                ++number;
            }
        }
        snapshot << window_lines.str() << "state\t\t\n";
        const auto file = paths.snapshots(name) / "tmux_resurrect_adopted.txt";
        write_atomic(file, snapshot.str());
        point_last_at(paths.snapshots(name) / "last", file.filename());
        write_output(output, output_snapshot, file.filename().string() + "\n");
        (void)saved_panes(paths.snapshots(name) / "last", true);
        write_atomic(paths.project(name), project_template(root, configuration.str()));
        (void)read_project(paths, name);
    } catch (...) {
        // Nothing was there before, so leave nothing behind.
        (void)tmux(name, {"kill-server"});
        std::error_code ignored;
        fs::remove(paths.project(name), ignored);
        fs::remove_all(paths.project_state(name), ignored);
        throw;
    }
    std::cout << "Created the project " << name << " from this session: " << windows.size() << (windows.size() == 1 ? " window, " : " windows, ")
              << pane_count << (pane_count == 1 ? " pane" : " panes") << ".\n\n"
              << "This session is still running, and stays as it is. To move over, close your\n"
              << "editors here, detach, and run: mtxsave open " << name << "\n\n"
              << "Editors come back by themselves. To have other programs started, check the\n"
              << "commands in " << paths.project(name).string() << "\nand use: mtxsave open " << name << " --fresh\n";
}
// Creates a project by asking for its directory and name, then opens it.
void new_project(const Paths& paths, const std::string& client, const std::string& suggested_name = "") {
    require_executable("bash");
    if (!::isatty(STDIN_FILENO) || !::isatty(STDOUT_FILENO))
        throw std::runtime_error("This asks questions, so it needs a terminal. Use mtxsave init NAME --root DIRECTORY instead.");
    const auto current = enclosing_project();
    if (const char* value = std::getenv("TMUX"); value && *value && !current)
        throw std::runtime_error("This tmux server doesn't belong to mtxsave. Run this from a regular terminal, or from inside a project.");
    // Ctrl-C cancels the question. Children don't inherit a handler, so it still stops them.
    std::signal(SIGINT, [](int) {});
    const auto cancelled = [] { std::cout << "\nNothing was created.\n"; };

    std::cout << "Create a project (Tab completes paths, Ctrl-C cancels)\n\n";
    fs::path root;
    std::string typed = fs::current_path().string();
    if (typed.back() != '/') typed += '/';
    for (;;) {
        std::cout.flush();
        const auto answer = ask(paths, "Directory: ", typed);
        if (!answer) return cancelled();
        if (answer->empty()) continue;
        typed = *answer;
        root = typed;
        if (typed == "~" || typed.starts_with("~/"))
            root = fs::path(std::getenv("HOME")) / (typed.size() > 2 ? typed.substr(2) : "");
        root = fs::absolute(root).lexically_normal();
        std::error_code error;
        if (fs::is_directory(root, error)) break;
        if (fs::exists(root, error)) { std::cout << "That is not a directory.\n"; continue; }
        const auto create = ask(paths, "It doesn't exist. Create it? [y/n] ", "");
        if (!create) return cancelled();
        if (*create != "y" && *create != "Y" && *create != "yes") continue;
        {
            const UserUmask restored;
            fs::create_directories(root, error);
        }
        if (!error) break;
        std::cout << "Cannot create it: " << error.message() << "\n";
    }
    root = fs::canonical(root);
    // Suggest the folder's name, without characters that names can't have.
    auto name = name_from(root.filename().string());
    if (is_valid_name(suggested_name)) name = suggested_name;
    for (;;) {
        std::cout.flush();
        const auto answer = ask(paths, "Name: ", name);
        if (!answer) return cancelled();
        if (answer->empty()) continue;
        name = *answer;
        try { create_project(paths, name, root); break; }
        catch (const std::exception& error) { std::cout << error.what() << "\n"; }
    }
    std::signal(SIGINT, SIG_DFL);
    if (current) switch_project(paths, *current, name, false, client);
    else open_project(paths, name, false, false);
}
std::string time_ago(std::chrono::system_clock::time_point time) {
    const auto minutes = std::chrono::duration_cast<std::chrono::minutes>(std::chrono::system_clock::now() - time).count();
    if (minutes < 1) return "just now";
    if (minutes < 60) return std::to_string(minutes) + "m ago";
    if (minutes < 24 * 60) return std::to_string(minutes / 60) + "h ago";
    return std::to_string(minutes / (24 * 60)) + "d ago";
}
std::string time_ago(const fs::path& file) {
    std::error_code error;
    const auto saved = fs::last_write_time(file, error);
    return error ? "" : time_ago(std::chrono::time_point_cast<std::chrono::system_clock::duration>(fs::file_time_type::clock::to_sys(saved)));
}
// Whether something answers on a project's tmux socket. Unlike running(), this
// doesn't start a process, so that it can be asked often.
bool has_server(const std::string& name) {
    const char* folder = std::getenv("TMUX_TMPDIR");
    const auto path = std::string(folder && *folder ? folder : "/tmp") + "/tmux-" + std::to_string(::getuid()) + "/mtxsave-" + name;
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof address.sun_path) return false;
    path.copy(address.sun_path, path.size());
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return false;
    const bool answers = ::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof address) == 0;
    ::close(fd);
    return answers;
}
bool not_running(PickerItem::Kind kind) { return kind == PickerItem::Kind::saved || kind == PickerItem::Kind::stopped; }
PickerItem picker_item(const Paths& paths, const std::string& name, const ServerState& state, const std::vector<AgentStatus>& agents) {
    if (state.running) {
        using State = AgentStatus::State;
        const auto count = [&](State wanted) { return std::count_if(agents.begin(), agents.end(), [&](const AgentStatus& agent) { return agent.state == wanted; }); };
        const auto several = [](std::ptrdiff_t number) { return number > 1 ? std::to_string(number) + " " : ""; };
        if (const auto waiting = count(State::waiting)) return {name, several(waiting) + "waiting for you", PickerItem::Kind::waiting};
        if (!state.ringing.empty()) return {name, describe(state.ringing), PickerItem::Kind::alert};
        if (const auto working = count(State::working)) return {name, several(working) + "working", PickerItem::Kind::working};
        std::int64_t since = 0;
        for (const auto& agent : agents) since = std::max(since, agent.since);
        const std::chrono::system_clock::time_point done{std::chrono::milliseconds(since)};
        if (std::chrono::system_clock::now() - done < std::chrono::hours(24)) return {name, "done " + time_ago(done), PickerItem::Kind::done};
        return {name, "running", PickerItem::Kind::running};
    }
    const auto last = paths.snapshots(name) / "last";
    if (fs::is_regular_file(last)) return {name, "saved " + time_ago(last), PickerItem::Kind::saved};
    return {name, "configured", PickerItem::Kind::stopped};
}
// One that is stuck would hold up the menu each time, so this asks it less often.
std::vector<PickerItem> picker_items(const Paths& paths, const std::vector<std::string>& names) {
    static std::map<std::string, std::chrono::steady_clock::time_point> ask_again;
    const auto now = std::chrono::steady_clock::now();
    std::vector<PickerItem> items;
    std::vector<std::size_t> positions;
    std::vector<std::string> asked;
    for (const auto& name : names) {
        items.push_back({name, "not responding", PickerItem::Kind::stuck});
        if (const auto found = ask_again.find(name); found != ask_again.end() && now < found->second) continue;
        positions.push_back(items.size() - 1);
        asked.push_back(name);
    }
    const auto states = server_states(asked, std::chrono::milliseconds(700));
    std::vector<std::string> answering;
    for (std::size_t i = 0; i < asked.size(); ++i) if (states[i].running && !states[i].stuck) answering.push_back(asked[i]);
    auto agents = agents_in(answering);
    for (std::size_t i = 0; i < asked.size(); ++i) {
        if (states[i].stuck) ask_again[asked[i]] = now + std::chrono::seconds(10);
        else items[positions[i]] = picker_item(paths, asked[i], states[i], agents[asked[i]]);
    }
    return items;
}
// The window that opening the project would show: one that rang, or the active one.
PickerPreview running_preview(const std::string& name) {
    const auto result = tmux(name, {"list-windows", "-F", "#{window_active} #{window_bell_flag} #{alternate_on} #{window_id} #{window_name}", ";",
                                    "display-message", "-p", "=", ";", "capture-pane", "-e", "-p"}, OutputCapture::complete, std::chrono::milliseconds(700));
    if (result.timed_out) return {"", "Its tmux server isn't responding.", true};
    if (result.exit_code != 0) return {"", "It has stopped.", true};
    struct Entry { bool active, rang, full_screen; std::string id, name; };
    std::vector<Entry> windows;
    std::istringstream lines(result.output);
    for (std::string line; std::getline(lines, line) && line != "=";) {
        std::istringstream fields(line);
        Entry window{};
        if (!(fields >> window.active >> window.rang >> window.full_screen >> window.id)) continue;
        std::getline(fields >> std::ws, window.name);
        windows.push_back(std::move(window));
    }
    const auto rank = [](const Entry& window) { return (window.rang ? 2 : 0) + (window.active ? 1 : 0); };
    const auto shown = std::max_element(windows.begin(), windows.end(), [&](const Entry& a, const Entry& b) { return rank(a) < rank(b); });
    if (shown == windows.end()) return {};
    PickerPreview preview;
    for (const auto& window : windows)
        preview.title += (window.id == shown->id ? "\033[1;4m" : "\033[2m") + std::string(window.rang ? "\033[33m" : "") + window.name + "\033[0m  ";
    // The active window came with the list. One that rang takes another command.
    preview.text = shown->active ? result.output.substr(static_cast<std::size_t>(std::max<std::streamoff>(lines.tellg(), 0)))
                                 : tmux(name, {"capture-pane", "-e", "-p", "-t", shown->id}, OutputCapture::complete).output;
    preview.from_top = shown->full_screen;
    return preview;
}
// What opening a stopped project would bring back.
PickerPreview stopped_preview(const Paths& paths, const std::string& name) {
    const auto last = paths.snapshots(name) / "last";
    const bool saved = fs::is_regular_file(last);
    PickerPreview preview{saved ? "Saved " + time_ago(last) : "Not started yet", "", true};
    try {
        const auto project = read_project(paths, name);
        std::vector<std::pair<std::string, std::string>> windows;  // Name and programs.
        if (saved) {
            for (const auto& window : saved_windows(last)) {
                std::string programs;
                for (const auto& pane : window.panes)
                    programs += (programs.empty() ? "" : ", ") + (pane.command.empty() ? pane.program : pane.command);
                windows.emplace_back(window.name, programs);
            }
        } else {
            for (const auto& window : project.windows) {
                std::string programs;
                for (const auto& pane : window.panes) programs += (programs.empty() ? "" : ", ") + (pane.empty() ? "shell" : pane);
                windows.emplace_back(window.name, programs);
            }
        }
        auto root = project.root.string();
        if (const std::string home = std::getenv("HOME"); root == home || root.starts_with(home + "/")) root.replace(0, home.size(), "~");
        preview.text = root + "\n\n";
        int width = 0;
        for (const auto& window : windows) width = std::max(width, display_width(window.first));
        for (const auto& [window, programs] : windows)
            preview.text += "\033[1m" + window + "\033[0m" + std::string(static_cast<std::size_t>(width - display_width(window) + 2), ' ') + programs + "\n";
    } catch (const std::exception& error) {
        std::string message = error.what();
        const auto folder = (paths.config / "projects").string() + "/";  // Leaves room for the reason.
        if (const auto at = message.find(folder); at != std::string::npos) message.erase(at, folder.size());
        preview.text = "\033[31m" + message;
    }
    return preview;
}
// The project menu itself, which runs in a popup on `client`.
void run_picker(const Paths& paths, const std::string& client) {
    const auto current = enclosing_project();
    if (!current) throw std::runtime_error("The project menu works inside a project. Open one with: mtxsave open NAME");
    const PickerSource source{
        [&](std::vector<PickerItem>& items) {
            // Keeps the order, so a project doesn't move just as its key is pressed.
            std::vector<std::size_t> changing;
            std::vector<std::string> names;
            for (std::size_t i = 0; i < items.size(); ++i) {
                if (not_running(items[i].kind) && !has_server(items[i].name)) continue;
                changing.push_back(i);
                names.push_back(items[i].name);
            }
            const auto changed = picker_items(paths, names);
            for (std::size_t i = 0; i < names.size(); ++i) items[changing[i]] = changed[i];
        },
        [&](const PickerItem& item, std::size_t) {
            if (item.kind == PickerItem::Kind::stuck) return PickerPreview{"", "Its tmux server isn't responding.\nIt may be suspended, or very busy.", true};
            return not_running(item.kind) ? stopped_preview(paths, item.name) : running_preview(item.name);
        }};
    const auto load = [&] {
        std::vector<PickerItem> items;
        auto names = configured_projects(paths, false);
        std::erase(names, *current);
        items = picker_items(paths, names);
        std::stable_sort(items.begin(), items.end(), [](const PickerItem& a, const PickerItem& b) {
            // First those that need you, then the other running ones.
            const auto rank = [](const PickerItem& item) {
                using Kind = PickerItem::Kind;
                return item.kind == Kind::waiting ? Kind::alert : item.kind == Kind::working || item.kind == Kind::done ? Kind::running : item.kind == Kind::saved ? Kind::stopped : item.kind;
            };
            return rank(a) < rank(b);
        });
        return items;
    };
    for (;;) {
        const auto choice = pick(PickerMode::projects, load, source);
        if (choice.action == PickerChoice::Action::close) return;
        if (choice.action == PickerChoice::Action::create) { new_project(paths, client, choice.name); return; }
        try { switch_project(paths, *current, choice.name, false, client); return; }
        catch (const std::exception& error) {
            std::cerr << "mtxsave: " << error.what() << "\nPress Enter to go back to the menu." << std::flush;
            if (!wait_for_enter()) return;
        }
    }
}
// Shows the project menu in the client it was asked for: a popup with search and
// previews, or a plain tmux menu where that isn't possible.
void show_menu(const Paths& paths, std::string client, PickerMode mode = PickerMode::projects) {
    const auto current = enclosing_project();
    if (!current) throw std::runtime_error("The project menu works inside a project. Open one with: mtxsave open NAME");
    // TMUX and TMUX_PANE are kept, so tmux finds the client this was run from.
    const auto query = [](const std::vector<std::string>& args) {
        const auto result = run(args, OutputCapture::complete);
        check(result, "Cannot find the terminal to show the menu in");
        return trim(result.output);
    };
    if (client.empty()) client = query({"tmux", "display-message", "-p", "#{client_name}"});
    // Not display-message -c CLIENT: tmux 3.2 rejects its argument.
    int width = 0, height = 0;
    std::string pane;
    std::istringstream clients(query({"tmux", "list-clients", "-F", "#{client_width} #{client_height} #{pane_id} #{client_name}"}));
    for (std::string line; std::getline(clients, line);) {
        std::istringstream fields(line);
        int client_width = 0, client_height = 0;
        std::string client_pane, client_name;
        if (fields >> client_width >> client_height >> client_pane && std::getline(fields >> std::ws, client_name) && client_name == client) {
            width = client_width;
            height = client_height;
            pane = client_pane;
        }
    }
    if (height == 0) throw std::runtime_error("No terminal is attached to show the menu in.");

    // Catches what no hook reports, such as a ringing project that has exited.
    if (mode == PickerMode::projects) try_refresh_alerts(paths, std::chrono::milliseconds(300));
    // Popups came with tmux 3.2, and their titles with 3.3.
    const auto commands = query({"tmux", "list-commands"});
    const auto popup = commands.find("display-popup");
    if (popup != std::string::npos && width >= 40 && height >= 12) {
        std::vector<std::string> args{"tmux", "display-popup", "-EE", "-c", client, "-t", pane, "-d", "#{pane_current_path}",
                                      "-w", std::to_string(std::min(width * 9 / 10, 160)), "-h", std::to_string(std::min(height * 85 / 100, 45))};
        if (commands.substr(popup, commands.find('\n', popup) - popup).find("-T title") != std::string::npos)
            args.insert(args.end(), {"-T", " " + *current + " "});
        args.push_back("exec " + own_command() + (mode == PickerMode::recovery ? " recover" : " menu --popup " + shell_quote(client)));
        // This waits for the popup, and also fails when what ran in it did. Only a message means it wasn't shown.
        const auto result = run(args);
        if (result.exit_code != 0 && !trim(result.output).empty()) check(result, "Cannot show the project menu");
        return;
    }
    if (mode == PickerMode::recovery)
        throw std::runtime_error("The recovery popup needs tmux 3.2 and a terminal at least 40x12. Run mtxsave recover in a pane.");
    struct Entry { std::string name, state; int order; };
    std::vector<Entry> entries;
    std::size_t name_width = 0;
    auto others = configured_projects(paths, false);
    std::erase(others, *current);
    const auto states = server_states(others);
    for (std::size_t i = 0; i < others.size(); ++i) {
        const auto& name = others[i];
        const auto& state = states[i];
        if (!state.running)
            entries.push_back({name, state.stuck ? "#[fg=red]not responding" : fs::is_regular_file(paths.snapshots(name) / "last") ? "#[fg=brightblue]saved" : "configured", 2});
        else if (!state.ringing.empty()) {
            auto text = "● " + describe(state.ringing);
            std::replace(text.begin(), text.end(), '#', ' ');  // Special in menu text.
            entries.push_back({name, text, 0});
        } else entries.push_back({name, "#[fg=green]running", 1});
        name_width = std::max(name_width, name.size());
    }
    // Creating a project needs a popup, which tmux has had since 3.2.
    const bool can_create = popup != std::string::npos;
    if (entries.empty() && !can_create) throw std::runtime_error("There are no other projects. Create one with: mtxsave init NAME --root DIRECTORY");
    std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.order < b.order; });

    // tmux doesn't scroll menus, and shows nothing at all when one doesn't fit.
    // The status line, the borders, and the separator and item for creating a project take up space.
    const auto lines = static_cast<std::size_t>(std::max(height - 3 - (can_create ? 2 : 0), 1));
    std::size_t hidden = 0;
    if (entries.size() > lines) {
        hidden = entries.size() - (lines - 1);
        entries.resize(lines - 1);
    }
    std::vector<std::string> args{"tmux", "display-menu", "-c", client, "-T", " " + *current + " ", "-x", "C", "-y", "C"};
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& [name, state, order] = entries[i];
        // Name the terminal, as several can be attached to this project.
        const auto command = "detach-client -t " + tmux_quote(client) + " -E " + tmux_quote(switch_command(*current, name, false));
        args.insert(args.end(), {name + std::string(name_width - name.size() + 2, ' ') + state,
                                 i < 9 ? std::to_string(i + 1) : "", format_escape(command)});
    }
    // A leading - makes the line unselectable.
    if (hidden) args.insert(args.end(), {"-" + std::to_string(hidden) + " more: mtxsave open NAME", "", ""});
    if (can_create) {
        if (!entries.empty() || hidden) args.push_back("");  // A separator.
        // -EE keeps the popup open if creating fails, so the error can be read.
        const auto command = "display-popup -EE -w " + std::to_string(std::clamp(width - 2, 1, 76)) +
            " -h " + std::to_string(std::clamp(height - 2, 1, 12)) + " -d \"#{pane_current_path}\" " +
            tmux_quote("exec " + format_escape(own_command()) + " new --client " + shell_quote(client));
        args.insert(args.end(), {"Create project", "c", format_escape(command)});
    }
    check(run(args), "Cannot show the project menu (it needs tmux 3.0 or newer)");
}
void help() {
    std::cout <<
        "mtxsave " << version << " — per-project tmux workspaces that survive reboots\n\n"
        "  mtxsave                               Open the most recent project\n"
        "  mtxsave new                           Create a project step by step, then open it\n"
        "  mtxsave init NAME [--root DIRECTORY]  Create a project configuration\n"
        "  mtxsave adopt [NAME]                  Create a project from the tmux session you're in\n"
        "  mtxsave branch BRANCH [PROJECT]       Open a git branch in a workspace of its own\n"
        "  mtxsave open [NAME] [--no-attach] [--fresh]\n"
        "                                        Reconnect, restore, or create, then attach.\n"
        "                                        Inside a project, switch to another one\n"
        "  mtxsave menu                          Search, preview and switch projects (prefix C-p)\n"
        "  mtxsave save [NAME] [--quiet]         Save a running project\n"
        "  mtxsave save --all [--quiet]          Save every running project\n"
        "  mtxsave open -                        Go back to the previous project (prefix L)\n"
        "  mtxsave history [NAME] [--all]        List the earlier saves of a project\n"
        "  mtxsave recover [WINDOW] [--at NUMBER] [--project NAME]\n"
        "                                        Recover one window, or pick one (prefix U)\n"
        "  mtxsave open [NAME] --at NUMBER       Go back to one of them\n"
        "  mtxsave stop [NAME | --all]           Save a project, then stop it\n"
        "  mtxsave kill [NAME]                   Stop a project server without saving\n"
        "  mtxsave rename OLD NEW                Rename a stopped project\n"
        "  mtxsave delete NAME [--worktree]      Delete a stopped project and its snapshots,\n"
        "                                        and the worktree of a branch workspace\n"
        "  mtxsave list                          List projects and their state\n"
        "  mtxsave config NAME                   Print the editable configuration path\n"
        "  mtxsave update                        Install the newest version, also for running projects\n"
        "  mtxsave --help                        Show this help\n"
        "  mtxsave --version                     Show the version\n\n"
        "Each project uses its own tmux server. Detaching automatically saves it.\n"
        "--fresh uses the project configuration when no project server is running.\n";
}
}
// Before 0.3.0 the program was called work. It kept its files in work/ folders
// next to today's mtxsave/ folders, named project files NAME.work, and ran its
// tmux servers on work-NAME sockets. Moves those files to the current names.
void migrate_from_work(const Paths& paths) {
    const auto overridden = [](const char* variable) {
        const char* value = std::getenv(variable);
        return value && *value;
    };
    const auto old_config = paths.config.parent_path() / "work";
    const auto old_state = paths.state.parent_path() / "work";
    // Only default locations move. A projects folder shows that a work/ folder is ours.
    const bool move_config = !overridden("MTXSAVE_CONFIG_HOME") && fs::is_directory(old_config / "projects") &&
                             !fs::exists(fs::symlink_status(paths.config));
    const bool move_state = !overridden("MTXSAVE_STATE_HOME") && fs::is_directory(old_state / "projects") &&
                            !fs::exists(fs::symlink_status(paths.state));
    if (move_config || move_state) {
        // A running old server saves into the old folders whenever a client detaches.
        std::vector<std::string> running_names;
        if (executable("tmux") && fs::is_directory(old_config / "projects")) {
            for (const auto& entry : fs::directory_iterator(old_config / "projects")) {
                const auto name = entry.path().stem().string();
                if (entry.path().extension() == ".work" && is_valid_name(name) &&
                    run({"tmux", "-L", "work-" + name, "has-session"}, OutputCapture::diagnostic, clean_tmux).exit_code == 0)
                    running_names.push_back(name);
            }
        }
        if (!running_names.empty()) {
            std::sort(running_names.begin(), running_names.end());
            std::string list, commands;
            for (const auto& name : running_names) {
                list += (list.empty() ? "" : ", ") + name;
                commands += "\n  tmux -L work-" + name + " kill-server";
            }
            throw std::runtime_error("work was renamed to mtxsave, and your projects need to move to " + paths.config.string() +
                                     ". These are still running under the old name: " + list +
                                     ". Detach from each one, which saves it, then stop it:" + commands +
                                     "\nThen run mtxsave again to move your projects.");
        }
        const auto move = [](const fs::path& from, const fs::path& to, const char* what) {
            fs::create_directories(to.parent_path());
            std::error_code error;
            fs::rename(from, to, error);
            // Another mtxsave process may have finished the move first.
            if (error && !(fs::exists(to) && !fs::exists(from)))
                throw std::runtime_error("Cannot move " + from.string() + " to " + to.string() + ": " + error.message());
            if (!error) std::cerr << "mtxsave: Moved " << what << " from " << from.string() << " to " << to.string() << "\n";
        };
        if (move_config) move(old_config, paths.config, "projects");
        if (move_state) move(old_state, paths.state, "snapshots");
    }
    // Rename NAME.work files. This also finishes a move that was interrupted.
    const auto projects = paths.config / "projects";
    if (!fs::is_directory(projects)) return;
    std::vector<fs::path> old_files;
    for (const auto& entry : fs::directory_iterator(projects))
        if (entry.path().extension() == ".work" && entry.is_regular_file()) old_files.push_back(entry.path());
    for (const auto& file : old_files) {
        auto target = file;
        target.replace_extension(".conf");
        if (!fs::exists(fs::symlink_status(target))) fs::rename(file, target);
    }
}
// Unless the locale is UTF-8, tmux replaces tabs in its output with
// underscores, which breaks the tab-separated output that mtxsave and
// tmux-resurrect read. tmux decides from the first of LC_ALL, LC_CTYPE and LANG
// that is set. Only the character set is changed, not the language.
void ensure_utf8_locale() {
    const auto is_utf8 = [](const char* value) {
        std::string text(value ? value : "");
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
        return text.find("utf-8") != std::string::npos || text.find("utf8") != std::string::npos;
    };
    if (const char* all = std::getenv("LC_ALL"); all && *all) {
        if (!is_utf8(all)) ::setenv("LC_ALL", "C.UTF-8", 1);
        return;
    }
    const char* ctype = std::getenv("LC_CTYPE");
    const char* lang = std::getenv("LANG");
    if (!is_utf8(ctype && *ctype ? ctype : lang)) ::setenv("LC_CTYPE", "C.UTF-8", 1);
}
int main_impl(int argc, char** argv) {
    user_umask = ::umask(0077);
    ensure_utf8_locale();
    if (argc > 1 && (std::string(argv[1]) == "--help" || std::string(argv[1]) == "help")) { help(); return 0; }
    if (argc > 1 && std::string(argv[1]) == "--version") { std::cout << "mtxsave " << version << "\n"; return 0; }
    const Paths paths = Paths::from_environment();
    migrate_from_work(paths);
    const std::string command = argc > 1 ? argv[1] : "open";
    if (command == "list") {
        if (argc > 2) throw std::runtime_error("Unexpected arguments for mtxsave list");
        list_projects(paths); return 0;
    }
    if (command == "config") {
        if (argc != 3) throw std::runtime_error("Usage: mtxsave config NAME");
        std::cout << existing_project_file(paths, argv[2]).string() << "\n"; return 0;
    }
    if (command == "delete") {
        const bool with_worktree = argc == 4 && std::string(argv[3]) == "--worktree";
        if (argc != 3 && !with_worktree) throw std::runtime_error("Usage: mtxsave delete NAME [--worktree]");
        delete_project(paths, argv[2], with_worktree);
        return 0;
    }
    if (command == "rename") {
        if (argc != 4) throw std::runtime_error("Usage: mtxsave rename OLD NEW");
        rename_project(paths, argv[2], argv[3]);
        return 0;
    }
    if (command == "update") {
        if (argc == 3 && std::string(argv[2]) == "--refresh") return refresh_projects(paths);  // Internal: run by an older version.
        if (argc != 2) throw std::runtime_error("Usage: mtxsave update");
        return update(paths);
    }
    if (command == "watch" && argc == 2) {  // Internal: run by the status line.
        watch_agents(paths);
        return 0;
    }
    if (command == "alerts") {  // Internal: run by tmux hooks.
        if (argc == 4 && std::string(argv[2]) == "--left" && is_valid_name(argv[3])) note_left(paths, argv[3]);
        refresh_alerts(paths);
        return 0;
    }
    if (command == "menu") {
        // Internal: what runs in the popup.
        if (argc == 4 && std::string(argv[2]) == "--popup") { run_picker(paths, argv[3]); return 0; }
        // --client is for the key binding, which runs outside any pane.
        const bool with_client = argc == 4 && std::string(argv[2]) == "--client";
        if (argc != 2 && !with_client) throw std::runtime_error("Usage: mtxsave menu");
        show_menu(paths, with_client ? argv[3] : "");
        return 0;
    }
    if (command == "new") {
        const bool with_client = argc == 4 && std::string(argv[2]) == "--client";
        if (argc != 2 && !with_client) throw std::runtime_error("Usage: mtxsave new");
        new_project(paths, with_client ? argv[3] : "");
        return 0;
    }
    if (command == "branch") {
        if (argc < 3 || argc > 4) throw std::runtime_error("Usage: mtxsave branch BRANCH [PROJECT]");
        open_project(paths, branch_workspace(paths, argc == 4 ? argv[3] : current_project(paths), argv[2]), false, false);
        return 0;
    }
    if (command == "history") {
        std::optional<std::string> name;
        bool all = false;
        for (int i = 2; i < argc; ++i) {
            const std::string arg(argv[i]);
            if (arg == "--all") all = true;
            else if (!name && !arg.starts_with("-")) name = arg;
            else throw std::runtime_error("Usage: mtxsave history [NAME] [--all]");
        }
        if (!name) name = current_project(paths);
        validate_name(*name);
        show_history(paths, *name, all);
        return 0;
    }
    if (command == "recover") {
        if (argc == 4 && std::string(argv[2]) == "--client") {  // Internal: the prefix U binding.
            show_menu(paths, argv[3], PickerMode::recovery);
            return 0;
        }
        std::optional<std::string> name, window;
        std::string at;
        const auto usage = "Usage: mtxsave recover [WINDOW] [--at NUMBER] [--project NAME]";
        for (int i = 2; i < argc; ++i) {
            const std::string arg(argv[i]);
            if (arg == "--at" && at.empty() && i + 1 < argc) {
                at = argv[++i];
                if (!decimal(at)) throw std::runtime_error(usage);
            } else if (arg == "--project" && !name && i + 1 < argc) name = argv[++i];
            else if (arg == "--" && !window && i + 2 == argc) window = argv[++i];
            else if (!arg.starts_with('-') && !window) window = arg;
            else throw std::runtime_error(usage);
        }
        if (!name) name = enclosing_project();
        if (!name) name = current_project(paths);
        recover_window(paths, *name, window, at);
        return 0;
    }
    if (command == "adopt") {
        if (argc > 3 || (argc == 3 && argv[2][0] == '-')) throw std::runtime_error("Usage: mtxsave adopt [NAME]");
        adopt_session(paths, argc == 3 ? argv[2] : "");
        return 0;
    }
    if (command == "init") {
        if (argc < 3) throw std::runtime_error("Usage: mtxsave init NAME [--root DIRECTORY]");
        const std::string name(argv[2]);
        validate_name(name);
        fs::path root = fs::current_path();
        if (argc == 5 && std::string(argv[3]) == "--root") root = fs::absolute(argv[4]);
        else if (argc != 3) throw std::runtime_error("Usage: mtxsave init NAME [--root DIRECTORY]");
        create_project(paths, name, root);
        std::cout << "Created " << name << "\nEdit: " << paths.project(name).string()
                  << "\nOpen: mtxsave open " << name << "\n";
        return 0;
    }
    if (command == "open" || command == "save" || command == "stop" || command == "kill") {
        std::optional<std::string> name, return_to;
        std::string client, at;
        bool no_attach = false, fresh = false, quiet = false, all = false;
        for (int i = 2; i < argc; ++i) {
            const std::string arg(argv[i]);
            if (arg == "--no-attach" && command == "open") no_attach = true;
            else if (arg == "--fresh" && command == "open") fresh = true;
            else if (arg == "--at" && command == "open" && i + 1 < argc) {
                at = argv[++i];
                if (at.empty()) throw std::runtime_error("--at needs the number of a save. To see them: mtxsave history");
            }
            // Internal: the project to go back to when switching fails.
            else if (arg == "--return-to" && command == "open" && i + 1 < argc) return_to = argv[++i];
            // Internal: for the key binding, which runs outside any pane.
            else if (arg == "--client" && command == "open" && i + 1 < argc) client = argv[++i];
            else if (arg == "-" && command == "open" && !name) name = "-";
            else if (arg == "--quiet" && command == "save") quiet = true;
            else if (arg == "--all" && (command == "save" || command == "stop")) all = true;
            else if (arg.starts_with("-")) throw std::runtime_error("Unknown option: " + arg);
            else if (!name) name = arg;
            else throw std::runtime_error("Unexpected argument: " + arg);
        }
        if (all) {
            if (name) throw std::runtime_error("Use either a project name or --all, not both.");
            if (command == "save") return save_all_projects(paths, quiet);
            if (const auto current = enclosing_project(); current && stop_from_terminal(*current, "--all")) return 0;
            return stop_all_projects(paths);
        }
        if (!name) name = current_project(paths);
        if (*name == "-") name = previous_project(paths, client);
        // PROJECT@BRANCH, or @BRANCH for the current project.
        if (const auto sign = name->find('@'); sign != std::string::npos && command == "open")
            name = branch_workspace(paths, sign == 0 ? current_project(paths) : name->substr(0, sign), name->substr(sign + 1));
        validate_name(*name);
        if (!at.empty()) {
            if (fresh) throw std::runtime_error("Use either --at or --fresh, not both.");
            (void)existing_project_file(paths, *name);
            const auto save = find_save(saves_of(paths, *name), *name, at).file;
            (void)saved_panes(save, true);
            // Stopping the project this runs in would end this too, so its terminal does the rest.
            if (enclosing_project() == *name) {
                if (no_attach) throw std::runtime_error("Run this without --no-attach, or from outside " + *name + ".");
                check(run({"tmux", "detach-client", "-E", "exec " + own_command() + " open " + *name + " --at " + shell_quote(save.filename().string())}),
                      "Cannot leave " + *name);
                return 0;
            }
            go_back_to(paths, *name, save);
        }
        if (command == "open") {
            try { open_project(paths, *name, no_attach, fresh, client, return_to.value_or("")); }
            catch (const std::exception& error) {
                if (!return_to || !is_valid_name(*return_to) || !running(*return_to)) throw;
                std::cerr << "mtxsave: " << error.what() << "\nPress Enter to go back to " << *return_to << "." << std::flush;
                (void)wait_for_enter();
                attach(*return_to);
            }
        }
        else if (command == "save") save_project(paths, *name, quiet);
        else if (command == "stop") {
            if (enclosing_project() != *name || !stop_from_terminal(*name, *name)) stop_project(paths, *name);
        }
        else kill_project(paths, *name);
        return 0;
    }
    throw std::runtime_error("Unknown command: " + command + ". Run mtxsave --help.");
}
}

int main(int argc, char** argv) {
    try { return work::main_impl(argc, argv); }
    catch (const std::exception& error) {
        std::cerr << "mtxsave: " << error.what() << "\n";
        return 1;
    }
}
