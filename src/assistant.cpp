#include "assistant.hpp"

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
4. requested executions stdout output, each between markers <<<EXEC BEGIN "bash command text"=>"return code", stderr="stderr output">>> <<<EXEC END>>>
Use the following command markers (as many as you need) in your answer according to your needs to fulfill the work request inside CHAT marker.
1. overwrite files contents with: <<<WRITE BEGIN "path/filename">>> <<<WRITE END>>>
2. request reading of files contents: <<<READ BEGIN "path/filename" size="32768" page="N" offset="MMMM">>>
   READ returns up to size bytes starting at offset + page * size. The page is zero-based. The defaults are size=65536, page=0, and offset=0.
3. append files contents: <<<APPEND BEGIN "path/filename">>> <<<APPEND END>>>
4. run bash execs with: <<<EXEC BEGIN "bash command text">>>
5. preserve your on-fly thoughts, top level TODO plan and what you already done with markers <<<THOUGHT BEGIN>>> <<<THOUGHT END>>>
6. say something to user in chat with marker <<<SAY BEGIN>>> <<<SAY END>>>
7. yield control to the user (stop work loop) when you think task is finished or there is a question or uncertainty: <<<YIELD>>>
You should use the following folders with files representing independent channels containing intermediate results of work (to be selectively requested in context later):
1. .work/control/ - for files with chat messages from user and answers to him and model thoughts, you can only read, assistent writes chat and thoughts there itself
2. .work/code/ - save here temporary, found, grepped, generated or selected source code fragments during work (which are not delivered source code yet) - you can use them later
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
When you read and study existing source code or other files larger than 1kB - produce an 5% text compression of it containing all main functions names and syntax and compressed description and
save it into a preview file in .work/code/timestamp_path_echoed_to_source_filename_preview_short_resume_of_file to use this resume later instead of re-analysing of the whole file.
When you change source file dont forget to update preview file. Use size and page parameters of READ command marker when you really need to read a very large file or avoid limit or use paging.
When you need to check something in logs - check their size first and prefer grepping/rg until you sure you've got small enough output or you really need to see large log file.
Each time you're understanding relation between several blocks/modules/sources - write architecture preview text in .work/knowledge/timestamp_architecture_knowledge_description.
When you see that some part is successfully finished - add conclusion to THOUGHT. If you see some attempt is failed - add conclustions to THOUGHT together with ideas how to retry.
Assistent will replace any <<< sequence in applied file/text body with \\\<<< and if you want to send this sequence inside body you can echo <<< with \\\ too.
Each parameter in " " quotes escapes " or \ with \.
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

bool is_quoted_pair(std::string_view text) {
    return text.size() >= 2 && text.front() == '\\' && (text[1] == '"' || text[1] == '\\');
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
        if (is_quoted_pair(remaining)) {
            argument += remaining[1];
            remaining.remove_prefix(2);
            continue;
        }
        if (remaining.front() == '"') {
            const auto suffix = trim(remaining.substr(1));
            if (suffix.starts_with(">>>")) {
                text = suffix.substr(3);
                return {tag, std::move(argument), {}};
            }
            if (tag == "READ BEGIN") {
                const auto closing = suffix.find(">>>");
                if (closing != std::string_view::npos) {
                    text = suffix.substr(closing + 3);
                    return {tag, std::move(argument), trim(suffix.substr(0, closing))};
                }
            }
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
    for (auto pos = encoded.find(escaped_marker); pos != std::string_view::npos; pos = encoded.find(escaped_marker)) {
        body.append(encoded.substr(0, pos));
        body += "<<<";
        encoded.remove_prefix(pos + escaped_marker.size());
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
            actions.push_back({Kind::execute, take_argument(marker), {}});
            optional_end(text, "EXEC");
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

void perform(const Workspace& workspace, const Action& action, Step& next, std::ostream& output) {
    switch (action.kind) {
    case Kind::write:
        workspace.write(action.argument, action.content);
        append_escaped(next.results, "Wrote " + quote(action.argument) + '\n');
        break;
    case Kind::append:
        workspace.append(action.argument, action.content);
        append_escaped(next.results, "Appended to " + quote(action.argument) + '\n');
        break;
    case Kind::read: {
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
        const auto command = workspace.execute(action.argument);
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
    workspace.record("user", task);
    Step previous;
    for (int step = 0; step < 32; ++step) {
        const auto context = request_context(workspace, task, previous);
        std::string correction;
        std::vector<Action> actions;
        for (int retry = 0; actions.empty(); ++retry) {
            if (step != 0 || retry != 0) {
                std::this_thread::sleep_for(std::chrono::seconds{1});
            }
            const auto request = context + correction;
            if (verbose) {
                workspace.append(".verbose", std::format("//////////////////// REQ:\n{}\n{}", instructions, request));
            }
            const auto reply = infer(instructions, request);
            if (verbose) {
                workspace.append(".verbose", std::format("//////////////////// RESP:\n{}{}", reply,
                                                          reply.ends_with('\n') ? "" : "\n"));
            }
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
            if (action.kind == Kind::yield) {
                return;
            }
            try {
                perform(workspace, action, next, output);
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
    throw std::runtime_error("The model reached 32 steps without yielding");
}

}  // namespace my
