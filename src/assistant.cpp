#include "assistant.hpp"
#include "interrupt.hpp"

#include <charconv>
#include <chrono>
#include <format>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <thread>
#include <utility>

namespace my {
namespace {

constexpr std::string_view start_marker = "<<<==================================>>>";
constexpr std::string_view body_escape = R"(\\\)";
constexpr std::size_t default_read_bytes = 64 * 1024;
constexpr std::size_t maximum_read_bytes = 256 * 1024;

constexpr std::string_view instructions = R"(You are "my", a local coding assistant. Follow current_task.
This work request contains all following types of details after a START marker: "<<<==================================>>>" (see it later in text):
1. current work description from user is between markers <<<CHAT BEGIN>>> <<<CHAT END>>>
2. some portion of previous response, marked as <<<THOUGHT BEGIN>>> <<<THOUGHT END>>>
3. requested files contents in <<<READ BEGIN "path/filename">>><<<READ END>>>
4. requested executions stdout output, each between markers <<<EXEC BEGIN "bash command text"=>"return value", stderr="stderr output">>> <<<EXEC END>>>
Use the following command markers (as many as you need) in your answer according to your needs to fulfill the work request inside CHAT marker.
1. overwrite files contents with: <<<WRITE BEGIN "path/filename">>> <<<WRITE END>>>
2. request reading of files contents: <<<READ BEGIN "path/filename" size="32768" page="N" offset="MMMM">>>
   READ returns up to size bytes starting at offset + page * size. The page is zero-based. The defaults are size=65536, page=0, and offset=0.
3. append files contents: <<<APPEND BEGIN "path/filename">>> <<<APPEND END>>>
4. run bash execs with: <<<EXEC BEGIN "bash command text">>>
   In a quoted EXEC, close with ">>>. Use real line breaks or \n between commands. Use \\n for a literal shell escape, as in printf '%s\\n' value.
   For multiline Bash, put the raw script between <<<EXEC BEGIN>>> and <<<EXEC END>>> on separate lines. Use normal Bash quoting and a trailing \ to continue a command. Separate commands run together in one ( ... ) group with the last command's status.
   Check each exit status and stderr. If a command may have stopped early, verify its output files exist before reading them.
5. preserve your on-fly thoughts, top level TODO plan and what you already done with markers <<<THOUGHT BEGIN>>> <<<THOUGHT END>>>
6. say something to user in chat with marker <<<SAY BEGIN>>> <<<SAY END>>>
7. yield control to the user (stop work loop) when you think task is finished or there is a question or uncertainty: <<<YIELD>>>
You should use the following folders with files representing independent channels containing intermediate results of work (to be selectively requested in context later):
1. .work/control/ - for files with chat messages from user and answers to him and model thoughts, you can only read, assistent writes chat and thoughts there itself
   Control filenames are shortened titles with path separators replaced by underscores. Read the file for the original paths and verify them in the workspace. Never infer a source path from a title or preview filename.
2. .work/code/ - you need to save and keep updated here your preview vision to all source files larger 10kB, to understand what they do in brief, which functions have and their algorithms
3. .work/knowledge/ - save here long-term knowledge, experience and findings about the project and decision making, as well as any deep research results/details/conclusions
4. .work/logs/ - place for logs or their filtered, grepped or found fragments or output directly produced by commands (if expected text is not small enough to include in EXEC marker)
Each request to you contains list of last 100 .work/... file names in the following markers (with path from project dir):
 <<<CONTROL BEGIN>>> <<<CONTROL END>>>,
 <<<CODE BEGIN>>> <<<CODE END>>>,
 <<<KNOWLEDGE BEGIN>>> <<<KNOWLEDGE END>>>,
 <<<LOGS BEGIN>>> <<<LOGS END>>>.
Select only which of these files you really need to see in the next request (each filename in separate marker). Use READ markers to request required files (with path from project dir).
When you create these files (except control) use filenames containing the purpose and idea of the file and also a hint to contents (to find files easier then, also preceed each file name with short timestamp when create).
Also you should create source files or any other files you need inside current workdir, just use WRITE/APPEND command to write its contents or you can ask to read several prepared
.work/code/... or .work/knowledge/... files before you're ready to WRITE/APPEND full source file. If you need to apply a patch you can WRITE only patch and then EXEC patching command.
Never access .codex/ folder.
Dont forget to preserve your top level plan, tactics, checklist and findings in THOUGHT markers in response.
Save long (more than 3 lines) detailed research results and long-term strategic knowledge in separate files in .work/knowledge/ folder with good hint names as explained before.
Be responsible for removing long-term knowledge and expertise from .work/knowledge/ when you see that this knowledge is outdated, wrong or contradicts current inputs/thoughts.
When you read, study or create source code or other files larger than 10kB - produce a 5% text compression of it contents, all main functions names and their syntax and their algorithms.
When you change source file dont forget to update .work/code/ preview file and .work/knowledge/ connected to it.
Use offset/limit/page parameters to READ command to prevent too large reading until you're sure you need the whole file.
When you need to check something in logs - check their size first and prefer grepping/scripting/rg until you sure you've got small enough output or you really need to see large log file.
Each time you're understanding relation between several blocks/modules/sources - write architecture preview text in .work/knowledge/timestamp_architecture_knowledge_description.
When you see that some part is successfully finished - add conclusion to THOUGHT. If you see some attempt is failed - add conclustions to THOUGHT together with ideas how to retry.
Assistent will replace any <<< sequence in applied file/text body with \\\<<< and if you want to send this sequence inside body you can echo <<< with \\\ too.
Always give good readable hints in filenames for logs in .work/logs/ when send output of executions there.
Dont do work you were not asked to do!!! Do exactly what CHAT says or last *-user-* files in .work/control/ channel says!
When user asks you to continue - just reread last .work/control/ files to understand where you finised.
Each parameter in " " quotes escapes " or \ with \.
Create and use .tmp folder in workdir for temp files and builds.
Do next portion of work described after START marker now and be ready for next request to you with results if you dont answer <<<YIELD>>>.
<<<==================================>>>)";

class ProtocolError : public std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string_view trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

std::string quote(std::string_view value, bool single_line = false) {
    std::string text = "\"";
    for (char c : value) {
        const auto byte = static_cast<unsigned char>(c);
        if (single_line && (byte < ' ' || byte == 0x7f)) {
            switch (c) {
            case '\n': text += "\\n"; break;
            case '\r': text += "\\r"; break;
            case '\t': text += "\\t"; break;
            default: text += std::format("\\x{:02x}", byte); break;
            }
            continue;
        }
        if (c == '"' || c == '\\') {
            text += '\\';
        }
        text += c;
    }
    return text + '"';
}

bool starts_action_marker(std::string_view text) {
    if (!text.starts_with("<<<")) {
        return false;
    }
    text.remove_prefix(3);
    const auto end = text.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ");
    if (end == 0 || end == std::string_view::npos) {
        return false;
    }
    const auto suffix = text.substr(end);
    return suffix.starts_with(" BEGIN") || suffix.starts_with(" END") || text.starts_with("YIELD>>>");
}

struct Marker {
    std::string_view tag;
    std::optional<std::string> argument;
    std::string_view options;
};

Marker take_marker(std::string_view& text) {
    if (!text.starts_with("<<<")) {
        throw ProtocolError("Use action markers for the entire reply");
    }
    const auto end = text.find(">>>", 3);
    if (end == std::string_view::npos) {
        throw ProtocolError("Close each marker with >>>");
    }
    const auto opening_quote = text.find('"', 3);
    if (opening_quote >= end) {
        const auto tag = trim(text.substr(3, end - 3));
        text.remove_prefix(end + 3);
        return {tag, std::nullopt, {}};
    }

    const auto tag = trim(text.substr(3, opening_quote - 3));
    std::string argument;
    auto remaining = text.substr(opening_quote + 1);
    while (!remaining.empty()) {
        if (remaining.starts_with('\\') && remaining.size() >= 2) {
            const auto escaped = remaining[1];
            if (escaped == '"' || escaped == '\\' || (tag == "EXEC BEGIN" && escaped == 'n')) {
                argument += escaped == 'n' ? '\n' : escaped;
                remaining.remove_prefix(2);
                continue;
            }
        }
        if (starts_action_marker(remaining)) {
            throw ProtocolError("Close the quoted argument before the next marker in " + std::string(tag));
        }
        if (remaining.front() == '"') {
            const auto suffix = trim(remaining.substr(1));
            if (suffix.starts_with(">>>")) {
                text = suffix.substr(3);
                return {tag, std::move(argument), {}};
            }
            if (tag == "READ BEGIN") {
                const auto closing = suffix.find(">>>");
                if (closing != std::string_view::npos && suffix.find("<<<") > closing) {
                    text = suffix.substr(closing + 3);
                    return {tag, std::move(argument), trim(suffix.substr(0, closing))};
                }
            }
            throw ProtocolError("Close " + std::string(tag) + R"( with ">>> and escape inner quotes as \")");
        }
        argument += remaining.front();
        remaining.remove_prefix(1);
    }
    throw ProtocolError("Close the quoted argument in " + std::string(tag));
}

std::string take_argument(Marker& marker) {
    if (!marker.argument || marker.argument->empty() || marker.argument->contains('\0')) {
        throw ProtocolError(std::string(marker.tag) + " needs a nonempty quoted argument");
    }
    return std::move(*marker.argument);
}

std::string take_body(std::string_view& text, std::string_view name) {
    if (text.starts_with("\r\n")) {
        text.remove_prefix(2);
    } else if (text.starts_with('\n')) {
        text.remove_prefix(1);
    }
    const auto closing = std::format("<<<{} END>>>", name);
    const auto escaped_marker = std::string(body_escape) + "<<<";
    auto end = text.find(closing);
    for (auto escaped = text.find(escaped_marker); escaped < end;) {
        const auto next = escaped + escaped_marker.size();
        if (end < next) {
            end = text.find(closing, next);
        }
        escaped = text.find(escaped_marker, next);
    }
    if (end == std::string_view::npos) {
        throw ProtocolError("Missing " + closing);
    }
    auto encoded = text.substr(0, end);
    text.remove_prefix(end + closing.size());
    std::string body;
    body.reserve(encoded.size());
    for (auto pos = encoded.find("<<<"); pos != std::string_view::npos; pos = encoded.find("<<<")) {
        auto prefix = encoded.substr(0, pos);
        if (prefix.ends_with(body_escape)) {
            prefix.remove_suffix(body_escape.size());
        } else if (starts_action_marker(encoded.substr(pos))) {
            throw ProtocolError("Missing " + closing + " before the next marker");
        }
        body.append(prefix);
        body += "<<<";
        encoded.remove_prefix(pos + 3);
    }
    body.append(encoded);
    return body;
}

void optional_end(std::string_view& text, std::string_view name) {
    const auto closing = std::format("<<<{} END>>>", name);
    if (const auto remaining = trim(text); remaining.starts_with(closing)) {
        text = remaining.substr(closing.size());
    }
}

std::string take_command(std::string_view& text, Marker& marker) {
    std::string command;
    if (marker.argument) {
        command = take_argument(marker);
        optional_end(text, "EXEC");
    } else {
        command = take_body(text, "EXEC");
    }
    if (trim(command).empty() || command.contains('\0')) {
        throw ProtocolError("EXEC needs a nonempty Bash command");
    }
    // Bash recognizes backslash-LF continuations, including in replies sent with CRLF.
    for (auto pos = command.find("\r\n"); pos != std::string::npos; pos = command.find("\r\n", pos + 1)) {
        command.erase(pos, 1);
    }
    return command;
}

enum class Kind { write, append, read, execute, say, thought, yield };

struct Action {
    Kind kind;
    std::string argument;
    std::string content;
    std::size_t offset = 0;
    std::size_t limit = default_read_bytes;
};

void read_options(Action& action, std::string_view options) {
    std::optional<std::size_t> size;
    std::optional<std::size_t> page;
    std::optional<std::size_t> offset;
    while (!options.empty()) {
        const auto space = options.find_first_of(" \t\r\n");
        const auto option = options.substr(0, space);
        const auto equal = option.find('=');
        const auto key = option.substr(0, equal);
        if (equal == std::string_view::npos) {
            throw ProtocolError("Use size=\"N\", page=\"N\", or offset=\"N\" after the quoted read path");
        }
        std::optional<std::size_t>* field;
        if (key == "size" || key == "limit") {
            field = &size;
        } else if (key == "page") {
            field = &page;
        } else if (key == "offset") {
            field = &offset;
        } else {
            throw ProtocolError("Unknown READ option: " + std::string(key));
        }
        if (field->has_value()) {
            throw ProtocolError("Duplicate READ option: " + std::string(key));
        }
        auto number = option.substr(equal + 1);
        if (number.size() >= 2 && number.starts_with('"') && number.ends_with('"')) {
            number.remove_prefix(1);
            number.remove_suffix(1);
        }
        std::size_t value{};
        const auto [end, error] = std::from_chars(number.data(), number.data() + number.size(), value);
        if (error != std::errc{} || end != number.data() + number.size()) {
            throw ProtocolError("READ option " + std::string(key) + " must be a nonnegative integer");
        }
        *field = value;
        options = space == std::string_view::npos ? std::string_view{} : trim(options.substr(space));
    }
    action.limit = size.value_or(default_read_bytes);
    if (action.limit == 0 || action.limit > maximum_read_bytes) {
        throw ProtocolError("READ size must be from 1 to 262144 bytes");
    }
    const auto base = offset.value_or(0);
    const auto index = page.value_or(0);
    const auto max_start = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) - action.limit;
    if (base > max_start || index > (max_start - base) / action.limit) {
        throw ProtocolError("READ page and offset exceed the supported byte range");
    }
    action.offset = base + index * action.limit;
}

