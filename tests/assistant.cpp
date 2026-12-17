#include "assistant.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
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

void check_reasoning() {
    const my::Responses defaults(".");
    check(defaults.request_body("intro", "task").contains(R"("reasoning":{"effort":"medium"})"),
          "Expected medium reasoning by default");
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
        check(name.contains("Read  ~~~src~a~~b.cpp and ~tmp~test"), "Incorrect control filename escaping");
        check(workspace.read(path, 0, 1024).content == (name.contains("-thought_") ? message : message + "\n"),
              "Filename escaping changed the saved message");
    }
    const std::string special = "  a\\b:c*d?e\"f<g>h|i\tj\nk" + std::string(1, '\0') + "l\x7f  ";
    workspace.record("assistant", special);
    const auto sanitized = workspace.inventory(my::work_channels[0]);
    check(std::ranges::any_of(sanitized, [&](const auto& path) {
        return path.filename().string().ends_with("-assistant-a-b-c-d-e-f-g-h-i-j-k-l-.txt") &&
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
    for (const auto& expected : {"-user-" + first40 + ".txt", "-assistant-" + first40 + ".txt",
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
                prefix.resize(prefix.size() - std::string_view(".txt").size() - 1);
            }
        }
    }
    check(long_titles == 3 && !prefix.empty(), "All control filenames should use the extra space");
    workspace.record("user", prefix + "~end");
    const auto files = workspace.inventory(my::work_channels[0]);
    check(std::ranges::any_of(files, [&](const auto& path) {
        return path.filename().string().ends_with("-user-" + prefix + ".txt");
    }), "Truncation split a doubled tilde");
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
    constexpr auto previous_task = "Previous task content\nthat must stay out of the next request";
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
        check(!context.contains(previous_task), "Old task text leaked into the request");
        check(context.contains("-user-Previous task content-that must stay out of the next request.txt\""),
              "Control inventory must preserve spaces inside quoted filenames");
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
    const std::regex thought_filename(R"([0-9]{8}T[0-9]{6}\.[0-9]{6}Z-thought_(.+)_[0-9]+\.txt)");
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
    check(output.str() == terminal, "A standalone YIELD must return silently");
    check(workspace.read(".work/.verbose", 0, transcript.size() + 1).content == transcript,
          "Running without verbose must leave the transcript alone");
    check(requests.back().contains("<<<CHAT BEGIN>>>\nNew task<<<CHAT END>>>") &&
          !requests.back().contains("<<<THOUGHT BEGIN>>>") && !requests.back().contains("<<<EXEC BEGIN"),
          "New task inherited the prior loop context");

    workspace.record("user", "First line\nsecond line");
    workspace.record("assistant", "Another user message");
    workspace.record("thought", "Previous user request");
    const my::Workspace reopened(directory.path, codex);
    check(reopened.prompt_history() == std::vector<std::string>{
              previous_task, "Current calculator request with <<<YIELD>>> as text", "New task", "First line\nsecond line"},
          "Prompt history must restore only submitted user messages in chronological order");
}

}  // namespace

int main() {
    try {
        check_reasoning();
        check_responses();
        check_response_retries();
        check_write_recovery();
        check_exec_limit();
        check_command_markers();
        check_control_filenames();
        check_action_loop();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
