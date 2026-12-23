#include "assistant.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iostream>
#include <limits>
#include <regex>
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

void check_request_options() {
    const my::Responses defaults(".");
    check(defaults.request_body("intro", "task").contains(R"("model":"gpt-6.3-astra")"),
          "Expected gpt-6.3-astra by default");
    const my::Responses selected(".", "high", "gpt-6.2-sol");
    for (const auto task : {"first task", "follow-up"}) {
        const auto body = selected.request_body("intro", task);
        check(body.contains(R"("model":"gpt-6.2-sol")") && body.contains(R"("reasoning":{"effort":"high"})"),
              "Each request must use the selected model and reasoning effort");
    }
    for (const auto invalid : {"", "--verbose", "two words"}) {
        try {
            (void)my::Responses(".", "medium", invalid);
            throw std::runtime_error("Accepted an invalid model name");
        } catch (const std::invalid_argument&) {
        }
    }
    check(defaults.request_body("intro", "task").contains(R"("reasoning":{"effort":"high"})"),
          "Expected high reasoning by default");
    for (const auto level : {"low", "medium", "high", "xhigh", "max"}) {
        const my::Responses responses(".", level);
        const auto body = responses.request_body("intro", "task");
        check(body.contains(std::string(R"("reasoning":{"effort":")") + level + R"("})") &&
              body.contains(R"("instructions":"intro")") && body.contains(R"("content":"task")"),
              "Reasoning effort must be a request option and leave the prompt unchanged");
    }
    for (const auto invalid : {"", "none", "unknown"}) {
        try {
            (void)my::Responses(".", invalid);
            throw std::runtime_error("Accepted an unsupported reasoning effort");
        } catch (const std::invalid_argument&) {
        }
    }
}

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

void check_response_retries() {
    const TestDirectory directory;
    const my::Workspace workspace(directory.path, directory.path / ".codex");
    std::ostringstream output, errors;
    std::string failed_request;
    int calls = 0;
    const my::Inference infer = [&](std::string_view, std::string_view request) -> std::string {
        switch (++calls) {
        case 1:
            return R"(<<<APPEND BEGIN "steps.txt">>>once<<<APPEND END>>>)";
        case 2:
            failed_request = request;
            return my::response_text(R"(data: {"type":"response.output_text.delta","delta":"<<<SAY BEGIN>>>partial<<<SAY END>>>"})");
        case 3:
            check(request == failed_request, "Network retry changed the model input");
            return "<<<SAY BEGIN>>>complete<<<SAY END>>><<<YIELD>>>";
        default:
            throw std::runtime_error("Unexpected model call");
        }
    };
    my::run_task(workspace, infer, "Retry disconnected stream", output, errors, true);
    check(calls == 3 && errors.str().contains("attempt 2/3"), "A disconnected stream must trigger a retry");
    check(workspace.read("steps.txt", 0, 100).content == "once", "Retry repeated a completed action");
    check(output.str().ends_with("complete\n") && !output.str().contains("partial"),
          "A failed stream leaked into the completed reply");
    const auto log = workspace.read(".work/.verbose", 0, 256 * 1024).content;
    check(log.find(failed_request) != std::string::npos && log.find(failed_request) != log.rfind(failed_request),
          "Verbose logging must include the repeated request");
}

void check_login_recovery() {
    const TestDirectory directory;
    const my::Workspace workspace(directory.path, directory.path / ".codex");
    std::ostringstream output, errors;
    int calls = 0;
    int prompts = 0;
    std::string pending;
    const my::Inference infer = [&](std::string_view, std::string_view request) -> std::string {
        switch (++calls) {
        case 1:
            return R"(<<<APPEND BEGIN "steps.txt">>>once<<<APPEND END>>>)";
        case 2:
            pending = request;
            throw my::AuthenticationError("auth.json", {});
        case 3:
            check(prompts == 0 && request == pending, "First 401 must retry automatically with the same input");
            throw my::AuthenticationError("auth.json", {});
        case 4:
            check(prompts == 1 && request == pending, "Login recovery must resume the pending request");
            return "<<<SAY BEGIN>>>resumed<<<SAY END>>><<<YIELD>>>";
        default:
            throw std::runtime_error("Unexpected model call");
        }
    };
    my::run_task(workspace, infer, "Resume after login", output, errors, true,
                 [&](const my::AuthenticationError&) { ++prompts; });
    check(calls == 4 && errors.str().contains("Reloading") && output.str().ends_with("resumed\n"),
          "Login recovery failed to resume the task");
    check(workspace.read("steps.txt", 0, 100).content == "once" && workspace.prompt_history().size() == 1,
          "Login recovery repeated a completed action or user message");
    int denied = 0;
    const my::Inference reject = [&](std::string_view, std::string_view) -> std::string {
        ++denied;
        throw my::AuthenticationError("auth.json", {});
    };
    try {
        my::run_task(workspace, reject, "Noninteractive", output, errors);
        throw std::runtime_error("Authentication failure was swallowed");
    } catch (const my::AuthenticationError&) {
        check(denied == 2, "Noninteractive requests should reload the shared login only once");
    }
}

void check_write_recovery() {
    const TestDirectory directory;
    const my::Workspace workspace(directory.path, directory.path / ".codex");
    const std::vector<std::string> replies{
        "<<<WRITE BEGIN \"invalid.txt\">>>bad\n>>> <<<YIELD>>>",
        "<<<WRITE BEGIN \"invalid.txt\">>>bad\n>>>\n\n<<<YIELD>>>",
        R"(<<<WRITE BEGIN "adjacent.txt">>>
one
>>><<<WRITE BEGIN "newline.txt">>>
two
>>>
<<<WRITE BEGIN "literal.txt">>>
>>>
more text
>>>
<<<WRITE END>>>
<<<WRITE BEGIN "final.txt">>>
three
>>>)",
        "<<<YIELD>>>",
    };
    std::size_t step = 0;
    const my::Inference fake = [&](std::string_view, std::string_view context) {
        if (step == 1 || step == 2) {
            check(context.contains("Reply format error: Missing") && !my::fs::exists(directory.path / "invalid.txt"),
                  "Whitespace other than a single newline must not close a WRITE");
        }
        return replies.at(step++);
    };
    std::ostringstream output, errors;
    my::run_task(workspace, fake, "Recover WRITE terminators", output, errors);
    check(step == replies.size() && errors.str().empty(), "WRITE recovery failed");
    check(workspace.read("adjacent.txt", 0, 100).content == "one\n" &&
          workspace.read("newline.txt", 0, 100).content == "two\n" &&
          workspace.read("final.txt", 0, 100).content == "three\n",
          "Bare WRITE terminators must preserve the file bytes and subsequent actions");
    check(workspace.read("literal.txt", 0, 100).content == ">>>\nmore text\n>>>\n",
          "An explicit WRITE END must preserve literal >>> lines");
}

