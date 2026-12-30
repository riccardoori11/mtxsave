#include "work/process.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <memory>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace work {
namespace {
class Descriptor {
public:
    explicit Descriptor(int fd = -1) : fd_(fd) {}
    ~Descriptor() { close(); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    int get() const { return fd_; }
    void close() {
        if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
    }
private:
    int fd_;
};

class SpawnActions {
public:
    SpawnActions() {
        const int error = posix_spawn_file_actions_init(&actions);
        if (error) throw std::runtime_error(std::strerror(error));
    }
    ~SpawnActions() { posix_spawn_file_actions_destroy(&actions); }
    SpawnActions(const SpawnActions&) = delete;
    SpawnActions& operator=(const SpawnActions&) = delete;
    posix_spawn_file_actions_t actions{};
};

// With WNOHANG, nothing if it is still running.
std::optional<int> wait_for(pid_t pid, int options = 0) {
    int status{};
    for (;;) {
        const auto done = ::waitpid(pid, &status, options);
        if (done > 0) break;
        if (done == 0) return std::nullopt;
        if (errno != EINTR) throw std::runtime_error("waitpid: " + std::string(std::strerror(errno)));
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}
}

namespace {
struct Child {
    explicit Child(int output) : reader(output) {}
    pid_t pid{-1};
    Descriptor reader;  // Its output, unless that is inherited.
    ProcessResult result;
    std::optional<int> exit_code;
    std::chrono::steady_clock::time_point started{std::chrono::steady_clock::now()};
};
std::unique_ptr<Child> start(const std::vector<std::string>& args, OutputCapture capture, const Environment& overrides,
                             std::optional<std::chrono::milliseconds> timeout) {
    if (args.empty()) throw std::runtime_error("Cannot run an empty command.");
    std::vector<char*> argv;
    for (const auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);

    std::map<std::string, std::string> env;
    for (char** item = environ; *item; ++item) {
        std::string value(*item);
        const auto equal = value.find('=');
        if (equal != std::string::npos) env[value.substr(0, equal)] = value.substr(equal + 1);
    }
    for (const auto& [key, value] : overrides) {
        if (value) env[key] = *value; else env.erase(key);
    }
    std::vector<std::string> storage;
    for (const auto& [key, value] : env) storage.push_back(key + "=" + value);
    std::vector<char*> envp;
    for (auto& item : storage) envp.push_back(item.data());
    envp.push_back(nullptr);

    int fds[2]{-1, -1};
    const bool captured = capture != OutputCapture::inherit;
    if (captured && ::pipe2(fds, O_CLOEXEC) < 0)
        throw std::runtime_error("pipe: " + std::string(std::strerror(errno)));
    auto child = std::make_unique<Child>(fds[0]);
    Descriptor writer(fds[1]);
    SpawnActions actions;
    // Children start with no blocked signals, even while this process holds
    // some back (see TerminationSignalsHeld in main.cpp).
    posix_spawnattr_t attributes;
    if (const int error = posix_spawnattr_init(&attributes)) throw std::runtime_error(std::strerror(error));
    struct AttributesGuard {
        posix_spawnattr_t* value;
        ~AttributesGuard() { posix_spawnattr_destroy(value); }
    } attributes_guard{&attributes};
    sigset_t no_signals;
    sigemptyset(&no_signals);
    if (const int error = posix_spawnattr_setsigmask(&attributes, &no_signals)) throw std::runtime_error(std::strerror(error));
    if (const int error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK)) throw std::runtime_error(std::strerror(error));
    // tmux passes its input on to the server. One that is stuck would keep this
    // terminal open, and with it the popup that it belongs to.
    if (timeout)
        if (const int error = posix_spawn_file_actions_addopen(&actions.actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0)) throw std::runtime_error(std::strerror(error));
    if (captured) {
        for (const int target : {STDOUT_FILENO, STDERR_FILENO}) {
            const int error = posix_spawn_file_actions_adddup2(&actions.actions, writer.get(), target);
            if (error) throw std::runtime_error(std::strerror(error));
        }
        for (const int fd : fds) {
            const int error = posix_spawn_file_actions_addclose(&actions.actions, fd);
            if (error) throw std::runtime_error(std::strerror(error));
        }
    }
    const int error = posix_spawnp(&child->pid, argv[0], &actions.actions, &attributes, argv.data(), envp.data());
    if (error) throw std::runtime_error("Cannot run " + args[0] + ": " + std::strerror(error));
    writer.close();
    return child;
}
// Waits until one of these has ended or taken too long, and returns its position.
std::size_t next_finished(const std::vector<Child*>& children, OutputCapture capture, std::optional<std::chrono::milliseconds> timeout) {
    char buffer[4096];
    for (;;) {
        const bool ended = std::any_of(children.begin(), children.end(), [](const Child* child) { return child->exit_code.has_value(); });
        std::vector<pollfd> inputs;
        for (const Child* child : children) inputs.push_back({child->reader.get(), POLLIN, 0});
        if (::poll(inputs.data(), static_cast<nfds_t>(inputs.size()), ended ? 0 : 100) < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("poll: " + std::string(std::strerror(errno)));
        }
        for (std::size_t i = 0; i < children.size(); ++i) {
            auto& child = *children[i];
            if (inputs[i].revents == 0) {
                // Something left in the background can keep the pipe open. Once the
                // process itself has ended, only what it has written already counts.
                if (child.exit_code) return i;
                child.exit_code = wait_for(child.pid, WNOHANG);
            } else {
                const ssize_t count = ::read(child.reader.get(), buffer, sizeof buffer);
                if (count == 0) return i;
                if (count < 0) {
                    if (errno == EINTR) continue;
                    throw std::runtime_error("read: " + std::string(std::strerror(errno)));
                }
                auto& output = child.result.output;
                output.append(buffer, static_cast<std::size_t>(count));
                // Keep diagnostics bounded, but always drain the child pipe.
                constexpr std::size_t limit{65536};
                if (capture == OutputCapture::diagnostic && output.size() > limit) output.erase(0, output.size() - limit);
            }
            if (timeout && !child.exit_code && std::chrono::steady_clock::now() - child.started > *timeout) {
                ::kill(child.pid, SIGKILL);
                child.result.timed_out = true;
                return i;
            }
        }
    }
}
ProcessResult result_of(Child& child) {
    child.reader.close();
    child.result.exit_code = child.exit_code ? *child.exit_code : wait_for(child.pid).value_or(1);
    return std::move(child.result);
}
// Ends without the results, but leaves no process behind that nobody waits for.
void give_up(Child& child) {
    child.reader.close();
    try { if (!child.exit_code) (void)wait_for(child.pid); } catch (const std::exception&) {}
}
}

ProcessResult run(const std::vector<std::string>& args, OutputCapture capture, const Environment& environment,
                  std::optional<std::chrono::milliseconds> timeout) {
    const auto child = start(args, capture, environment, timeout);
    if (capture != OutputCapture::inherit) {
        try { (void)next_finished({child.get()}, capture, timeout); }
        catch (...) { give_up(*child); throw; }
    }
    return result_of(*child);
}

std::vector<ProcessResult> run_all(const std::vector<std::vector<std::string>>& commands, const Environment& environment,
                                   std::optional<std::chrono::milliseconds> timeout) {
    constexpr std::size_t limit{16};
    constexpr auto capture = OutputCapture::complete;
    std::vector<ProcessResult> results(commands.size());
    std::vector<std::pair<std::size_t, std::unique_ptr<Child>>> active;  // With the position of the command.
    const auto finish_one = [&] {
        std::vector<Child*> children;
        for (const auto& item : active) children.push_back(item.second.get());
        const auto done = active.begin() + static_cast<std::ptrdiff_t>(next_finished(children, capture, timeout));
        results[done->first] = result_of(*done->second);
        active.erase(done);
    };
    try {
        for (std::size_t next = 0; next < commands.size();) {
            if (active.size() == limit) finish_one();
            try { active.emplace_back(next, start(commands[next], capture, environment, timeout)); ++next; }
            catch (const std::exception&) {  // Perhaps too many files or processes.
                if (active.empty()) throw;
                finish_one();
            }
        }
        while (!active.empty()) finish_one();
    } catch (...) {
        for (const auto& item : active) give_up(*item.second);
        throw;
    }
    return results;
}

bool process_suspended(const std::string& pid) {
    if (pid.empty() || pid.find_first_not_of("0123456789") != std::string::npos) return false;
    // PID (NAME) STATE ..., where NAME can contain anything.
    std::ifstream file("/proc/" + pid + "/stat");
    const std::string stat{std::istreambuf_iterator<char>(file), {}};
    const auto name_end = stat.rfind(") ");
    return name_end != std::string::npos && stat.compare(name_end + 2, 1, "T") == 0;
}
std::optional<std::string> executable(const std::string& name) {
    if (name.find('/') != std::string::npos) {
        if (::access(name.c_str(), X_OK) == 0) return name;
        return std::nullopt;
    }
    const char* raw = std::getenv("PATH");
    if (!raw) return std::nullopt;
    std::string paths(raw);
    std::size_t start = 0;
    for (;;) {
        const auto end = paths.find(':', start);
        auto dir = paths.substr(start, end == std::string::npos ? end : end - start);
        if (dir.empty()) dir = ".";
        const auto path = std::filesystem::path(dir) / name;
        if (::access(path.c_str(), X_OK) == 0 && !std::filesystem::is_directory(path))
            return std::filesystem::absolute(path).string();
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return std::nullopt;
}

std::string shell_quote(const std::string& value) {
    std::string result = "'";
    for (const char c : value) result += c == '\'' ? "'\\''" : std::string(1, c);
    return result + "'";
}

std::string tmux_quote(const std::string& value) {
    std::string result = "\"";
    for (const char c : value) {
        if (c == '\\' || c == '\"' || c == '$') result += '\\';
        result += c;
    }
    return result + "\"";
}
}
