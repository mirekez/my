#include "assistant.hpp"

#include <cstdlib>
#include <fstream>
#include <iostream>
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
    const std::vector<std::string> replies{
        R"(<<<WRITE BEGIN "not-created.txt">>>hello<<<WRITE END>>>
<<<YIELD>>>
<<<SAY BEGIN>>>Bad order<<<SAY END>>>)",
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
<<<READ BEGIN ".codex/auth.json">>>
<<<EXEC BEGIN "test -f .work/code/example.txt && ! cat .codex/auth.json && printf \"%s\n\" \"shell-ok\"">>>
<<<EXEC BEGIN "printf '%09000d' 0; exit 7">>><<<EXEC END>>>
<<<THOUGHT BEGIN>>>
Inspect file reads and command status
<<<THOUGHT END>>>)",
        R"(<<<SAY BEGIN>>>Done with tests<<<SAY END>>><<<YIELD>>>)",
        "<<<YIELD>>>",
    };
    const my::Inference fake = [&](std::string_view prompt, std::string_view context) {
        check(prompt.contains(".work/code") && prompt.contains("<<<APPEND BEGIN"), "Missing persistent prompt");
        check(context.starts_with("<<<==================================>>>\n"), "Missing context start marker");
        check(!context.contains(previous_task), "Old task text leaked into the request");
        check(!context.contains("File contents stay local"), "Inventory included unrequested file contents");
        check(context.contains("<<<CONTROL BEGIN>>>\n") && context.contains("<<<LOGS END>>>"), "Missing file inventories");
        requests.emplace_back(context);
        return replies.at(requests.size() - 1);
    };
    std::ostringstream output, errors;
    my::run_task(workspace, fake, "Current calculator request with <<<YIELD>>> as text", output, errors);
    check(requests.size() == 3, "Loop must retry invalid batches and stop on yield");
    check(!my::fs::exists(directory.path / "not-created.txt"), "Malformed batch performed an action");
    check(requests[0].contains(R"(with \\\<<<YIELD>>> as text)"), "Chat text did not escape markers");
    check(requests[1].contains("Reply format error"), "Protocol retry needs an explanation");
    const auto& results = requests[2];
    check(results.contains("<<<THOUGHTS BEGIN>>>\nInspect file reads and command status\n<<<THOUGHTS END>>>"),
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
    check(results.contains("el<<<READ END>>>") && results.contains("offset=3"), "Read did not page by byte offset");
    check(results.contains("<<<READ BEGIN \".codex/auth.json\">>>\nAction failed:") && !results.contains("test credential"),
          "Read allowed credentials into model context");
    check(results.contains(R"(<<<EXEC BEGIN "test -f .work/code/example.txt && ! cat .codex/auth.json && printf \"%s\\n\" \"shell-ok\""=>"0">>>)") &&
          results.contains("shell-ok\n<<<EXEC END>>>"),
          "Shell command failed, lost its output, or accessed the credential directory");
    check(results.contains(R"(<<<EXEC BEGIN "printf '%09000d' 0; exit 7"=>"7">>>)"),
          "The command's nonzero exit code was not included in its opening marker");
    check(results.contains("Output is in the log.") && !results.contains(std::string(100, '0')),
          "Large shell output must remain in the log");
    check(workspace.inventory(my::work_channels[3]).size() == 2, "Both commands must log output");
    check(output.str() == "Done with tests\n", "Say did not echo to the user");
    check(workspace.inventory(my::work_channels[0]).size() == 3, "Both sides of the chat must be recorded");

    my::run_task(workspace, fake, "New task", output, errors);
    check(requests.back().contains("<<<CHAT BEGIN>>>\nNew task<<<CHAT END>>>") &&
          !requests.back().contains("<<<THOUGHTS BEGIN>>>") && !requests.back().contains("<<<EXEC BEGIN"),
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