std::string channel_path(const Channel& channel, const std::string& filename) {
    const fs::path path(filename);
    if (path.is_absolute() || filename.starts_with(".work/") || filename.starts_with("./.work/")) {
        return filename;
    }
    return (fs::path(".work") / channel.folder / path).string();
}

void channel_reads(std::vector<Action>& actions, std::string_view& text, Marker& marker, const Channel& channel) {
    if (marker.argument) {
        actions.push_back({Kind::read, channel_path(channel, take_argument(marker)), {}});
        optional_end(text, channel.marker);
        return;
    }
    const auto body = take_body(text, channel.marker);
    auto filenames = std::string_view(body);
    while (!filenames.empty()) {
        const auto newline = filenames.find('\n');
        const auto line = trim(filenames.substr(0, newline));
        filenames = newline == std::string_view::npos ? std::string_view{} : filenames.substr(newline + 1);
        if (line.empty()) {
            continue;
        }
        std::string filename(line);
        if (line.starts_with('"')) {
            const auto header = "<<<READ BEGIN " + filename + ">>>";
            auto quoted = std::string_view(header);
            auto file = take_marker(quoted);
            if (!quoted.empty()) {
                throw ProtocolError("Use one filename on each channel line");
            }
            filename = take_argument(file);
        }
        actions.push_back({Kind::read, channel_path(channel, filename), {}});
    }
}

