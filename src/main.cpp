#include "assistant.hpp"

#include <iostream>
#include <optional>
#include <stdexcept>

#include <unistd.h>

namespace {

my::fs::path codex_home_for(const my::fs::path& launch_directory) {
    for (auto directory = launch_directory;; directory = directory.parent_path()) {
        const auto candidate = directory / ".codex";
        if (my::fs::exists(candidate / "auth.json")) {
            return candidate;
        }
        if (directory == directory.root_path()) {
            return launch_directory / ".codex";
        }
    }
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        const auto launch_directory = my::fs::current_path();
        auto workspace_path = launch_directory;
        std::optional<std::string> task;
        bool verbose = false;
        for (int i = 1; i < argc; ++i) {
            const std::string_view option(argv[i]);
            if (option == "--help") {
                std::cout << "Usage: my [--workspace DIRECTORY] [--once TASK] [--verbose]\n"
                             "--verbose appends model requests and replies to .verbose in the workspace.\n"
                             "Credentials are loaded from the nearest .codex/auth.json in the current directory or its parents.\n"
                             "In chat, enter /quit or send EOF to exit.\n";
                return 0;
            }
            if (option == "--workspace" && i + 1 < argc) {
                workspace_path = argv[++i];
            } else if (option == "--once" && i + 1 < argc) {
                task = argv[++i];
            } else if (option == "--verbose") {
                verbose = true;
            } else {
                throw std::runtime_error("Invalid argument. Run my --help for usage");
            }
        }

        const auto codex_home = codex_home_for(launch_directory);
        const my::Workspace workspace(workspace_path, codex_home);
        const my::Responses infer(codex_home);
        if (task) {
            if (task->find_first_not_of(" \t\r\n") == std::string::npos) {
                throw std::runtime_error("Task must contain text");
            }
            my::run_task(workspace, infer, *task, std::cout, std::cerr, verbose);
            return 0;
        }

        for (std::string input;;) {
            if (::isatty(STDIN_FILENO)) {
                std::cout << "my> " << std::flush;
            }
            if (!std::getline(std::cin, input) || input == "/quit") {
                break;
            }
            if (input.find_first_not_of(" \t\r\n") != std::string::npos) {
                try {
                    my::run_task(workspace, infer, input, std::cout, std::cerr, verbose);
                } catch (const std::exception& error) {
                    std::cerr << "my: " << error.what() << '\n';
                }
            }
        }
    } catch (const std::exception& error) {
        std::cerr << "my: " << error.what() << '\n';
        return 1;
    }
}
