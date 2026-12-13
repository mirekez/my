#include "assistant.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <format>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <linux/landlock.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace my {
namespace {

using namespace std::chrono_literals;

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

std::string message_title(std::string_view message, int word_limit) {
    std::istringstream words{std::string(message)};
    std::string title;
    std::string word;
    for (int count = 0; count < word_limit && title.size() < 190 && words >> word; ++count) {
        for (char& c : word) {
            if (c == '/' || c == '\\' || static_cast<unsigned char>(c) < ' ' || c == '\x7f') {
                c = '_';
            }
        }
        if (!title.empty()) {
            title += '-';
        }
        auto end = std::min(190 - title.size(), word.size());
        while (end < word.size() && end > 0 && (static_cast<unsigned char>(word[end]) & 0xc0) == 0x80) {
            --end;
        }
        title.append(word, 0, end);
        if (end < word.size()) {
            break;
        }
    }
    return title.empty() ? "message" : title;
}

constexpr auto read_access = LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR |
                             LANDLOCK_ACCESS_FS_EXECUTE;
constexpr auto write_access = LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_REMOVE_DIR |
                              LANDLOCK_ACCESS_FS_REMOVE_FILE | LANDLOCK_ACCESS_FS_MAKE_DIR |
                              LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_MAKE_SOCK |
                              LANDLOCK_ACCESS_FS_MAKE_FIFO | LANDLOCK_ACCESS_FS_MAKE_SYM |
                              LANDLOCK_ACCESS_FS_REFER | LANDLOCK_ACCESS_FS_TRUNCATE;
constexpr auto handled_access = read_access | write_access | LANDLOCK_ACCESS_FS_MAKE_CHAR |
                                LANDLOCK_ACCESS_FS_MAKE_BLOCK;

void allow(int ruleset, const fs::path& path, __u64 access) {
    File item(::open(path.c_str(), O_PATH | O_CLOEXEC));
    if (item.get() < 0) {
        if (errno == ENOENT) {
            return;
        }
        fail("Open command sandbox path " + path.string());
    }
    struct stat status{};
    if (::fstat(item.get(), &status) < 0) {
        fail("Inspect command sandbox path");
    }
    if (!S_ISDIR(status.st_mode)) {
        access &= LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_READ_FILE |
                  LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_TRUNCATE;
    }
    const landlock_path_beneath_attr rule{access, item.get()};
    if (::syscall(SYS_landlock_add_rule, ruleset, LANDLOCK_RULE_PATH_BENEATH, &rule, 0) < 0) {
        fail("Add command sandbox path " + path.string());
    }
}

File command_rules(const fs::path& root, bool contains_credentials, const fs::path& prefix) {
    if (::syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION) < 3) {
        throw std::runtime_error("Execute requires Linux Landlock ABI 3 (Linux 6.2 or later)");
    }
    landlock_ruleset_attr attributes{};
    attributes.handled_access_fs = handled_access;
    File rules(static_cast<int>(::syscall(SYS_landlock_create_ruleset, &attributes, sizeof(attributes), 0)));
    if (rules.get() < 0) {
        fail("Create command sandbox");
    }
    for (const auto* path : {"/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc/ld.so.cache",
                             "/etc/localtime", "/dev/urandom"}) {
        allow(rules.get(), path, read_access);
    }
    allow(rules.get(), "/dev/null", read_access | LANDLOCK_ACCESS_FS_WRITE_FILE);

    if (!prefix.empty()) {
        for (const auto* subdir : {"bin", "include", "lib", "lib64", "libexec", "share"}) {
            allow(rules.get(), prefix / subdir, read_access);
        }
        for (const auto& item : fs::directory_iterator(prefix)) {
            if (item.is_directory() && item.path().filename().string().contains("-conda-linux-")) {
                allow(rules.get(), item.path(), read_access);
            }
        }
    }

    if (contains_credentials) {
        // Landlock grants are inherited, so grant individual entries when .codex is here.
        for (const auto& item : fs::directory_iterator(root)) {
            if (!reserved(item.path().filename()) && !item.is_symlink() &&
                (item.is_directory() || item.is_regular_file())) {
                const auto access = item.is_directory() ? read_access | write_access : read_access;
                allow(rules.get(), item.path(), access);
            }
        }
    } else {
        allow(rules.get(), root, read_access | write_access);
    }
    return rules;
}

