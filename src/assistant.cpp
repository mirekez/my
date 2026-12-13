#include "assistant.hpp"

#include <charconv>
#include <format>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <utility>

namespace my {
namespace {

constexpr std::string_view start_marker = "<<<==================================>>>";
constexpr std::string_view body_escape = R"(\\\)";
constexpr std::size_t default_read_bytes = 64 * 1024;
constexpr std::size_t maximum_read_bytes = 256 * 1024;

constexpr std::string_view instructions = R"(You are "my", a local coding assistant. Follow current_task.
This work request contains all details after a START marker: "<<<==================================>>>":
1. current work description from user between markers: <<<CHAT BEGIN>>> <<<CHAT END>>>
2. some portion of previous request answer, marked as <<<THOUGHTS BEGIN>>> <<<THOUGHTS END>>> in both directions
3. requested files contents, use markers: <<<READ BEGIN "path/filename">>>
4. requested commands answers, each between markers <<<EXEC BEGIN "bash command text"=>"return code">>> <<<EXEC END>>>
Use the following markers (as many as you need) in your answer according to your needs to fulfill a request inside CHAT marker.
1. overwrite files contents with markers <<<WRITE BEGIN "path/filename">>> <<<WRITE END>>>
2. append files contents with markers <<<APPEND BEGIN "path/filename">>> <<<APPEND END>>>
3. execute bash commands with markers <<<EXEC BEGIN "bash command text">>>
4. preserve your on-fly thoughts, top level TODO plan and fix what you already done with markers <<<THOUGHT BEGIN>>> <<<THOUGHT END>>>
5. say something to user in chat with marker <<<SAY BEGIN>>> <<<SAY END>>>
6. yield control to the user (stop work loop) when you think task is finished or there is a question or uncertainty: <<<YIELD>>>
You should use the following folders with files containing results of work:
1. .work/control/ - for writing files with chat from user and answers to him, dont write full sources, large parts or full logs directly here
2. .work/code/ - save here temporary found, grepped, generated or selected code fragments during the work which are not deliveder source code parts
3. .work/knowledge/ - save here only knowledge and experience about the project and decision making, as well as any research results/details/conclusions
4. .work/logs/ - place for logs or their filtered, grepped, found fragments or output directly produced by commands (if expected not small enough to include in EXEC marker)
Each request to you contains list of last 100 file names contained in each folder in markers, you can request them by need:
 <<<CONTROL BEGIN>>> <<<CONTROL END>>>,
 <<<CODE BEGIN>>> <<<CODE END>>>,
 <<<KNOWLEDGE BEGIN>>> <<<KNOWLEDGE END>>>,
 <<<LOGS BEGIN>>> <<<LOGS END>>>.
Using these markers in answer to that request you need to list all required files to see for next step of work (each filename in separate marker).
You create these files so use filenames containing purpose and idea of each file and contents hint to find needed files easier then.
Preceed each file name with short timestamp when create.
Open files only when relevant. Never access .codex/ folder.
Dont forget to preserve your top level plan and findings in THOUGHTS markers but more detailed research results better store in files in .work/knowledge/ folder.
Assistent will replace any <<< sequence in applied file/text body with \\\<<< and if you want to send this sequence inside body you can echo <<< with \\\ too.
Read returns marked file text with its path; optional byte offset and limit support paging. Bash runs from the workspace root and returns the exit status and a log path.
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

std::string quote(std::string_view value) {
    std::string text = "\"";
    for (char c : value) {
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
            if (tag == "READ BEGIN" && (suffix.starts_with("offset=") || suffix.starts_with("limit="))) {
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
    while (!options.empty()) {
        const auto space = options.find_first_of(" \t\r\n");
        const auto option = options.substr(0, space);
        const auto equal = option.find('=');
        const auto key = option.substr(0, equal);
        if (equal == std::string_view::npos || (key != "offset" && key != "limit")) {
            throw ProtocolError("Use offset=N and limit=N after the quoted read path");
        }
        const auto number = option.substr(equal + 1);
        std::size_t value{};
        const auto [end, error] = std::from_chars(number.data(), number.data() + number.size(), value);
        if (error != std::errc{} || end != number.data() + number.size()) {
            throw ProtocolError("Read offset and limit must be byte counts");
        }
        (key == "offset" ? action.offset : action.limit) = value;
        options = space == std::string_view::npos ? std::string_view{} : trim(options.substr(space));
    }
    if (action.offset > std::numeric_limits<std::ptrdiff_t>::max() - maximum_read_bytes ||
        action.limit == 0 || action.limit > maximum_read_bytes) {
        throw ProtocolError("Read offset is out of range or limit is outside 1 to 262144 bytes");
    }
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
        } else if ((tag == "SAY BEGIN" || tag == "THOUGHT BEGIN" || tag == "THOUGHTS BEGIN") &&
                   !marker.argument) {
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
                  std::optional<int> exit_status = std::nullopt) {
    text += std::format("<<<{} BEGIN", name);
    if (argument) {
        text += ' ';
        text += quote(*argument);
    }
    if (exit_status) {
        text += std::format("=>\"{}\"", *exit_status);
    }
    text += ">>>\n";
    append_escaped(text, body);
    text += std::format("<<<{} END>>>\n", name);
}

struct Step {
    std::string thoughts;
    std::string results;
};

std::string request_context(const Workspace& workspace, std::string_view task, const Step& previous) {
    auto context = std::format("{}\nUTC filename prefix: {}\n", start_marker, timestamp());
    append_block(context, "CHAT", task);
    if (!previous.thoughts.empty()) {
        append_block(context, "THOUGHTS", previous.thoughts);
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
            next.results += std::format("Request the next page with offset={} after the quoted path.\n", *file.next_offset);
        }
        break;
    }
    case Kind::execute: {
        const auto command = workspace.execute(action.argument);
        auto body = std::format("Log: {}\n", quote(command.log.string()));
        if (!command.output) {
            body += "Output is in the log. Use a READ marker to request it.\n";
        } else if (!command.output->empty()) {
            body += "Output:\n" + *command.output;
        }
        append_block(next.results, "EXEC", body, action.argument, command.exit_status);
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
        break;
    case Kind::yield:
        break;
    }
}

}  // namespace

void run_task(const Workspace& workspace, const Inference& infer, const std::string& task,
              std::ostream& output, std::ostream& errors) {
    workspace.record("user", task);
    Step previous;
    for (int step = 0; step < 32; ++step) {
        const auto context = request_context(workspace, task, previous);
        std::string correction;
        std::vector<Action> actions;
        for (int retry = 0; actions.empty(); ++retry) {
            const auto reply = infer(instructions, context + correction);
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
