#include "assistant.hpp"
#include "interrupt.hpp"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <format>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>

#include <poll.h>
#include <readline/history.h>
#include <readline/readline.h>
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

void enable_workspace_ssh(const my::fs::path& workspace, int argc, char* argv[]) {
    if (std::getenv("MY_SSH_CHECKED")) {
        ::unsetenv("MY_SSH_CHECKED");
        return;
    }
    if (!my::fs::exists(workspace / ".git") || ::access("/usr/bin/ssh-agent", X_OK) != 0 ||
        ::access("/usr/bin/ssh-add", X_OK) != 0) {
        return;
    }

    constexpr auto launcher = R"sh(
workspace=$1
shift
export MY_SSH_CHECKED=1
has_ssh_remote() {
    /usr/bin/git -C "$workspace" config --local --get-regexp '^remote\..*\.url$' 2>/dev/null |
    (
        while read -r name url; do
            case "$url" in
                ssh://*|git+ssh://*|ssh+git://*) exit 0 ;;
                *://*|*::*) continue ;;
            esac
            case "${url%%:*}" in
                ''|*/*|"$url") ;;
                *) exit 0 ;;
            esac
        done
        exit 1
    )
}
if has_ssh_remote && ! /usr/bin/ssh-add -l >/dev/null 2>&1; then
    # Reserve a random pathname in sticky /tmp. ssh-agent binds it and removes it on exit.
    if socket=$(/usr/bin/mktemp /tmp/my-ssh-agent.XXXXXXXXXX) && /usr/bin/rm -- "$socket"; then
        exec /usr/bin/ssh-agent -a "$socket" /bin/sh -c '
            /usr/bin/ssh-add -q || printf "%s\n" "my: Could not load a default SSH key into the session agent." >&2
            exec "$@"
        ' my-ssh-agent "$@"
    fi
fi
exec "$@"
)sh";

    const auto executable = my::fs::read_symlink("/proc/self/exe");
    std::vector<const char*> arguments{"sh", "-c", launcher, "my-ssh-launcher", workspace.c_str(), executable.c_str()};
    arguments.insert(arguments.end(), argv + 1, argv + argc);
    arguments.push_back(nullptr);
    ::execv("/bin/sh", const_cast<char* const*>(arguments.data()));
    throw std::system_error(errno, std::generic_category(), "Start SSH session launcher");
}

int stop_editor_if_interrupted() {
    if (my::interrupt_pending()) {
        rl_replace_line("", 1);
        rl_done = 1;
    }
    return 0;
}

int interrupt_editor(int, int) {
    std::raise(SIGINT);
    return stop_editor_if_interrupted();
}

struct PromptInput {
    std::unique_ptr<char, decltype(&std::free)> line{nullptr, std::free};
    bool complete = false;
};

PromptInput* active_prompt = nullptr;

void finish_prompt(char* line) {
    active_prompt->line.reset(line);
    active_prompt->complete = true;
    rl_callback_handler_remove();
}

int insert_line_break(int, int) {
    rl_insert_text("\n");
    return 0;
}

void configure_prompt(const my::Workspace& workspace) {
    rl_readline_name = "my";
    rl_catch_signals = 0;
    rl_initialize();
    rl_signal_event_hook = stop_editor_if_interrupted;
    using_history();
    for (const auto& prompt : workspace.prompt_history()) {
        add_history(prompt.c_str());
    }

    rl_bind_key('\r', insert_line_break);
    rl_bind_key('\n', insert_line_break);
    for (const auto* sequence : {"\x1b[13u", "\x1b[13;1u"}) {
        rl_bind_keyseq(sequence, insert_line_break);
    }
    // Konsole's legacy keymap can report Shift+Enter as application keypad Enter.
    for (const auto* sequence : {"\x1b[13;2u", "\x1b[27;2;13~", "\x1b[13;2~", "\x1bOM",
                                 "\x1b\r", "\x1b\n", "\x1b[13;3u", "\x1b[27;3;13~"}) {
        rl_bind_keyseq(sequence, rl_newline);
    }
    // Enhanced terminal modes encode Ctrl-letter keys that Readline normally receives as control bytes.
    for (int key = 'a'; key <= 'z'; ++key) {
        const auto csi_u = std::format("\x1b[{};5u", key);
        const auto xterm = std::format("\x1b[27;5;{}~", key);
        if (key == 'c') {
            rl_bind_keyseq(csi_u.c_str(), interrupt_editor);
            rl_bind_keyseq(xterm.c_str(), interrupt_editor);
        } else {
            const char legacy[]{static_cast<char>(key - 'a' + 1), '\0'};
            rl_macro_bind(csi_u.c_str(), legacy, rl_get_keymap());
            rl_macro_bind(xterm.c_str(), legacy, rl_get_keymap());
        }
    }
}

std::optional<std::string> read_prompt(bool terminal) {
    if (!terminal) {
        std::string line;
        if (std::getline(std::cin, line)) {
            return line;
        }
        return std::nullopt;
    }

    const bool keyboard_modes = ::isatty(STDOUT_FILENO);
    if (keyboard_modes) {
        std::cout << "\x1b[>1u\x1b[>4;2m" << std::flush;
    }

    PromptInput input;
    active_prompt = &input;
    rl_callback_handler_install("my> ", finish_prompt);
    pollfd descriptor{STDIN_FILENO, POLLIN, 0};
    int poll_error = 0;
    while (!input.complete && !my::interrupt_pending()) {
        const auto ready = ::poll(&descriptor, 1, 100);
        if (ready > 0 && !my::interrupt_pending()) {
            rl_callback_read_char();
        } else if (ready < 0 && errno != EINTR) {
            poll_error = errno;
            break;
        }
    }
    if (!input.complete) {
        rl_replace_line("", 1);
        rl_callback_handler_remove();
    }
    active_prompt = nullptr;
    if (keyboard_modes) {
        std::cout << "\x1b[>4m\x1b[<u" << std::flush;
    }
    if (poll_error) {
        throw std::system_error(poll_error, std::generic_category(), "Read terminal input");
    }
    if (input.line) {
        return std::string(input.line.get());
    }
    return std::nullopt;
}

void wait_for_login(const my::AuthenticationError& error) {
    std::cerr << "my: " << error.what() << "\nTask paused. Retrying when Codex updates the shared login. "
                 "Press Enter to retry now or Ctrl+C to cancel.\n" << std::flush;
    pollfd input{STDIN_FILENO, POLLIN, 0};
    for (;;) {
        my::throw_if_interrupted();
        std::error_code ec;
        const auto current = my::fs::last_write_time(error.auth_path, ec);
        if (!ec && current != error.auth_modified) {
            return;
        }
        const auto ready = ::poll(&input, 1, 250);
        my::throw_if_interrupted();
        if (ready < 0 && errno != EINTR) {
            throw std::system_error(errno, std::generic_category(), "Wait for login");
        }
        if (ready > 0) {
            std::string line;
            if (std::getline(std::cin, line) && line.empty()) {
                return;
            }
            my::throw_if_interrupted();
            throw std::runtime_error("Task cancelled");
        }
    }
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        const auto launch_directory = my::fs::current_path();
        auto workspace_path = launch_directory;
        auto model = my::default_model;
        auto reasoning = my::default_reasoning;
        std::optional<std::string> task;
        bool verbose = false;
        for (int i = 1; i < argc; ++i) {
            const std::string_view option(argv[i]);
            if (option == "--help") {
                std::cout << "Usage: my [--workspace DIRECTORY] [--once TASK] [--model NAME] [--reasoning LEVEL] [--verbose]\n"
                          << "--model selects the model for this session (default " << my::default_model << ").\n"
                          << "--reasoning sets model effort to low, medium, high, xhigh or max (default "
                          << my::default_reasoning << ").\n"
                             "--verbose appends model requests and replies to .work/.verbose in the workspace.\n"
                             "Credentials are loaded from the nearest .codex/auth.json in the current directory or its parents.\n"
                             "In chat, Enter inserts a newline. Shift+Enter or Alt+Enter submits the prompt.\n"
                             "Use Up/Down to recall workspace prompts and Ctrl+R to search them.\n"
                             "Use Ctrl+C to cancel work, or press it twice within two seconds to exit.\n"
                             "To quit, submit /quit or send EOF.\n";
                return 0;
            }
            if (option == "--workspace" && i + 1 < argc) {
                workspace_path = argv[++i];
            } else if (option == "--once" && i + 1 < argc) {
                task = argv[++i];
            } else if (option == "--model") {
                model = i + 1 < argc ? argv[++i] : "";
            } else if (option == "--reasoning") {
                reasoning = i + 1 < argc ? argv[++i] : "";
            } else if (option == "--verbose") {
                verbose = true;
            } else {
                throw std::runtime_error("Invalid argument. Run my --help for usage");
            }
        }

        if (task && task->find_first_not_of(" \t\r\n") == std::string::npos) {
            throw std::runtime_error("Task must contain text");
        }
        const auto codex_home = codex_home_for(launch_directory);
        const my::Responses infer(codex_home, reasoning, model);
        const my::Workspace workspace(workspace_path, codex_home);
        enable_workspace_ssh(workspace_path, argc, argv);
        my::install_interrupt_handler();
        if (task) {
            my::run_task(workspace, infer, *task, std::cout, std::cerr, verbose);
            return 0;
        }

        const bool terminal = ::isatty(STDIN_FILENO);
        my::LoginRecovery recover_login;
        if (terminal) {
            configure_prompt(workspace);
            recover_login = wait_for_login;
        }
        for (;;) {
            try {
                my::throw_if_interrupted();
                const auto input = read_prompt(terminal);
                my::throw_if_interrupted();
                if (!input || *input == "/quit") {
                    break;
                }
                if (input->find_first_not_of(" \t\r\n") != std::string::npos) {
                    if (terminal) {
                        add_history(input->c_str());
                    }
                    my::run_task(workspace, infer, *input, std::cout, std::cerr, verbose, recover_login);
                }
            } catch (const my::Interrupted&) {
                if (my::take_interrupt() == my::Interrupt::exit) {
                    return 128 + SIGINT;
                }
                std::cin.clear();
                std::cerr << "\nInterrupted. Press Ctrl+C again within two seconds to exit.\n";
            } catch (const std::exception& error) {
                std::cerr << "my: " << error.what() << '\n';
            }
        }
    } catch (const my::Interrupted&) {
        std::cerr << "Interrupted.\n";
        return 128 + SIGINT;
    } catch (const std::exception& error) {
        std::cerr << "my: " << error.what() << '\n';
        return 1;
    }
}