std::vector<Action> parse_actions(std::string_view text) {
    std::vector<Action> actions;
    text = trim(text);
    if (text.starts_with(start_marker)) {
        text.remove_prefix(start_marker.size());
    }
    while (!(text = trim(text)).empty()) {
        auto marker = take_marker(text);
        const auto tag = marker.tag;
        if (tag == "WRITE BEGIN" || tag == "APPEND BEGIN") {
            const auto name = tag == "WRITE BEGIN" ? "WRITE" : "APPEND";
            actions.push_back({tag == "WRITE BEGIN" ? Kind::write : Kind::append,
                               take_argument(marker), take_body(text, name)});
        } else if (tag == "READ BEGIN") {
            Action action{Kind::read, take_argument(marker), {}};
            read_options(action, marker.options);
            actions.push_back(std::move(action));
            optional_end(text, "READ");
        } else if (tag == "EXEC BEGIN") {
            actions.push_back({Kind::execute, take_command(text, marker), {}});
        } else if ((tag == "SAY BEGIN" || tag == "THOUGHT BEGIN") && !marker.argument) {
            const auto name = tag.substr(0, tag.find(' '));
            actions.push_back({name == "SAY" ? Kind::say : Kind::thought, {}, take_body(text, name)});
        } else if (tag == "YIELD" && !marker.argument) {
            if (!trim(text).empty()) {
                throw ProtocolError("<<<YIELD>>> must be the final marker");
            }
            actions.push_back({Kind::yield, {}, {}});
        } else {
            bool matched = false;
            for (const auto& channel : work_channels) {
                if (tag == std::format("{} BEGIN", channel.marker)) {
                    channel_reads(actions, text, marker, channel);
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                throw ProtocolError("Unknown action marker: " + std::string(tag));
            }
        }
    }
    if (actions.empty()) {
        throw ProtocolError("Reply with at least one action marker");
    }
    return actions;
}

void append_escaped(std::string& text, std::string_view body) {
    auto start = body.find("<<<");
    while (start != std::string_view::npos) {
        text.append(body.substr(0, start));
        text.append(body_escape);
        text += "<<<";
        body.remove_prefix(start + 3);
        start = body.find("<<<");
    }
    text.append(body);
}

void append_block(std::string& text, std::string_view name, std::string_view body,
                  std::optional<std::string_view> argument = std::nullopt,
                  std::string_view header_suffix = {}) {
    text += std::format("<<<{} BEGIN", name);
    if (argument) {
        text += ' ';
        text += quote(*argument);
    }
    text.append(header_suffix);
    text += ">>>\n";
    append_escaped(text, body);
    text += std::format("<<<{} END>>>\n", name);
}

struct Step {
    std::string thoughts;
    std::string results;
};

std::string request_context(const Workspace& workspace, std::string_view task, const Step& previous) {
    auto context = std::format("UTC filename prefix: {}\n", timestamp());
    append_block(context, "CHAT", task);
    if (!previous.thoughts.empty()) {
        append_block(context, "THOUGHT", previous.thoughts);
    }
    context += previous.results;
    for (const auto& channel : work_channels) {
        std::string files;
        for (const auto& path : workspace.inventory(channel)) {
            files += quote(path.string()) + '\n';
        }
        append_block(context, channel.marker, files);
    }
    return context;
}

void print_action(std::ostream& output, std::string_view name, std::string_view argument = {}) {
    output << "- " << name;
    if (!argument.empty()) {
        output << ' ' << quote(argument, /*single_line=*/true);
    }
    output << "\n\n" << std::flush;
}

void print_thought(std::ostream& output, std::string_view thought) {
    output << "* ";
    for (auto newline = thought.find('\n'); newline != std::string_view::npos; newline = thought.find('\n')) {
        output << thought.substr(0, newline + 1);
        thought.remove_prefix(newline + 1);
        if (thought.empty()) {
            output << std::flush;
            return;
        }
        output << "  ";
    }
    output << thought << '\n' << std::flush;
}

void perform(const Workspace& workspace, const Action& action, Step& next, std::ostream& output) {
    switch (action.kind) {
    case Kind::write:
        print_action(output, "WRITE", action.argument);
        workspace.write(action.argument, action.content);
        append_escaped(next.results, "Wrote " + quote(action.argument) + '\n');
        break;
    case Kind::append:
        print_action(output, "APPEND", action.argument);
        workspace.append(action.argument, action.content);
        append_escaped(next.results, "Appended to " + quote(action.argument) + '\n');
        break;
    case Kind::read: {
        print_action(output, "READ", action.argument);
        const auto file = workspace.read(action.argument, action.offset, action.limit);
        append_block(next.results, "READ", file.content, action.argument);
        if (action.offset != 0 || file.next_offset) {
            append_escaped(next.results, std::format("Read page for {} at byte offset {}.\n",
                                                    quote(action.argument), action.offset));
        }
        if (file.next_offset) {
            next.results += std::format("For the next page, use size=\"{}\" offset=\"{}\" after the same quoted path.\n",
                                        action.limit, *file.next_offset);
        }
        break;
    }
    case Kind::execute: {
        print_action(output, "EXEC", action.argument);
        const auto command = workspace.execute(action.argument);
        throw_if_interrupted();
        if (command.exit_status != 0) {
            next.results += std::format("EXEC returned nonzero status {}. Check stderr and verify expected output files.\n",
                                        command.exit_status);
        }
        const auto header_suffix = std::format("=>\"{}\", stderr={}", command.exit_status,
                                               quote(command.stderr_output, /*single_line=*/true));
        append_block(next.results, "EXEC", command.stdout_output, action.argument, header_suffix);
        break;
    }
    case Kind::say:
        workspace.record("assistant", action.content);
        output << action.content << (action.content.ends_with('\n') ? "" : "\n") << std::flush;
        break;
    case Kind::thought:
        print_thought(output, action.content);
        next.thoughts += action.content;
        if (!next.thoughts.ends_with('\n')) {
            next.thoughts += '\n';
        }
        workspace.record("thought", action.content);
        break;
    case Kind::yield:
        break;
    }
}

}  // namespace