int wait_for_command(pid_t child) {
    const auto deadline = std::chrono::steady_clock::now() + 90s;
    int status = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto result = ::waitpid(child, &status, WNOHANG);
        if (result == child) {
            ::kill(-child, SIGKILL);
            return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        }
        if (result == -1 && errno != EINTR) {
            fail("Wait for command");
        }
        std::this_thread::sleep_for(25ms);
    }
    ::kill(-child, SIGKILL);
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    return 124;
}

}  // namespace

std::string timestamp() {
    using namespace std::chrono;
    const auto now = floor<microseconds>(system_clock::now());
    const auto second = floor<seconds>(now);
    return std::format("{:%Y%m%dT%H%M%S}.{:06}Z", second, (now - second).count());
}

Workspace::Workspace(const fs::path& root, const fs::path& codex_home)
    : root_(fs::canonical(root)), contains_credentials_(root_ == codex_home.parent_path()) {
    const auto credentials = fs::weakly_canonical(codex_home);
    if (fs::is_symlink(fs::symlink_status(codex_home))) {
        throw std::runtime_error("Use a real .codex directory so commands can be kept separate from it");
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
    if (role == "thought") {
        const auto filename = std::format("thought_{}_{}_{}.txt", message_title(message, 10), timestamp(), ::getpid());
        write(control / filename, message);
        return;
    }
    const auto filename = std::format("{}-{}-{}.txt", timestamp(), role, message_title(message, 20));
    write(control / filename, std::string(message) + (message.ends_with('\n') ? "" : "\n"));
}

CommandResult Workspace::execute(const std::string& command) const {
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

    const auto* activated_prefix = std::getenv("CONDA_PREFIX");
    const fs::path prefix = activated_prefix ? fs::canonical(activated_prefix) : fs::path{};
    const auto rules = command_rules(root_, contains_credentials_, prefix);
    const auto system_path = "/usr/bin:/bin";
    std::vector<std::string> environment{
        "PATH=" + (prefix.empty() ? std::string(system_path) : (prefix / "bin").string() + ':' + system_path),
        "TMPDIR=" + (root_ / ".work/logs").string(), "LANG=C.UTF-8",
    };
    for (const auto* key : {"CONDA_PREFIX", "CC", "CXX", "CMAKE_PREFIX_PATH"}) {
        if (const auto* value = std::getenv(key)) {
            environment.push_back(std::string(key) + '=' + value);
        }
    }
    std::vector<char*> envp;
    for (auto& entry : environment) {
        envp.push_back(entry.data());
    }
    envp.push_back(nullptr);

    const auto child = ::fork();
    if (child < 0) {
        fail("Start command");
    }
    if (child == 0) {
        if (::dup2(stderr_file.get(), STDERR_FILENO) < 0 || ::dup2(file.get(), STDOUT_FILENO) < 0 ||
            ::dup2(input.get(), STDIN_FILENO) < 0 || ::setpgid(0, 0) < 0 ||
            ::chdir(root_.c_str()) < 0 || ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0 ||
            ::syscall(SYS_landlock_restrict_self, rules.get(), 0) < 0) {
            constexpr std::string_view error = "Could not start command in the workspace sandbox\n";
            (void)::write(STDERR_FILENO, error.data(), error.size());
            ::_exit(125);
        }
        const char* args[]{"bash", "--noprofile", "--norc", "-c", command.c_str(), nullptr};
        ::execve("/bin/bash", const_cast<char* const*>(args), envp.data());
        ::_exit(126);
    }
    const auto status = wait_for_command(child);
    constexpr std::size_t inline_limit = 8 * 1024;
    auto stdout_output = read_at(file.get(), shell_header.size(), inline_limit + 1);
    auto stderr_output = read_at(stderr_file.get(), 0, inline_limit + 1);
    if (!stderr_output.empty()) {
        if (::lseek(file.get(), 0, SEEK_END) < 0) {
            fail("Append stderr to command log");
        }
        write_all(file.get(), "\n[stderr]\n");
        write_all(file.get(), stderr_output);
    }
    if (stderr_output.size() > inline_limit) {
        auto offset = stderr_output.size();
        while (true) {
            const auto chunk = read_at(stderr_file.get(), offset, 64 * 1024);
            if (chunk.empty()) {
                break;
            }
            write_all(file.get(), chunk);
            offset += chunk.size();
        }
        stderr_output.resize(inline_limit);
    }
    if (stdout_output.size() > inline_limit) {
        stdout_output.clear();
    }
    return {status, std::move(stdout_output), std::move(stderr_output)};
}

}  // namespace my