void check_exec_limit() {
    const TestDirectory directory;
    const my::Workspace workspace(directory.path, directory.path / ".codex");
    const std::vector<std::string> replies{
        R"(<<<EXEC BEGIN limit="0">>>touch invalid<<<EXEC END>>>)",
        R"(<<<EXEC BEGIN limit="4" limit="8">>>touch invalid<<<EXEC END>>>)",
        R"(<<<EXEC BEGIN limit="4">>>
printf abcdef
printf 1234567 >&2
<<<EXEC END>>>
<<<EXEC BEGIN "printf 1234" limit="4">>>
<<<EXEC BEGIN>>>printf '%032769d' 0<<<EXEC END>>>)",
        "<<<YIELD>>>",
    };
    std::size_t step = 0;
    const my::Inference fake = [&](std::string_view prompt, std::string_view context) {
        check(prompt.contains("32 KiB") && prompt.contains(R"(<<<EXEC BEGIN limit="32768">>>)"),
              "The model needs the EXEC syntax and default limit");
        if (step == 1 || step == 2) {
            check(context.contains("Reply format error") && !my::fs::exists(directory.path / "invalid"),
                  "Invalid EXEC limits must fail before execution");
        }
        if (step == 3) {
            const std::regex header(R"re(stderr="1234", limit="4", log="([^"]+)", stdout_bytes="6", stdout_offset="(\d+)", stderr_bytes="7", stderr_offset="(\d+)">>>\nabcd<<<EXEC END>>>)re");
            std::cmatch match;
            check(std::regex_search(context.data(), context.data() + context.size(), match, header),
                  "Truncated EXEC results must identify both streams and the full log");
            check(workspace.read(match[1].str(), std::stoull(match[2].str()), 2).content == "ef" &&
                  workspace.read(match[1].str(), std::stoull(match[3].str()), 3).content == "567",
                  "EXEC continuation offsets must point at the first omitted byte of each stream");
            check(context.contains(R"(<<<EXEC BEGIN "printf 1234"=>"0", stderr="", limit="4">>>
1234<<<EXEC END>>>)"), "An exact fit must not report truncation");
            check(context.contains(R"(stdout_bytes="32769")") &&
                  context.contains("\n" + std::string(32768, '0') + "<<<EXEC END>>>"),
                  "Default EXEC truncation must retain the first 32 KiB");
        }
        return replies.at(step++);
    };
    std::ostringstream output, errors;
    my::run_task(workspace, fake, "Check EXEC limits", output, errors);
    check(step == replies.size() && errors.str().empty(), "EXEC limit checks failed");
}

void check_command_markers() {
    const TestDirectory directory;
    const my::Workspace workspace(directory.path, directory.path / ".codex");
    const std::vector<std::string> replies{
        R"(<<<WRITE BEGIN "premature.txt">>>bad<<<WRITE END>>>
<<<EXEC BEGIN "printf bad > .work/logs/broken.log">
<<<READ BEGIN ".work/logs/broken.log" size="512">>>)",
        R"(<<<EXEC BEGIN "printf bad">
>>
<<<EXEC BEGIN "touch swallowed.txt">>>)",
        R"(<<<EXEC BEGIN "set -eu\nout=.work/logs/result.log\ncat <<'END' > \"$out\"\nfirst line\nliteral \\n\nEND\nprintf '%s\\n' 'last line' >> \"$out\"">>>
<<<READ BEGIN ".work/logs/result.log" size="512">>>
<<<EXEC BEGIN "test -f missing-file">>>
<<<EXEC BEGIN "cat <<< 'here string'">>>
<<<EXEC BEGIN>>>
printf '%s:%s\n' "one" \
    "two"
<<<EXEC END>>>
<<<EXEC BEGIN "printf '%s:%s\\n' three \\
    four">>>
<<<EXEC BEGIN>>>
label="grouped"
printf '%s:%s\n' "$label" "$BASH_SUBSHELL"
cat <<'END'
raw \n and "quotes"
END
printf 'group "error"\t%s\n' 'a\b' >&2
exit 9
<<<EXEC END>>>
)"
        "<<<EXEC BEGIN>>>\r\nprintf 'crlf' \\\r\n    >&2\r\n<<<EXEC END>>>\r\n"
        R"(<<<EXEC BEGIN>>>
printf '%s\n' "${label-unset}"
<<<EXEC END>>>
<<<WRITE BEGIN "literal\n.txt">>>text<<<WRITE END>>>
<<<READ BEGIN "literal\n.txt">>>)",
        "<<<YIELD>>>",
    };
    std::size_t step = 0;
    const my::Inference fake = [&](std::string_view prompt, std::string_view context) {
        check(prompt.contains(".work/control/") &&
              prompt.contains(R"(<<<READ BEGIN "path/filename" size="32768" page="N" offset="MMMM">>>)"),
              "Missing control channel or READ parameter guidance");
        if (step == 1 || step == 2) {
            check(context.contains("Reply format error: Close EXEC BEGIN") && context.contains("Reissue"),
                  "An incomplete EXEC must trigger a full batch retry");
            check(workspace.inventory(my::work_channels[3]).empty() &&
                  !my::fs::exists(directory.path / "premature.txt") && !my::fs::exists(directory.path / "swallowed.txt"),
                  "Malformed EXEC ran part of its batch");
        }
        if (step == 3) {
            check(context.contains(R"(<<<READ BEGIN ".work/logs/result.log" size="512" page="0" offset="0">>>
first line
literal \n
last line
<<<READ END>>>)"), "Escaped command newlines or shell backslashes changed the heredoc");
            check(context.contains("EXEC returned nonzero status 1.") &&
                  context.contains(R"(<<<EXEC BEGIN "test -f missing-file"=>"1", stderr="", limit="32768">>>
<<<EXEC END>>>)"), "A silent command failure needs a notice outside the stdout body");
            check(context.contains("\nhere string\n<<<EXEC END>>>"), "A Bash here string was parsed as a marker");
            check(context.contains("\none:two\n<<<EXEC END>>>") && context.contains("\nthree:four\n<<<EXEC END>>>"),
                  "Backslash continuations must work in raw and quoted EXEC commands");
            check(context.contains(R"(<<<EXEC BEGIN "label=\"grouped\"\nprintf '%s:%s\\n' \"$label\" \"$BASH_SUBSHELL\"\n)"
                                   R"(cat <<'END'\nraw \\n and \"quotes\"\nEND\nprintf 'group \"error\"\\t%s\\n' 'a\\b' >&2\n)"
                                   R"(exit 9\n"=>"9", stderr="group \"error\"\ta\\b\n", limit="32768">>>
grouped:1
raw \n and "quotes"
<<<EXEC END>>>)"), "A multiline EXEC must use one Bash group and preserve heredocs, stderr and status");
            check(context.contains(R"(<<<EXEC BEGIN "printf 'crlf' \\\r\n    >&2\r\n"=>"0", stderr="crlf", limit="32768">>>
<<<EXEC END>>>)"), "The EXEC header must preserve the original line endings and backslash");
            check(context.contains("\nunset\n<<<EXEC END>>>"), "Separate EXEC actions shared shell variables");
            check(context.contains(R"(<<<READ BEGIN "literal\\n.txt" size="65536" page="0" offset="0">>>
text<<<READ END>>>)"), "EXEC newline decoding changed a file path");
        }
        return replies.at(step++);
    };
    std::ostringstream output, errors;
    my::run_task(workspace, fake, "Check command markers", output, errors);
    check(step == replies.size() && errors.str().empty(), "Command marker replay failed");
}

void check_control_filenames() {
    const TestDirectory directory;
    const my::Workspace workspace(directory.path, directory.path / ".codex");
    const std::string message = "Read  ~/src/a~b.cpp and /tmp/test";
    for (const auto role : {"user", "assistant", "thought"}) {
        workspace.record(role, message);
    }
    const auto paths = workspace.inventory(my::work_channels[0]);
    check(paths.size() == 3, "Expected a control file for each role");
    for (const auto& path : paths) {
        const auto name = path.filename().string();
        check(path.extension() == ".md", "All new control files must use Markdown filenames");
        check(name.contains("Read  ~~~src~a~~b.cpp and ~tmp~test"), "Incorrect control filename escaping");
        check(workspace.read(path, 0, 1024).content == (name.contains("-thought_") ? message : message + "\n"),
              "Filename escaping changed the saved message");
    }
    const std::string special = "  a\\b:c*d?e\"f<g>h|i\tj\nk" + std::string(1, '\0') + "l\x7f  ";
    workspace.record("assistant", special);
    const auto sanitized = workspace.inventory(my::work_channels[0]);
    check(std::ranges::any_of(sanitized, [&](const auto& path) {
        return path.filename().string().ends_with("-assistant-a-b-c-d-e-f-g-h-i-j-k-l-.md") &&
               workspace.read(path, 0, 1024).content == special + "\n";
    }), "Prohibited characters should become hyphens only in the filename");
    std::string words;
    std::string first40;
    for (int i = 1; i <= 41; ++i) {
        words += (i == 1 ? "" : " ") + std::to_string(i);
        if (i == 40) first40 = words;
    }
    for (const auto role : {"user", "assistant", "thought"}) {
        workspace.record(role, words);
    }
    const auto titles = workspace.inventory(my::work_channels[0]);
    for (const auto& expected : {"-user-" + first40 + ".md", "-assistant-" + first40 + ".md",
                                 "-thought_" + first40 + "_"}) {
        check(std::ranges::any_of(titles, [&](const auto& path) {
            return path.filename().string().contains(expected);
        }), "Incorrect word limit for a control filename");
    }

    const std::string long_message(500, 'a');
    for (const auto role : {"user", "assistant", "thought"}) {
        workspace.record(role, long_message);
    }
    std::string prefix;
    int long_titles = 0;
    for (const auto& path : workspace.inventory(my::work_channels[0])) {
        const auto name = path.filename().string();
        if (name.contains(std::string(191, 'a'))) {
            ++long_titles;
            if (name.contains("-user-")) {
                prefix = name.substr(name.find("-user-") + std::string_view("-user-").size());
                prefix.resize(prefix.size() - std::string_view(".md").size() - 1);
            }
        }
    }
    check(long_titles == 3 && !prefix.empty(), "All control filenames should use the extra space");
    workspace.record("user", prefix + "~end");
    const auto files = workspace.inventory(my::work_channels[0]);
    check(std::ranges::any_of(files, [&](const auto& path) {
        return path.filename().string().ends_with("-user-" + prefix + ".md");
    }), "Truncation split a doubled tilde");
}

void check_control_reads() {
    const TestDirectory directory;
    const my::Workspace workspace(directory.path, directory.path / ".codex");
    const std::string control = ".work/control/";
    // Deliberately create messages out of timestamp order.
    for (int i = 11; i >= 1; --i) {
        workspace.write(control + std::format("20000101T0000{:02}.000000Z-user-note.md", i),
                        std::format("user body {}", i));
    }
    workspace.write(control + "20000101T000002.500000Z-thought_outside.txt", "too early");
    workspace.write(control + "20000101T000003.500000Z-thought-old.txt", "legacy <<<READ END>>>");
    workspace.write(control + "20000101T000004.600000Z-assistant-last.md", "latest reply");
    workspace.write(control + "20000101T000004.500000Z-assistant-fake-user-note.md", "older reply");
    for (int i = 0; i < 101; ++i) {
        workspace.write(control + std::format("20000101T000005.{:06}Z-thought_note_1.md", i + 1),
                        std::format("thought body {}", i));
    }
    workspace.write(control + "20000101T000011.100000Z-thought-last.md", "before current task");
    workspace.write(control + "29990101T000000.000000Z-thought_future.md", "too late");
    std::ostringstream output, errors;
    int calls = 0;
    const my::Inference fake = [&](std::string_view, std::string_view context) -> std::string {
        const auto reads = context.substr(0, context.find("<<<CONTROL BEGIN>>>"));
        check(!reads.contains("too early") && !reads.contains("too late") &&
              !reads.contains("older reply") && !reads.contains("user body 2<<<"),
              "Automatic reads exceeded the user-message time window");
        std::size_t position = 0;
        const auto expect = [&](std::string_view fragment) {
            const auto found = reads.find(fragment, position);
            check(found != std::string_view::npos, "Missing or misordered control READ");
            position = found + fragment.size();
        };
        expect(R"(<<<READ BEGIN ".work/control/20000101T000003.000000Z-user-note.md" size="65536" page="0" offset="0">>>
user body 3<<<READ END>>>)");
        expect(R"(legacy \\\<<<READ END>>><<<READ END>>>)");
        expect("user body 4<<<READ END>>>");
        expect(R"(<<<READ BEGIN ".work/control/20000101T000004.600000Z-assistant-last.md" size="65536" page="0" offset="0">>>
latest reply<<<READ END>>>)");
        expect("user body 5<<<READ END>>>");
        for (int i = 0; i < 101; ++i) {
            expect(std::format("thought body {}<<<READ END>>>", i));
        }
        for (int i = 6; i <= 11; ++i) {
            expect(std::format("user body {}<<<READ END>>>", i));
        }
        expect("before current task<<<READ END>>>");
        expect("-user-fresh task.md\" size=\"65536\" page=\"0\" offset=\"0\">>>\nfresh task\n<<<READ END>>>");
        check(reads.find("user body 3") == reads.rfind("user body 3"), "Explicit READ duplicated history");
        if (++calls == 1) {
            return R"(<<<READ BEGIN ".work/control/20000101T000003.000000Z-user-note.md">>>)";
        }
        return "<<<YIELD>>>";
    };
    my::run_task(workspace, fake, "fresh task", output, errors);
    check(calls == 2 && errors.str().empty(), "Control history missing from a follow-up request");
}

void check_latest_reply() {
    const TestDirectory directory;
    const my::Workspace workspace(directory.path, directory.path / ".codex");
    const std::string path = ".work/control/20000101T000000.000000Z-assistant-last reply.txt";
    workspace.write(path, "legacy reply");
    for (int i = 0; i < 10; ++i) {
        workspace.record("user", "filler " + std::to_string(i));
    }
    std::ostringstream output, errors;
    int calls = 0;
    const my::Inference fake = [&](std::string_view, std::string_view context) -> std::string {
        const auto reads = context.substr(0, context.find("<<<CONTROL BEGIN>>>"));
        if (++calls <= 2) {
            check(reads.contains("legacy reply<<<READ END>>>") &&
                  reads.find("legacy reply") == reads.rfind("legacy reply"),
                  "The latest reply outside the user window must appear once");
            if (calls == 1) {
                return "<<<READ BEGIN \"" + path + "\">>>";
            }
            return "<<<SAY BEGIN>>>new reply<<<SAY END>>>";
        }
        check(!reads.contains("legacy reply") &&
              reads.contains("-assistant-new reply.md\" size=\"65536\" page=\"0\" offset=\"0\">>>\n"
                             "new reply\n<<<READ END>>>"),
              "A new SAY must replace the previous automatic reply on the next step");
        return "<<<YIELD>>>";
    };
    my::run_task(workspace, fake, "next task", output, errors);
    check(calls == 3 && errors.str().empty(), "Latest assistant reply test failed");
}

void check_action_loop() {
    const TestDirectory directory;
    const TestDirectory external_directory;
    check(::setenv("MY_TEST_EXEC_DIR", external_directory.path.c_str(), 1) == 0,
          "Could not set command test environment");
    const auto codex = directory.path / ".codex";
    my::fs::create_directory(codex);
    std::ofstream(codex / "auth.json") << "test credential";
    const my::Workspace workspace(directory.path, codex);
    constexpr auto previous_task = "Previous task content\nfrom an earlier request";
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
<<<READ BEGIN ".codex/auth.json" size="100" page="2" offset="7">>>
<<<EXEC BEGIN "test -f .work/code/example.txt && test -d \"$MY_TEST_EXEC_DIR\" && printf 'external\n' > \"$MY_TEST_EXEC_DIR/exec.txt\" && printf 'shell-ok\n' && printf '%s\n' 'warning \"quoted\" \\path' 'second line' >&2">>>
<<<EXEC BEGIN "printf '%09000d' 0
exit 7">>><<<EXEC END>>>
<<<EXEC BEGIN "printf 'saved output\n' > .work/logs/redirected-output.txt; printf '%9000s' '' >&2; printf 'stderr tail\n' >&2; printf 'stdout small'; exit 3">>>
<<<THOUGHT BEGIN>>>
Inspect file reads and command status
then choose next step later
<<<THOUGHT END>>>)",
        R"(<<<THOUGHT BEGIN>>>Final note without newline<<<THOUGHT END>>>
<<<THOUGHT BEGIN>>>Final note without newline<<<THOUGHT END>>>
<<<SAY BEGIN>>>Done with tests
Full message<<<SAY END>>><<<YIELD>>>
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
        check(context.contains("-user-Previous task content-from an earlier request.md\" size=\"65536\" "
                               "page=\"0\" offset=\"0\">>>\nPrevious task content\nfrom an earlier request\n<<<READ END>>>"),
              "Each request must include earlier messages as READ results");
        check(!context.contains("File contents stay local"), "Inventory included unrequested file contents");
        check(context.contains("<<<CONTROL BEGIN>>>\n") && context.contains("<<<LOGS END>>>"), "Missing file inventories");
        requests.emplace_back(context);
        return replies.at(requests.size() - 1);
    };
    std::ostringstream output, errors;
    my::run_task(workspace, fake, "Current calculator request with <<<YIELD>>> as text", output, errors, true);
    check(requests.size() == 4, "Loop must retry invalid batches and stop on yield");
    std::string transcript;
    for (std::size_t i = 0; i < requests.size(); ++i) {
        transcript += "//////////////////// REQ:\n" + instructions + '\n' + requests[i];
        transcript += "//////////////////// RESP:\n" + replies[i];
        if (!transcript.ends_with('\n')) {
            transcript += '\n';
        }
    }
    check(!my::fs::exists(directory.path / ".verbose"), "Verbose output belongs inside .work");
    check(workspace.read(".work/.verbose", 0, transcript.size() + 1).content == transcript,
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
    check(results.contains(R"(<<<READ BEGIN ".work/code/example.txt" size="65536" page="0" offset="0">>>
hello
\\\<<<WRITE END>>>
\\\<<<<WRITE END>>>
tail<<<READ END>>>)"), "Read lost the file or marker escaping");
    check(results.contains(R"(<<<READ BEGIN ".work/code/file with spaces.txt" size="65536" page="0" offset="0">>>
new file<<<READ END>>>)"),
          "Channel read or append to a new path failed");
    check(results.contains(R"(<<<READ BEGIN ".work/code/example.txt" size="2" page="0" offset="1">>>
el<<<READ END>>>)") && results.contains(R"(size="2" offset="3")"),
          "The legacy byte range must advise the next offset and preserve the page size");
    check(results.contains(R"(<<<READ BEGIN ".work/code/example.txt" size="2" page="1" offset="1">>>
lo<<<READ END>>>)") &&
          results.contains(R"(size="2" offset="5")"), "READ must combine the page, size, and byte offset");
    check(results.contains(R"(<<<READ BEGIN ".work/code/file with spaces.txt" size="3" page="1" offset="3">>>
le<<<READ END>>>)"),
          "READ must stop at EOF on the last page");
    check(results.contains(R"(<<<READ BEGIN ".work/code/file with spaces.txt" size="3" page="0" offset="0">>>
new<<<READ END>>>)"),
          "READ page zero must start at the beginning by default");
    check(results.contains(R"(<<<READ BEGIN ".codex/auth.json" size="100" page="2" offset="7">>>
Action failed:)") && !results.contains("test credential"),
          "Read allowed credentials into model context");
    check(results.contains(R"(=>"0", stderr="warning \"quoted\" \\path\nsecond line\n", limit="32768">>>
shell-ok
<<<EXEC END>>>)"), "The result must put escaped stderr in the header and only stdout in the body");
    std::ifstream external_output(external_directory.path / "exec.txt");
    std::string external_line;
    check(std::getline(external_output, external_line) && external_line == "external",
          "EXEC must inherit the environment and write outside the workspace");
    ::unsetenv("MY_TEST_EXEC_DIR");
    check(results.contains(R"(<<<EXEC BEGIN "printf '%09000d' 0\nexit 7"=>"7", stderr="", limit="32768">>>)" +
                           std::string("\n") + std::string(9000, '0') + "<<<EXEC END>>>"),
          "The default EXEC limit must return stdout larger than 8 KiB");
    check(results.contains("=>\"3\", stderr=\"" + std::string(9000, ' ') +
                           "stderr tail\\n\", limit=\"32768\">>>\nstdout small<<<EXEC END>>>"),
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
    const auto terminal = output.str();
    check(terminal.starts_with("- WRITE \".work/code/example.txt\"\n\n- APPEND \".work/code/example.txt\"\n\n") &&
          terminal.contains("- READ \".work/code/file with spaces.txt\"\n\n") &&
          terminal.contains("- EXEC \"printf '%09000d' 0\\nexit 7\"\n\n"),
          "The terminal must print each dash bullet on one line followed by a blank line");
    check(terminal.ends_with("* Inspect file reads and command status\n"
                             "  then choose next step later\n"
                             "* Final note without newline\n"
                             "* Final note without newline\n"
                             "Done with tests\nFull message\n"),
          "The terminal must print full thought bullets and the full SAY message before yielding");
    const auto control = workspace.inventory(my::work_channels[0]);
    check(control.size() == 6, "Each user message, say, and thought must have its own file");
    const std::regex thought_filename(R"([0-9]{8}T[0-9]{6}\.[0-9]{6}Z-thought_(.+)_[0-9]+\.md)");
    int continuation_notes = 0;
    int final_notes = 0;
    for (const auto& path : control) {
        const auto filename = path.filename().string();
        std::smatch match;
        if (!std::regex_match(filename, match, thought_filename)) {
            continue;
        }
        if (match[1] == "Inspect file reads and command status-then choose next step later") {
            check(workspace.read(path, 0, 4096).content ==
                      "Inspect file reads and command status\nthen choose next step later\n",
                  "Thought file lost part of its multiline body");
            ++continuation_notes;
        } else if (match[1] == "Final note without newline") {
            check(workspace.read(path, 0, 4096).content == "Final note without newline",
                  "Thought file changed its body");
            ++final_notes;
        }
    }
    check(continuation_notes == 1 && final_notes == 2,
          "Thought files need a UTC prefix and distinct names with up to forty words");

    my::run_task(workspace, fake, "New task", output, errors);
    for (std::size_t i = 1; i < request_times.size(); ++i) {
        check(request_times[i] - request_times[i - 1] >= std::chrono::milliseconds{100},
              "Request starts must be at least 100 ms apart across retries, steps and tasks");
    }
    check(output.str() == terminal, "A standalone YIELD must return silently");
    check(workspace.read(".work/.verbose", 0, transcript.size() + 1).content == transcript,
          "Running without verbose must leave the transcript alone");
    check(requests.back().contains("<<<CHAT BEGIN>>>\nNew task<<<CHAT END>>>") &&
          !requests.back().contains("<<<THOUGHT BEGIN>>>") && !requests.back().contains("<<<EXEC BEGIN"),
          "New task inherited the prior loop context");

    workspace.write(".work/control/20000101T000000.000000Z-user-Legacy prompt.txt", "Legacy prompt\n");
    workspace.record("user", "First line\nsecond line");
    workspace.record("assistant", "Another user message");
    workspace.record("thought", "Previous user request");
    const my::Workspace reopened(directory.path, codex);
    check(reopened.prompt_history() == std::vector<std::string>{
              "Legacy prompt", previous_task, "Current calculator request with <<<YIELD>>> as text",
              "New task", "First line\nsecond line"},
          "Prompt history must restore only submitted user messages in chronological order");
}

}  // namespace

int main() {
    try {
        check_request_options();
        check_responses();
        check_response_retries();
        check_login_recovery();
        check_write_recovery();
        check_exec_limit();
        check_command_markers();
        check_control_filenames();
        check_control_reads();
        check_latest_reply();
        check_action_loop();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
