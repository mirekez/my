#include "assistant.hpp"

#include <iostream>
#include <optional>
#include <stdexcept>

#include <unistd.h>

int main(int argc, char* argv[]) {
    try {
        const auto launch_directory = my::fs::current_path();
        const auto codex_home = launch_directory / ".codex";
        auto workspace_path = launch_directory;
        std::optional<std::string> task;
        for (int i = 1; i < argc; ++i) {
            const std::string_view option(argv[i]);
            if (option == "--help") {
                std::cout << "Usage: my [--workspace DIRECTORY] [--once TASK]\n"
                             "Start from the directory containing .codex/auth.json.\n"
                             "In chat, enter /quit or send EOF to exit.\n";
                return 0;
            }
            if (option == "--workspace" && i + 1 < argc) {
                workspace_path = argv[++i];
            } else if (option == "--once" && i + 1 < argc) {
                task = argv[++i];
            } else {
                throw std::runtime_error("Invalid argument. Run my --help for usage");
            }
        }

        const my::Workspace workspace(workspace_path, codex_home);
        const my::Responses infer(codex_home);
        if (task) {
            if (task->find_first_not_of(" \t\r\n") == std::string::npos) {
                throw std::runtime_error("Task must contain text");
            }
            my::run_task(workspace, infer, *task, std::cout, std::cerr);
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
                    my::run_task(workspace, infer, input, std::cout, std::cerr);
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
