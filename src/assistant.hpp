#pragma once

#include <array>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace my {

namespace fs = std::filesystem;

struct Channel {
    std::string_view folder;
    std::string_view marker;
};

inline constexpr std::array work_channels{
    Channel{"control", "CONTROL"}, Channel{"code", "CODE"},
    Channel{"knowledge", "KNOWLEDGE"}, Channel{"logs", "LOGS"},
};

struct FilePage {
    std::string content;
    std::optional<std::size_t> next_offset;
};

inline constexpr std::size_t default_exec_limit = 32 * 1024;

struct CommandRemainder {
    std::size_t total_bytes;
    std::size_t next_log_offset;
};

struct CommandResult {
    int exit_status;
    std::string stdout_output;
    std::string stderr_output;
    fs::path log;
    std::optional<CommandRemainder> stdout_remainder;
    std::optional<CommandRemainder> stderr_remainder;
};

class Workspace {
public:
    Workspace(const fs::path& root, const fs::path& codex_home);

    [[nodiscard]] std::vector<fs::path> inventory(const Channel& channel) const;
    [[nodiscard]] std::vector<fs::path> recent_control_files() const;
    [[nodiscard]] std::vector<std::string> prompt_history() const;
    [[nodiscard]] FilePage read(const fs::path& path, std::size_t offset, std::size_t limit) const;
    void write(const fs::path& path, std::string_view content) const;
    void append(const fs::path& path, std::string_view content) const;
    void record(std::string_view role, std::string_view message) const;
    [[nodiscard]] CommandResult execute(const std::string& command, std::size_t limit = default_exec_limit) const;

private:
    fs::path root_;
};

inline constexpr std::string_view default_model = "gpt-6.3-astra";
inline constexpr std::string_view default_reasoning = "high";

class TransientResponseError : public std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct AuthenticationError : std::runtime_error {
    AuthenticationError(const fs::path& path, fs::file_time_type modified)
        : std::runtime_error("Responses endpoint returned HTTP 401 using " + path.string()),
          auth_path(path), auth_modified(modified) {}
    fs::path auth_path;
    fs::file_time_type auth_modified;
};

[[nodiscard]] std::string timestamp();
[[nodiscard]] std::string response_text(std::string_view payload);

class Responses {
public:
    explicit Responses(fs::path codex_home, std::string_view effort = default_reasoning,
                       std::string_view model = default_model);

    [[nodiscard]] std::string request_body(std::string_view instructions, std::string_view context) const;
    [[nodiscard]] std::string operator()(std::string_view instructions, std::string_view context) const;

private:
    fs::path codex_home_;
    std::string effort_;
    std::string model_;
};

using Inference = std::function<std::string(std::string_view, std::string_view)>;
using LoginRecovery = std::function<void(const AuthenticationError&)>;

void run_task(const Workspace& workspace, const Inference& infer, const std::string& task,
              std::ostream& output, std::ostream& errors, bool verbose = false,
              const LoginRecovery& recover_login = {});

}  // namespace my
