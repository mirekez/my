#include "assistant.hpp"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace {

void check(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

class TestDirectory {
public:
    TestDirectory() {
        auto pattern = (my::fs::temp_directory_path() / "my-test-XXXXXX").string();
        const auto* directory = ::mkdtemp(pattern.data());
        check(directory != nullptr, "Could not create test directory");
        path = directory;
    }

    ~TestDirectory() {
        std::error_code error;
        my::fs::remove_all(path, error);
    }

    my::fs::path path;
};

void check_responses() {
    const auto response = R"({"status":"completed","output":[{"type":"reasoning"},{"type":"message","content":[{"type":"output_text","text":"first"},{"type":"output_text","text":" second"}]}]})";
    check(my::response_text(response) == "first second", "JSON response text was lost");
    const auto stream = "event: response.output_text.delta\r\n"
                        "data: {\"type\":\"response.output_text.delta\",\"delta\":\"partial\"}\r\n\r\n"
                        "event: response.completed\r\n"
                        "data: {\"type\":\"response.completed\",\r\n"
                        "data: \"response\":" + std::string(response) + "}\r\n\r\n";
    check(my::response_text(stream) == "first second", "SSE completed text was lost or duplicated");
    bool rejected = false;
    try {
        (void)my::response_text("data: {\"type\":\"response.output_text.delta\",\"delta\":\"partial\"}\n\n");
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    check(rejected, "A disconnected stream must not execute a partial answer");
}

void check_action_loop() {
    const TestDirectory directory;
    const auto codex = directory.path / ".codex";
    my::fs::create_directory(codex);
    std::ofstream(codex / "auth.json") << "test credential";
    const my::Workspace workspace(directory.path, codex);
    constexpr auto previous_task = "Previous task content that must stay out of the next request";
    workspace.record("user", previous_task);
    for (int i = 0; i <= 100; ++i) {
        workspace.write(".work/knowledge/" + std::to_string(i) + "-note.txt", "File contents stay local");
    }
    check(workspace.inventory(my::work_channels[2]).size() == 100, "Inventory must cap each channel at 100 files");

    std::vector<std::string> requests;
    std::vector<std::chrono::steady_clock::time_point> request_times;
    std::string instructions;
    const std::vector<std::string> replies{
        R"(<<<WRITE BEGIN "not-created.txt">>>hello<<<WRITE END>>>
<<<YIELD>>>
<<<SAY BEGIN>>>Bad order<<<SAY END>>>)",
        R"(<<<WRITE BEGIN "overflow-not-created.txt">>>hello<<<WRITE END>>>
<<<READ BEGIN ".work/code/example.txt" size="32768" page=")" +
            std::to_string(std::numeric_limits<std::size_t>::max()) + "\">>>",
        R"(<<<WRITE BEGIN ".work/code/example.txt">>>
hello
\\\<<<WRITE END>>>
\\\<<<<WRITE END>>>
<<<WRITE END>>>
<<<APPEND BEGIN ".work/code/example.txt">>>tail<<<APPEND END>>>
<<<APPEND BEGIN ".work/code/file with spaces.txt">>>new file<<<APPEND END>>>
<<<CODE BEGIN "example.txt">>>
<<<CODE BEGIN>>>
".work/code/file with spaces.txt"
<<<CODE END>>>
<<<READ BEGIN ".work/code/example.txt" offset=1 limit=2>>>
<<<READ BEGIN ".work/code/example.txt" size="2" page="1" offset="1">>>
<<<READ BEGIN ".work/code/file with spaces.txt" offset="3" page="1" size="3">>>
<<<READ BEGIN ".work/code/file with spaces.txt" size="3" page="0">>>
<<<READ BEGIN ".codex/auth.json">>>
<<<EXEC BEGIN "test -f .work/code/example.txt && ! cat .codex/auth.json 2>/dev/null && printf 'shell-ok\n' && printf '%s\n' 'warning \"quoted\" \\path' 'second line' >&2">>>
<<<EXEC BEGIN "printf '%09000d' 0; exit 7">>><<<EXEC END>>>
<<<EXEC BEGIN "printf 'saved output\n' > .work/logs/redirected-output.txt; printf '%9000s' '' >&2; printf 'stderr tail\n' >&2; printf 'stdout small'; exit 3">>>
<<<THOUGHT BEGIN>>>
Inspect file reads and command status
then choose next step later
<<<THOUGHT END>>>)",
        R"(<<<THOUGHT BEGIN>>>Final note without newline<<<THOUGHT END>>>
<<<THOUGHT BEGIN>>>Final note without newline<<<THOUGHT END>>>
<<<SAY BEGIN>>>Done with tests<<<SAY END>>><<<YIELD>>>
)",
        "<<<YIELD>>>",
    };
    const my::Inference fake = [&](std::string_view prompt, std::string_view context) {
        request_times.push_back(std::chrono::steady_clock::now());
        instructions = prompt;
        check(prompt.contains(".work/code") && prompt.contains("<<<APPEND BEGIN"), "Missing persistent prompt");
        check(prompt.contains("<<<THOUGHT BEGIN>>>") && prompt.contains("<<<THOUGHT END>>>"),
              "The persistent prompt must specify both thought markers");
        check(prompt.ends_with("\n<<<==================================>>>"), "The predefined prompt must supply the start marker");
        check(context.starts_with("UTC filename prefix: "), "The request context must begin directly with its data");
        check(!context.contains(previous_task), "Old task text leaked into the request");
        check(!context.contains("File contents stay local"), "Inventory included unrequested file contents");
        check(context.contains("<<<CONTROL BEGIN>>>\n") && context.contains("<<<LOGS END>>>"), "Missing file inventories");
        requests.emplace_back(context);
        return replies.at(requests.size() - 1);
    };
    std::ostringstream output, errors;
    my::run_task(workspace, fake, "Current calculator request with <<<YIELD>>> as text", output, errors, true);
    check(requests.size() == 4, "Loop must retry invalid batches and stop on yield");
    for (std::size_t i = 1; i < request_times.size(); ++i) {
        check(request_times[i] - request_times[i - 1] >= std::chrono::seconds{1},
              "An automatic request needs a one-second pause");
    }
    std::string transcript;
    for (std::size_t i = 0; i < requests.size(); ++i) {
        transcript += "//////////////////// REQ:\n" + instructions + '\n' + requests[i];
        transcript += "//////////////////// RESP:\n" + replies[i];
        if (!transcript.ends_with('\n')) {
            transcript += '\n';
        }
    }
    check(workspace.read(".verbose", 0, 64 * 1024).content == transcript,
          "Verbose log must contain complete requests and replies, including the protocol retry");
    check(!my::fs::exists(directory.path / "not-created.txt"), "Malformed batch performed an action");
    check(!my::fs::exists(directory.path / "overflow-not-created.txt"), "An overflowing READ performed an action");
    check(requests[0].contains(R"(with \\\<<<YIELD>>> as text)"), "Chat text did not escape markers");
    check(requests[1].contains("Reply format error"), "Protocol retry needs an explanation");
    check(requests[2].contains("READ page and offset exceed the supported byte range"), "READ must reject offset overflow");
    const auto& results = requests[3];
    check(results.contains("<<<THOUGHT BEGIN>>>\nInspect file reads and command status\n"
                           "then choose next step later\n<<<THOUGHT END>>>"),
          "Missing next intro");
    check(workspace.read(".work/code/example.txt", 0, 4096).content ==
          "hello\n<<<WRITE END>>>\n<<<<WRITE END>>>\ntail", "Write or append changed file bytes");
    check(results.contains(R"(<<<READ BEGIN ".work/code/example.txt">>>
hello
\\\<<<WRITE END>>>
\\\<<<<WRITE END>>>
tail<<<READ END>>>)"), "Read lost the file or marker escaping");
    check(results.contains("<<<READ BEGIN \".work/code/file with spaces.txt\">>>\nnew file<<<READ END>>>"),
          "Channel read or append to a new path failed");
    check(results.contains("el<<<READ END>>>") && results.contains(R"(size="2" offset="3")"),
          "The legacy byte range must advise the next offset and preserve the page size");
    check(results.contains("<<<READ BEGIN \".work/code/example.txt\">>>\nlo<<<READ END>>>") &&
          results.contains(R"(size="2" offset="5")"), "READ must combine the page, size, and byte offset");
    check(results.contains("<<<READ BEGIN \".work/code/file with spaces.txt\">>>\nle<<<READ END>>>"),
          "READ must stop at EOF on the last page");
    check(results.contains("<<<READ BEGIN \".work/code/file with spaces.txt\">>>\nnew<<<READ END>>>"),
          "READ page zero must start at the beginning by default");
    check(results.contains("<<<READ BEGIN \".codex/auth.json\">>>\nAction failed:") && !results.contains("test credential"),
          "Read allowed credentials into model context");
    check(results.contains(R"(=>"0", stderr="warning \"quoted\" \\path\nsecond line\n">>>
shell-ok
<<<EXEC END>>>)"), "The result must put escaped stderr in the header and only stdout in the body");
    check(results.contains(R"(<<<EXEC BEGIN "printf '%09000d' 0; exit 7"=>"7", stderr="">>>
<<<EXEC END>>>)"), "Large stdout must leave an empty body with the exit code and stderr in the header");
    check(results.contains("=>\"3\", stderr=\"" + std::string(8192, ' ') + "\">>>\nstdout small<<<EXEC END>>>"),
          "Large stderr must leave stdout inline without labels or an added newline");
    check(workspace.read(".work/logs/redirected-output.txt", 0, 4096).content == "saved output\n",
          "Shell redirects must still write to the file named in the command");
    const auto logs = workspace.inventory(my::work_channels[3]);
    check(logs.size() == 4, "Each command must retain one log alongside redirected output");
    bool logged_full_stdout = false;
    bool logged_full_stderr = false;
    for (const auto& log : logs) {
        const auto content = workspace.read(log, 0, 16 * 1024).content;
        if (content.contains(std::string(9000, '0'))) {
            logged_full_stdout = true;
        }
        if (content.contains("stdout small\n[stderr]\n" + std::string(9000, ' ') + "stderr tail\n")) {
            logged_full_stderr = true;
        }
    }
    check(logged_full_stdout, "The command log must retain stdout past the inline limit");
    check(logged_full_stderr, "The command log must retain stderr past the inline limit");
    check(output.str() == "Done with tests\n", "Say did not echo to the user");
    const auto control = workspace.inventory(my::work_channels[0]);
    check(control.size() == 6, "Each user message, say, and thought must have its own file");
    int continuation_notes = 0;
    int final_notes = 0;
    for (const auto& path : control) {
        const auto filename = path.filename().string();
        if (filename.starts_with("thought_Inspect-file-reads-and-command-status-then-choose-next-step_")) {
            check(workspace.read(path, 0, 4096).content ==
                      "Inspect file reads and command status\nthen choose next step later\n",
                  "Thought file lost part of its multiline body");
            ++continuation_notes;
        } else if (filename.starts_with("thought_Final-note-without-newline_")) {
            check(workspace.read(path, 0, 4096).content == "Final note without newline",
                  "Thought file changed its body");
            ++final_notes;
        }
    }
    check(continuation_notes == 1 && final_notes == 2, "Thought files need distinct names with the first ten words");

    my::run_task(workspace, fake, "New task", output, errors);
    check(workspace.read(".verbose", 0, 64 * 1024).content == transcript,
          "Running without verbose must leave the transcript alone");
    check(requests.back().contains("<<<CHAT BEGIN>>>\nNew task<<<CHAT END>>>") &&
          !requests.back().contains("<<<THOUGHT BEGIN>>>") && !requests.back().contains("<<<EXEC BEGIN"),
          "New task inherited the prior loop context");
}

}  // namespace

int main() {
    try {
        check_responses();
        check_action_loop();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
