#include "assistant.hpp"
#include "interrupt.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <format>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace my {
namespace {

[[noreturn]] void fail(const std::string& message) {
    throw std::system_error(errno, std::generic_category(), message);
}

class File {
public:
    explicit File(int fd) : fd_(fd) {}
    ~File() { if (fd_ >= 0) ::close(fd_); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    File(File&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    File& operator=(File&& other) noexcept { std::swap(fd_, other.fd_); return *this; }
    [[nodiscard]] int get() const { return fd_; }

private:
    int fd_;
};

bool reserved(const fs::path& name) {
    return name == ".codex" || name == ".git" || name == ".conda";
}

bool within(const fs::path& path, const fs::path& base) {
    return std::ranges::mismatch(path, base).in2 == base.end();
}

void check_path(const fs::path& path) {
    if (path.empty() || path.is_absolute() || path.native().contains('\0') ||
        std::ranges::any_of(path, [](const fs::path& part) {
            return part.empty() || part == ".." || reserved(part);
        })) {
        throw std::runtime_error("Expected a workspace-relative path outside reserved directories");
    }
}

File open_directory(const fs::path& root, const fs::path& path, bool create) {
    if (!path.empty()) {
        check_path(path);
    }
    File current(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (current.get() < 0) {
        fail("Open workspace directory");
    }
    for (const auto& part : path) {
        if (create && ::mkdirat(current.get(), part.c_str(), 0700) < 0 && errno != EEXIST) {
            fail("Create directory " + part.string());
        }
        File next(::openat(current.get(), part.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (next.get() < 0) {
            fail("Open directory " + part.string());
        }
        current = std::move(next);
    }
    return current;
}

void write_all(int fd, std::string_view content) {
    while (!content.empty()) {
        const auto count = ::write(fd, content.data(), content.size());
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            fail("Write file");
        }
        content.remove_prefix(static_cast<std::size_t>(count));
    }
}

std::string read_at(int fd, std::size_t offset, std::size_t limit) {
    std::string data(limit, '\0');
    std::size_t size = 0;
    while (size < limit) {
        const auto count = ::pread(fd, data.data() + size, limit - size, static_cast<off_t>(offset + size));
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            fail("Read file");
        }
        if (count == 0) {
            break;
        }
        size += static_cast<std::size_t>(count);
    }
    data.resize(size);
    return data;
}

std::string message_title(std::string_view message, std::size_t max_bytes) {
    constexpr int word_limit = 40;
    constexpr std::string_view prohibited = "\\:*?\"<>|";
    std::string title;
    int words = 0;
    bool in_word = false;
    std::size_t last_word_end = 0;
    for (std::size_t i = 0; i < message.size();) {
        const auto start = i++;
        while (i < message.size() && (static_cast<unsigned char>(message[i]) & 0xc0) == 0x80) {
            ++i;
        }
        const char c = message[start];
        const bool whitespace = c == ' ' || (c >= '\t' && c <= '\r');
        if (whitespace && words == word_limit) {
            break;
        }
        if (whitespace && words == 0) {
            continue;
        }
        if (!whitespace && !in_word) {
            ++words;
        }
        in_word = !whitespace;
        auto part = message.substr(start, i - start);
        if (c == '/') {
            part = "~";
        } else if (c == '~') {
            part = "~~";
        } else if (prohibited.contains(c) || static_cast<unsigned char>(c) < ' ' || c == '\x7f') {
            part = "-";
        }
        if (title.size() + part.size() > max_bytes) {
            break;
        }
        title += part;
        if (in_word) {
            last_word_end = title.size();
        }
    }
    title.resize(last_word_end);
    return title.empty() ? "message" : title;
}

bool needs_command_group(std::string_view command) {
    // Leave continuation handling, quoting and heredocs to Bash.
    for (std::size_t i = 0; i + 1 < command.size(); ++i) {
        if (command[i] == '\\') {
            ++i;
        } else if (command[i] == '\n') {
            return true;
        }
    }
    return false;
}

int wait_for_command(pid_t child) {
    if (::setpgid(child, child) < 0 && errno != EACCES && errno != ESRCH) {
        const auto group_error = errno;
        ::kill(child, SIGKILL);
        while (::waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
        errno = group_error;
        fail("Set command process group");
    }

    set_interrupt_group(child);
    // Keep the group leader's PID reserved until the interrupt handler is unregistered.
    siginfo_t child_info{};
    int options = WEXITED | WNOWAIT | WNOHANG;
    std::optional<std::chrono::steady_clock::time_point> interrupt_deadline;
    while (true) {
        const auto result = ::waitid(P_PID, child, &child_info, options);
        if (result == 0 && child_info.si_pid == child) {
            break;
        }
        if (result < 0 && errno != EINTR) {
            set_interrupt_group(0);
            fail("Wait for command");
        }
        if (interrupt_pending()) {
            const auto now = std::chrono::steady_clock::now();
            if (!interrupt_deadline) {
                interrupt_deadline = now + std::chrono::seconds{1};
            } else if (now >= *interrupt_deadline) {
                ::kill(-child, SIGKILL);
                options = WEXITED | WNOWAIT;
                continue;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{25});
    }
    set_interrupt_group(0);
    ::kill(-child, SIGKILL);

    int status = 0;
    while (::waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            fail("Reap command");
        }
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

}  // namespace

std::string timestamp() {
    using namespace std::chrono;
    const auto now = floor<microseconds>(system_clock::now());
    const auto second = floor<seconds>(now);
    return std::format("{:%Y%m%dT%H%M%S}.{:06}Z", second, (now - second).count());
}

Workspace::Workspace(const fs::path& root, const fs::path& codex_home)
    : root_(fs::canonical(root)) {
    const auto credentials = fs::weakly_canonical(codex_home);
    if (fs::is_symlink(fs::symlink_status(codex_home))) {
        throw std::runtime_error("Use a real .codex directory for credential lookup");
    }
    if (!fs::is_directory(root_) || within(root_, credentials) ||
        (within(credentials, root_) && credentials.parent_path() != root_)) {
        throw std::runtime_error("Choose a workspace beside or separate from the credential directory");
    }
    for (const auto& channel : work_channels) {
        (void)open_directory(root_, fs::path(".work") / channel.folder, true);
    }
}

std::vector<fs::path> Workspace::inventory(const Channel& channel) const {
    const auto relative = fs::path(".work") / channel.folder;
    const auto directory = open_directory(root_, relative, true);
    const auto opened = fs::path("/proc/self/fd") / std::to_string(directory.get());
    std::vector<std::pair<fs::file_time_type, fs::path>> files;
    for (const auto& file : fs::recursive_directory_iterator(opened, fs::directory_options::skip_permission_denied)) {
        if (fs::is_regular_file(file.symlink_status())) {
            std::error_code error;
            const auto modified = file.last_write_time(error);
            if (!error) {
                files.emplace_back(modified, relative / file.path().lexically_relative(opened));
            }
        }
    }
    const auto limit = std::min<std::size_t>(files.size(), 100);
    std::ranges::partial_sort(files, files.begin() + limit, std::greater<>{});
    std::vector<fs::path> result;
    result.reserve(limit);
    for (std::size_t i = 0; i < limit; ++i) {
        result.push_back(std::move(files[i].second));
    }
    return result;
}

namespace {

enum class ControlRole { user, thought, assistant };

struct ControlEntry {
    fs::path path;
    ControlRole role;
};

std::vector<ControlEntry> control_entries(const fs::path& root, bool users_only) {
    const fs::path control = ".work/control";
    std::vector<ControlEntry> entries;
    for (const auto& file : fs::directory_iterator(root / control)) {
        const auto name = file.path().filename().string();
        // The preview itself may contain role names. Only inspect the role after the timestamp.
        const auto dash = name.find('-');
        if (dash == std::string::npos || !(name.ends_with(".md") || name.ends_with(".txt"))) {
            continue;
        }
        const auto role = std::string_view(name).substr(dash);
        ControlRole kind;
        if (role.starts_with("-user-")) {
            kind = ControlRole::user;
        } else if (!users_only && role.starts_with("-assistant-")) {
            kind = ControlRole::assistant;
        } else if (!users_only && (role.starts_with("-thought_") || role.starts_with("-thought-"))) {
            kind = ControlRole::thought;
        } else {
            continue;
        }
        if (fs::is_regular_file(file.symlink_status())) {
            entries.push_back({control / name, kind});
        }
    }
    std::ranges::sort(entries, {}, &ControlEntry::path);
    return entries;
}

}  // namespace

std::vector<fs::path> Workspace::recent_control_files() const {
    const auto entries = control_entries(root_, /*users_only=*/false);
    const auto latest_reply = std::ranges::find_last(entries, ControlRole::assistant, &ControlEntry::role).begin();
    std::size_t first = entries.size();
    std::size_t end = entries.size();
    int users = 0;
    for (auto i = entries.size(); i > 0; --i) {
        if (entries[i - 1].role == ControlRole::user) {
            if (users == 0) {
                end = i;
            }
            first = i - 1;
            if (++users == 10) {
                break;
            }
        }
    }
    std::vector<fs::path> result;
    result.reserve(end - first + 1);
    for (auto i = first; i < end; ++i) {
        if (entries[i].role != ControlRole::assistant) {
            result.push_back(entries[i].path);
        }
    }
    if (latest_reply != entries.end()) {
        result.insert(std::ranges::lower_bound(result, latest_reply->path), latest_reply->path);
    }
    return result;
}

std::vector<std::string> Workspace::prompt_history() const {
    std::vector<std::string> prompts;
    for (const auto& entry : control_entries(root_, /*users_only=*/true)) {
        const auto& path = entry.path;
        try {
            auto prompt = read(path, 0, fs::file_size(root_ / path)).content;
            if (prompt.ends_with('\n')) {
                prompt.pop_back();
            }
            if (prompt.find_first_not_of(" \t\r\n") != std::string::npos && !prompt.contains('\0')) {
                prompts.push_back(std::move(prompt));
            }
        } catch (const std::system_error&) {
            // A deleted or unreadable history entry should not prevent opening the prompt.
        }
    }
    return prompts;
}

FilePage Workspace::read(const fs::path& path, std::size_t offset, std::size_t limit) const {
    check_path(path);
    const auto parent = open_directory(root_, path.parent_path(), false);
    File file(::openat(parent.get(), path.filename().c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (file.get() < 0) {
        fail("Open " + path.string());
    }
    struct stat status{};
    if (::fstat(file.get(), &status) < 0) {
        fail("Inspect " + path.string());
    }
    if (!S_ISREG(status.st_mode)) {
        throw std::runtime_error("Read requires a regular file");
    }
    FilePage result{read_at(file.get(), offset, limit), std::nullopt};
    if (offset + result.content.size() < static_cast<std::size_t>(status.st_size)) {
        result.next_offset = offset + result.content.size();
    }
    return result;
}

void Workspace::write(const fs::path& path, std::string_view content) const {
    check_path(path);
    const auto parent = open_directory(root_, path.parent_path(), true);
    const auto temporary = std::format(".my-{}-{}.tmp", timestamp(), ::getpid());
    File file(::openat(parent.get(), temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    if (file.get() < 0) {
        fail("Create temporary file for " + path.string());
    }
    try {
        write_all(file.get(), content);
        if (::renameat(parent.get(), temporary.c_str(), parent.get(), path.filename().c_str()) < 0) {
            fail("Replace " + path.string());
        }
    } catch (...) {
        ::unlinkat(parent.get(), temporary.c_str(), 0);
        throw;
    }
}

void Workspace::append(const fs::path& path, std::string_view content) const {
    check_path(path);
    const auto parent = open_directory(root_, path.parent_path(), true);
    File file(::openat(parent.get(), path.filename().c_str(),
                       O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600));
    if (file.get() < 0) {
        fail("Open for append " + path.string());
    }
    while (::flock(file.get(), LOCK_EX) < 0) {
        if (errno != EINTR) {
            fail("Lock for append " + path.string());
        }
    }
    struct stat status{};
    if (::fstat(file.get(), &status) < 0) {
        fail("Inspect " + path.string());
    }
    if (!S_ISREG(status.st_mode) || status.st_nlink != 1) {
        throw std::runtime_error("Append requires a regular file with a single link");
    }
    try {
        write_all(file.get(), content);
    } catch (...) {
        (void)::ftruncate(file.get(), status.st_size);
        throw;
    }
}

void Workspace::record(std::string_view role, std::string_view message) const {
    const fs::path control = ".work/control";
    const bool thought = role == "thought";
    const auto prefix = std::format("{}-{}{}", timestamp(), role, thought ? '_' : '-');
    const auto suffix = thought ? std::format("_{}.md", ::getpid()) : ".md";
    const auto name_max = ::pathconf((root_ / control).c_str(), _PC_NAME_MAX);
    const std::size_t filename_limit = name_max > 0 ? static_cast<std::size_t>(name_max) : 255;
    if (filename_limit <= prefix.size() + suffix.size()) {
        throw std::runtime_error("Control filename cannot fit the timestamp and role");
    }
    const auto title_limit = std::min<std::size_t>(380, filename_limit - prefix.size() - suffix.size());
    const auto filename = prefix + message_title(message, title_limit) + suffix;
    if (thought || message.ends_with('\n')) {
        write(control / filename, message);
    } else {
        write(control / filename, std::string(message) + '\n');
    }
}

CommandResult Workspace::execute(const std::string& command, std::size_t limit) const {
    const auto log = fs::path(".work/logs") / (timestamp() + "-command.log");
    const auto directory = open_directory(root_, log.parent_path(), false);
    File file(::openat(directory.get(), log.filename().c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    File input(::open("/dev/null", O_RDONLY | O_CLOEXEC));
    if (file.get() < 0 || input.get() < 0) {
        fail("Prepare command input and log");
    }
    const auto stderr_temporary = log.filename().string() + ".stderr.tmp";
    File stderr_file(::openat(directory.get(), stderr_temporary.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    if (stderr_file.get() < 0 || ::unlinkat(directory.get(), stderr_temporary.c_str(), 0) < 0) {
        fail("Prepare command stderr capture");
    }
    const auto shell_header = "$ " + command + "\n";
    write_all(file.get(), shell_header);

    // Normalize CRLF for Bash continuations only in the script passed to the shell.
    auto script = command;
    for (auto pos = script.find("\r\n"); pos != std::string::npos; pos = script.find("\r\n", pos + 1)) {
        script.erase(pos, 1);
    }
    if (needs_command_group(script)) {
        script = "(\n" + script + "\n)";
    }
    throw_if_interrupted();
    const auto child = ::fork();
    if (child < 0) {
        fail("Start command");
    }
    if (child == 0) {
        struct sigaction default_interrupt{};
        default_interrupt.sa_handler = SIG_DFL;
        ::sigemptyset(&default_interrupt.sa_mask);
        if (::dup2(stderr_file.get(), STDERR_FILENO) < 0 || ::dup2(file.get(), STDOUT_FILENO) < 0 ||
            ::dup2(input.get(), STDIN_FILENO) < 0 || ::setpgid(0, 0) < 0 ||
            ::sigaction(SIGINT, &default_interrupt, nullptr) < 0 ||
            ::chdir(root_.c_str()) < 0) {
            constexpr std::string_view error = "Could not start command in the workspace\n";
            (void)::write(STDERR_FILENO, error.data(), error.size());
            ::_exit(125);
        }
        const char* args[]{"bash", "--noprofile", "--norc", "-c", script.c_str(), nullptr};
        ::execv("/bin/bash", const_cast<char* const*>(args));
        ::_exit(126);
    }
    const auto status = wait_for_command(child);
    const auto log_end = ::lseek(file.get(), 0, SEEK_END);
    if (log_end < 0) {
        fail("Measure command log");
    }
    const auto stderr_end = ::lseek(stderr_file.get(), 0, SEEK_END);
    if (stderr_end < 0) {
        fail("Measure command stderr");
    }
    const auto log_size = static_cast<std::size_t>(log_end);
    const auto stdout_size = log_size > shell_header.size() ? log_size - shell_header.size() : 0;
    const auto stderr_size = static_cast<std::size_t>(stderr_end);
    CommandResult result{status, read_at(file.get(), shell_header.size(), std::min(limit, stdout_size)),
                         read_at(stderr_file.get(), 0, std::min(limit, stderr_size)), log, {}, {}};
    if (stdout_size > limit) {
        result.stdout_remainder = CommandRemainder{stdout_size, shell_header.size() + limit};
    }
    if (stderr_size > 0) {
        constexpr std::string_view separator = "\n[stderr]\n";
        write_all(file.get(), separator);
        write_all(file.get(), result.stderr_output);
        if (stderr_size > limit) {
            result.stderr_remainder = CommandRemainder{stderr_size, log_size + separator.size() + limit};
        }
        auto offset = result.stderr_output.size();
        while (offset < stderr_size) {
            const auto chunk = read_at(stderr_file.get(), offset, std::min<std::size_t>(64 * 1024, stderr_size - offset));
            if (chunk.empty()) {
                throw std::runtime_error("Unexpected end of command stderr");
            }
            write_all(file.get(), chunk);
            offset += chunk.size();
        }
    }
    return result;
}

}  // namespace my