void run_task(const Workspace& workspace, const Inference& infer, const std::string& task,
              std::ostream& output, std::ostream& errors, bool verbose) {
    constexpr int maximum_steps = 128;
    throw_if_interrupted();
    workspace.record("user", task);
    Step previous;
    for (int step = 0; step < maximum_steps; ++step) {
        const auto context = request_context(workspace, task, previous);
        std::string correction;
        std::vector<Action> actions;
        for (int retry = 0; actions.empty(); ++retry) {
            if (step != 0 || retry != 0) {
                std::this_thread::sleep_for(std::chrono::seconds{1});
            }
            throw_if_interrupted();
            const auto request = context + correction;
            if (verbose) {
                workspace.append(".work/.verbose", std::format("//////////////////// REQ:\n{}\n{}", instructions, request));
            }
            const auto reply = infer(instructions, request);
            if (verbose) {
                workspace.append(".work/.verbose", std::format("//////////////////// RESP:\n{}{}", reply,
                                                                reply.ends_with('\n') ? "" : "\n"));
            }
            throw_if_interrupted();
            try {
                actions = parse_actions(reply);
            } catch (const ProtocolError& error) {
                if (retry >= 2) {
                    throw std::runtime_error(std::string("Could not parse model actions: ") + error.what());
                }
                correction.clear();
                append_escaped(correction, std::string("Reply format error: ") + error.what() +
                               ". Reissue the complete batch using action markers.\n");
            }
        }
        Step next;
        for (const auto& action : actions) {
            throw_if_interrupted();
            if (action.kind == Kind::yield) {
                return;
            }
            try {
                perform(workspace, action, next, output);
            } catch (const Interrupted&) {
                throw;
            } catch (const std::exception& error) {
                errors << "Action failed: " << error.what() << '\n';
                const auto message = std::string("Action failed: ") + error.what() + '\n';
                if (action.kind == Kind::read) {
                    append_block(next.results, "READ", message, action.argument);
                } else {
                    append_escaped(next.results, "For " + quote(action.argument) + ": " + message);
                }
            }
        }
        previous = std::move(next);
    }
    throw std::runtime_error(std::format("The model reached {} steps without yielding", maximum_steps));
}

}  // namespace my
