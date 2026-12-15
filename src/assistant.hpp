#pragma once

#include <array>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <optional>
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

struct CommandResult {
    int exit_status;
    std::string stdout_output;
    std::string stderr_output;
};

class Workspace {
public:
    Workspace(const fs::path& root, const fs::path& codex_home);

    [[nodiscard]] std::vector<fs::path> inventory(const Channel& channel) const;
    [[nodiscard]] std::vector<std::string> prompt_history() const;
    [[nodiscard]] FilePage read(const fs::path& path, std::size_t offset, std::size_t limit) const;
    void write(const fs::path& path, std::string_view content) const;
    void append(const fs::path& path, std::string_view content) const;
    void record(std::string_view role, std::string_view message) const;
    [[nodiscard]] CommandResult execute(const std::string& command) const;

private:
    fs::path root_;
};

inline constexpr std::string_view model = "gpt-6.2-sol";

[[nodiscard]] std::string timestamp();
[[nodiscard]] std::string response_text(std::string_view payload);

class Responses {
public:
    explicit Responses(fs::path codex_home);

    [[nodiscard]] std::string operator()(std::string_view instructions, std::string_view context) const;

private:
    fs::path codex_home_;
};

using Inference = std::function<std::string(std::string_view, std::string_view)>;

void run_task(const Workspace& workspace, const Inference& infer, const std::string& task,
              std::ostream& output, std::ostream& errors, bool verbose = false);

}  // namespace my
