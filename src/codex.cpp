#include "work/codex.hpp"
#include "work/json.hpp"
#include "work/process.hpp"
#include "work/project.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unistd.h>

namespace work {
bool is_session_id(const std::string& text) {
    return text.size() == 36 && text.find_first_not_of("0123456789abcdefABCDEF-") == std::string::npos;
}
std::vector<std::string> stat_fields(const fs::path& folder) {
    const auto status = read_file(folder / "stat");
    std::istringstream input(status.substr(status.rfind(')') + 1));
    std::vector<std::string> fields;
    for (std::string field; input >> field;) fields.push_back(field);
    if (fields.size() < 20) throw std::runtime_error("Cannot read a process.");
    return fields;
}
std::map<std::string, std::string> environment_of(const fs::path& folder) {
    std::map<std::string, std::string> result;
    std::istringstream environment(read_file(folder / "environ"));
    for (std::string line; std::getline(environment, line, '\0');)
        if (const auto equal = line.find('='); equal != std::string::npos) result.emplace(line.substr(0, equal), line.substr(equal + 1));
    return result;
}
namespace {
struct Invocation {
    bool conversation{true};  // Not another subcommand, such as exec.
    bool resumes{false};
    std::string id, directory;  // Of resume, and of --cd.
    std::vector<std::string> options;
};
// Prompts are left out, so that they aren't sent again. If there is an option that this
// doesn't know, which may restrict Codex, neither are those kept that give it more freedom.
Invocation parse(const std::vector<std::string>& arguments) {
    const std::set<std::string> flags{"--oss", "--search", "--no-alt-screen", "--no-daemon", "--strict-config"};
    const std::set<std::string> freedom{"--dangerously-bypass-approvals-and-sandbox", "--yolo", "--dangerously-bypass-hook-trust", "--approve-for-me"};
    const std::set<std::string> with_value{"-c", "--config", "-m", "--model", "-p", "--profile", "-s", "--sandbox", "-a", "--ask-for-approval",
                                           "-C", "--cd", "--add-dir", "--enable", "--disable", "--local-provider"};
    // Which conversation to open, which is known already, and others that only matter at the start.
    const std::set<std::string> dropped{"--last", "--all", "--include-non-interactive", "--worktree"};
    // Conversations that are kept on another computer.
    const std::set<std::string> elsewhere{"--remote", "--remote-auth-token-env", "--cloud", "--env"};
    const std::set<std::string> subcommands{"agents", "exec", "e", "review", "login", "logout", "mcp", "mcp-server", "plugin", "app-server",
        "remote-control", "completion", "update", "doctor", "sandbox", "debug", "apply", "a", "queue", "archive", "delete", "unarchive",
        "migrate-rollouts", "migrate-nfs-db", "cloud", "exec-server", "features", "help"};
    Invocation result;
    std::vector<std::pair<std::vector<std::string>, bool>> options;  // And whether it gives more freedom.
    bool complete = true;
    int words = 0;
    for (std::size_t i = 0; i < arguments.size() && arguments[i] != "--"; ++i) {
        const auto& argument = arguments[i];
        if (!argument.starts_with("-") || argument == "-") {
            if (words == 0 && subcommands.contains(argument)) result.conversation = false;
            else if (words == 0 && (argument == "resume" || argument == "fork")) result.resumes = argument == "resume";
            else if (words == 1 && result.resumes && is_session_id(argument)) result.id = argument;
            else if (words == 0) words = 1;  // A prompt.
            ++words;
            continue;
        }
        // --option=value, -o value, or -ovalue.
        const bool is_long = argument.starts_with("--");
        const auto option = is_long ? argument.substr(0, argument.find('=')) : argument.substr(0, 2);
        const bool has_value = option != argument;
        if (elsewhere.contains(option)) result.conversation = false;
        else if (flags.contains(argument)) options.push_back({{argument}, false});
        else if (freedom.contains(argument)) options.push_back({{argument}, true});
        else if (option == "-i" || option == "--image") {
            while (!has_value && i + 1 < arguments.size() && !arguments[i + 1].starts_with("-")) ++i;
        } else if (with_value.contains(option) && (has_value || i + 1 < arguments.size())) {
            const auto value = !has_value ? arguments[++i] : is_long ? argument.substr(option.size() + 1) : argument.substr(argument[2] == '=' ? 3 : 2);
            if (option == "-C" || option == "--cd") result.directory = value;
            const bool frees = value.find("danger") != std::string::npos || value.find("trust") != std::string::npos ||
                               value.find("never") != std::string::npos || value.find("bypass") != std::string::npos;
            if (has_value) options.push_back({{argument}, frees}); else options.push_back({{option, value}, frees});
        } else if (!dropped.contains(argument)) complete = false;
    }
    for (const auto& [option, frees] : options)
        if (complete || !frees) result.options.insert(result.options.end(), option.begin(), option.end());
    return result;
}

// Codex keeps each conversation in sessions/YYYY/MM/DD/rollout-YYYY-MM-DDTHH-MM-SS-ID.jsonl.
std::string id_of(const fs::path& file) {
    const auto name = file.filename().string();
    if (!name.starts_with("rollout-") || name.size() < 28 + 36 + 6 || name.compare(28 + 36, 6, ".jsonl") != 0) return "";
    const auto id = name.substr(28, 36);
    return is_session_id(id) ? id : "";
}
// When it was started, in milliseconds since 1970. An id starts with that.
std::int64_t time_of(const std::string& id) {
    try { return std::stoll(id.substr(0, 8) + id.substr(9, 4), nullptr, 16); }
    catch (const std::exception&) { return 0; }
}
struct Conversation { bool by_user{false}; std::string directory; };
// From its first line. The others can be long, and aren't read.
Conversation describe(const fs::path& file) {
    std::ifstream input(file, std::ios::binary);
    std::string line(16384, '\0');
    input.read(line.data(), static_cast<std::streamsize>(line.size()));
    line.resize(static_cast<std::size_t>(input.gcount()));
    line.resize(std::min(line.size(), line.find('\n')));
    const auto originator = json_string(line, "originator").value_or("");
    // Conversations of agents that Codex starts by itself have more than a name here.
    const auto source = json_string(line, "source").value_or("");
    return {(originator == "codex-tui" || originator == "codex_cli_rs") && !source.empty() && source != "exec", json_string(line, "cwd").value_or("")};
}

struct Process {
    fs::path folder;
    std::map<std::string, std::string> environment;
    std::int64_t started{0};  // In milliseconds since 1970.
};
Process inspect(pid_t pid) {
    Process process;
    process.folder = "/proc/" + std::to_string(pid);
    process.environment = environment_of(process.folder);
    timespec since_boot{};
    ::clock_gettime(CLOCK_BOOTTIME, &since_boot);
    const auto age = since_boot.tv_sec * 1000 + since_boot.tv_nsec / 1000000 - std::stoll(stat_fields(process.folder)[19]) * 1000 / ::sysconf(_SC_CLK_TCK);
    process.started = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() - age;
    return process;
}
// Codex puts the name of the conversation in the title of its terminal.
std::string title_of(const Process& process) {
    const auto tmux = process.environment.find("TMUX"), pane = process.environment.find("TMUX_PANE");
    if (tmux == process.environment.end() || pane == process.environment.end()) return "";
    const auto socket = tmux->second.substr(0, tmux->second.find(','));
    if (socket.empty() || pane->second.empty()) return "";
    const auto result = run({"tmux", "-S", socket, "display-message", "-p", "-t", pane->second, "#{pane_title}"}, OutputCapture::complete,
                            {}, std::chrono::milliseconds(1000));
    return result.exit_code == 0 && !result.timed_out ? trim(result.output) : "";
}
constexpr const char* action_required = "Action Required";  // After "[ ! ] ", which blinks.
// The title is made of parts such as "Name | folder". A symbol that shows it is
// working can come before the name, and a long name can be cut off.
bool title_has(std::string title, const std::string& name) {
    if (name.empty()) return false;
    const std::string separator = " | ";
    if (const auto at = title.find(action_required); at != std::string::npos && at <= 6) {
        title.erase(0, at + std::string(action_required).size());
        title.erase(0, title.find_first_not_of(" |"));
    }
    const auto text = separator + title + separator;
    if (text.find(separator + name + separator) != std::string::npos) return true;
    for (std::size_t start = separator.size(); start < text.size();) {
        const auto end = text.find(separator, start);
        if (end == std::string::npos) break;
        auto part = text.substr(start, end - start);
        if (const auto space = part.find(' '); space != std::string::npos && space <= 4 &&
            std::all_of(part.begin(), part.begin() + static_cast<std::ptrdiff_t>(space), [](unsigned char c) { return c >= 128; })) {
            if (text.compare(start + space + 1, name.size() + separator.size(), name + separator) == 0) return true;
            part.erase(0, space + 1);
        }
        for (const std::string dots : {"…", "..."})
            if (part.ends_with(dots) && part.size() >= dots.size() + 8 && name.starts_with(trim(part.substr(0, part.size() - dots.size())))) return true;
        start = end + separator.size();
    }
    return false;
}
bool is_codex(const std::vector<std::string>& arguments) {
    return !arguments.empty() && fs::path(arguments.front()).filename() == "codex";
}
// Whether another Codex is open in this folder, which a conversation there could belong to.
bool has_company(const Process& process, const std::string& own_group, const fs::path& directory) {
    std::error_code error;
    for (const auto& entry : fs::directory_iterator("/proc", error)) {
        const auto pid = entry.path().filename().string();
        if (pid.find_first_not_of("0123456789") != std::string::npos || entry.path() == process.folder) continue;
        try {
            if (trim(read_file(entry.path() / "comm")) != "codex") continue;
            const auto fields = stat_fields(entry.path());
            if (fields[4] == "0" || fields[2] == own_group) continue;  // Without a terminal, or started by this one.
            if (fs::read_symlink(entry.path() / "cwd") == directory) return true;
        } catch (const std::exception&) {}  // It exited, or belongs to someone else.
    }
    return false;
}
// The id of the conversation. Empty if nothing was said yet, and nothing if that isn't certain.
std::optional<std::string> open_conversation(pid_t pid, const Invocation& invocation, const Process& process, const std::string& title,
                                             std::map<std::string, fs::path>& files) {
    const auto value = [&](const char* name) { const auto at = process.environment.find(name); return at == process.environment.end() ? std::string{} : at->second; };
    const fs::path home = value("CODEX_HOME").empty() ? fs::path(value("HOME")) / ".codex" : fs::path(value("CODEX_HOME"));

    std::error_code error;
    // Without its background server, Codex has the file open itself. The npm package starts it from another process.
    std::vector<fs::path> processes{process.folder};
    try {
        std::istringstream children(read_file(process.folder / "task" / std::to_string(pid) / "children"));
        for (std::string child; children >> child;) processes.push_back(fs::path("/proc") / child);
    } catch (const std::exception&) {}
    std::set<std::string> own;
    for (const auto& folder : processes)
        for (const auto& entry : fs::directory_iterator(folder / "fd", error)) {
            const auto file = fs::read_symlink(entry.path(), error);
            if (const auto id = error ? "" : id_of(file); !id.empty() && describe(file).by_user) own.insert(id);
        }
    for (fs::recursive_directory_iterator entry(home / "sessions", error), end; !error && entry != end; entry.increment(error))
        if (const auto id = id_of(entry->path()); !id.empty()) files.emplace(id, entry->path());
    if (own.size() == 1) return *own.begin();
    std::map<std::string, std::string> names;  // The last one counts.
    std::ifstream index(home / "session_index.jsonl");
    for (std::string line; std::getline(index, line);)
        if (const auto id = json_string(line, "id"), name = json_string(line, "thread_name"); id && name) names[*id] = trim(*name);

    const auto working = fs::read_symlink(process.folder / "cwd");
    const auto directory = invocation.directory.empty() ? working : fs::weakly_canonical(working / invocation.directory);
    std::vector<std::string> named, named_here;
    for (const auto& [id, name] : names)
        if (const auto file = files.find(id); file != files.end() && title_has(title, name)) {
            named.push_back(id);
            if (const auto about = describe(file->second); about.by_user && about.directory == directory) named_here.push_back(id);
        }
    if (named_here.size() == 1) return named_here.front();
    if (named_here.empty() && named.size() == 1) return named.front();
    if (!named.empty()) return std::nullopt;

    std::vector<std::string> since;
    for (const auto& [id, file] : files)
        if (time_of(id) >= process.started - 1000)
            if (const auto about = describe(file); about.by_user && about.directory == directory) since.push_back(id);
    if (since.empty()) return invocation.resumes && invocation.id.empty() ? std::nullopt : std::optional(files.contains(invocation.id) ? invocation.id : "");
    // The title would show the name of this one.
    const bool names_shown = title == directory.filename() || title.find(" | ") != std::string::npos;
    if (since.size() > 1 || (names_shown && !names[since.front()].empty())) return std::nullopt;
    if (has_company(process, stat_fields(process.folder)[2], working)) return std::nullopt;
    return since.front();
}
}

std::optional<std::vector<std::string>> codex_command(pid_t pid, const std::vector<std::string>& arguments) {
    auto own = arguments;
    if (own.size() > 1 && (fs::path(own[0]).filename() == "node" || fs::path(own[0]).filename() == "bun")) {
        own.erase(own.begin());
        if (fs::path(own[0]).filename() == "codex.js") own[0] = "codex";
    }
    if (!is_codex(own)) return std::nullopt;
    const auto invocation = parse({own.begin() + 1, own.end()});
    if (!invocation.conversation) return std::vector<std::string>{};
    for (const auto& option : invocation.options)  // These can't be typed into a shell.
        if (std::any_of(option.begin(), option.end(), [](unsigned char c) { return c < 32 || c == 127; })) return std::vector<std::string>{};
    std::optional<std::string> id;
    try {
        const auto process = inspect(pid);
        std::map<std::string, fs::path> files;
        id = open_conversation(pid, invocation, process, title_of(process), files);
    } catch (const std::exception&) {}
    std::vector<std::string> command{"codex"};
    if (!id || !id->empty()) command.push_back("resume");
    command.insert(command.end(), invocation.options.begin(), invocation.options.end());
    if (id && !id->empty()) command.push_back(*id);
    return command;
}
AgentStatus codex_status(pid_t pid, const std::vector<std::string>& arguments) {
    if (!is_codex(arguments)) return {};
    const auto invocation = parse({arguments.begin() + 1, arguments.end()});
    if (!invocation.conversation) return {};
    const auto process = inspect(pid);
    const auto title = title_of(process);
    if (const auto at = title.find(action_required); at != std::string::npos && at <= 6) return {AgentStatus::State::waiting};
    // A spinner, which is a character with a pattern of dots: U+2800 to U+28FF.
    if (title.size() >= 3 && title[0] == '\xe2' && static_cast<unsigned char>(title[1]) >= 0xa0 && static_cast<unsigned char>(title[1]) <= 0xa3)
        return {AgentStatus::State::working};
    std::map<std::string, fs::path> files;
    const auto id = open_conversation(pid, invocation, process, title, files);
    const auto file = id ? files.find(*id) : files.end();
    if (file == files.end()) return {};
    const auto changed = std::chrono::duration_cast<std::chrono::milliseconds>(
        fs::file_time_type::clock::to_sys(fs::last_write_time(file->second)).time_since_epoch()).count();
    if (changed < process.started) return {};  // Nothing was said since it was opened again.
    // The spinner can be turned off. The conversation also says when Codex starts and ends an answer.
    std::ifstream input(file->second, std::ios::binary);
    constexpr std::streamoff most = 262144;
    input.seekg(0, std::ios::end);
    const auto length = std::min<std::streamoff>(input.tellg(), most);
    input.seekg(-length, std::ios::end);
    std::string end(static_cast<std::size_t>(length), '\0');
    input.read(end.data(), length);
    const auto last = [&](const std::string& type) { const auto at = end.rfind("\"payload\":{\"type\":\"" + type + '"'); return at == std::string::npos ? -1 : static_cast<std::ptrdiff_t>(at); };
    const auto ended = std::max(last("task_complete"), last("turn_aborted"));
    if (ended < 0 || ended < last("task_started")) return {AgentStatus::State::working};
    return {AgentStatus::State::done, changed};
}
bool reopens_codex(const std::vector<std::string>& arguments) {
    if (arguments.empty() || arguments.front() != "codex") return false;
    const bool resumes = arguments.size() > 1 && arguments[1] == "resume";
    std::vector<std::string> options(arguments.begin() + (resumes ? 2 : 1), arguments.end());
    if (resumes && !options.empty() && is_session_id(options.back())) options.pop_back();
    const auto parsed = parse(options);
    return parsed.conversation && parsed.options == options;
}
}
