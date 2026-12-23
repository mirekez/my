# my

`my` is a C++23 command-line coding assistant that defaults to `gpt-6.3-astra`. It keeps plans and chat in `.work/control`, code and experiments in `.work/code`, distilled notes in `.work/knowledge`, and command logs in `.work/logs`.

## Build and start

Use Conda on Linux. From the project directory, build and start the chat with these commands.

```bash
conda env update --prefix ./.conda --file environment.yml
conda activate ./.conda
cmake -S . -B build -G "Unix Makefiles" -DCMAKE_PREFIX_PATH="$CONDA_PREFIX"
make -C build
ctest --test-dir build --output-on-failure
./build/my
```

If Conda's global cache is read-only, set `XDG_CACHE_HOME` and `CONDA_PKGS_DIRS` to writable directories for the environment update.

If `build/` was configured with Ninja, add `--fresh` to the CMake command above once to generate Makefiles in the same directory.

`my` looks for `.codex/auth.json` in the launch directory and then in its parents, starting with the closest. This lets you run `./my` directly from `build/` using the project's credentials. It reads the saved ChatGPT access token and account ID and uses Codex's Responses endpoint. If the selected `.codex/config.toml` specifies a `chatgpt_base_url`, `my` accepts HTTPS hosts on `chatgpt.com`. It also supports an OpenAI API key saved in `auth.json`. [How Codex sends model requests](https://openai.com/index/unrolling-the-codex-agent-loop/)

On HTTP 401 with a ChatGPT login, `my` waits one second, rereads the shared `auth.json` and retries the pending request once. If the server rejects it again, interactive chat keeps that request in memory and retries when Codex updates the file. Press Enter to retry immediately or Ctrl+C to cancel. Completed commands are never replayed by a request retry. Piped input and `--once` stop after the automatic retry. API key rejections fail immediately. [Codex manages login renewal](https://developers.openai.com/codex/auth/) and `my` never writes the login file.

## Create a calculator

Use `--once` for one request or start the chat for follow-up requests. `--workspace` selects an existing directory for file actions, commands, and `.work`. The workspace defaults to the launch directory, and credential lookup starts there regardless of `--workspace`.

Use `--model NAME` to select a model for the entire session, including automatic follow-ups and retries. For example, run `./build/my --model gpt-6.2-sol --reasoning high` to use the previous default. The selected model must be available to your account and support the requested reasoning effort.

Use `--reasoning` to set the model's [reasoning effort](https://developers.openai.com/api/docs/guides/reasoning) for every request in the session. The available levels are `low`, `medium`, `high` (default), `xhigh` and `max`. Higher levels can take longer and use more tokens. For example, run `./build/my --workspace build/calculator-demo --reasoning medium` to reduce the effort for a session. This sets the Responses API field `reasoning.effort`. The `THOUGHT` blocks remain visible progress notes that the assistant passes to the next step.

The interactive prompt uses GNU Readline. Enter inserts a newline, and Shift+Enter or Alt+Enter submits the prompt. Use Alt+Enter on terminals that send the same key sequence for Enter and Shift+Enter. Submit `/quit` or send EOF to exit. Piped input submits one task per line.

Use Up and Down to recall and edit previous prompts, or Ctrl+R to search backward. Each multiline prompt is one history entry. When you reopen a workspace, Readline loads its saved user messages from `.work/control`.

Ctrl+C cancels the active command or clears the current prompt. The chat returns to the prompt after cancellation. Press Ctrl+C twice within two seconds to exit the assistant.

Each task can run for up to 1,024 steps. Each `my` process starts at most 10 model requests per second, spacing them at least 100 ms apart across tasks and retries. Time spent waiting for a response or running commands counts toward that interval.

If an HTTP/2 stream breaks or a temporary network or server error interrupts a model request, `my` retries the same request after one second and again after two seconds. Each attempt uses a fresh connection. Only a completed reply can trigger actions. Ctrl+C cancels the retry wait.

The terminal shows each `THOUGHT` block as a `*` bullet and displays `SAY` as plain message text. File actions and `EXEC` appear as one-line `-` bullets followed by a blank line. `YIELD` returns to the prompt silently.

Use `--verbose` to append the full prompt and each model reply to `.work/.verbose` in the selected workspace. The log uses `//////////////////// REQ:` and `//////////////////// RESP:` on separate lines, including for requests retried after a format error.

```bash
mkdir -p build/calculator-demo
./build/my --workspace build/calculator-demo --once \
  'Create calculator.cpp. Read expressions such as 12 / 4, support + - * /, and handle invalid input and division by zero. Build to .work/code/calculator, run tests, then summarize the result.'
printf '12 / 4\n' | build/calculator-demo/.work/code/calculator
```

## Model protocol

The predefined intro lives in [`src/assistant.cpp`](src/assistant.cpp). The request text uses `<<<CHAT BEGIN>>>` and `<<<CHAT END>>>` for the current task, four channel blocks for the latest 100 filenames per channel, and `THOUGHT`, `READ`, and `EXEC` blocks for the previous step. `nlohmann/json.hpp` is used in `responses.cpp` for saved credentials and the Responses API wire format.

Every request also includes automatic `READ` results for the ten newest user messages in `.work/control` (including the current task) and all saved thoughts between the oldest and newest of those messages. With fewer than ten user messages, the window starts at the first one. The latest saved assistant reply (`SAY`) is included even if it falls outside that window. The assistant uses the UTC timestamps in the filenames and reads both `.md` and legacy `.txt` files. The 100-file inventory limit does not apply to these reads. Each file uses the usual 64 KiB first page and continuation hint. A matching explicit `READ` already in the request counts toward this history.

A reply can overwrite or append files, request reads, run Bash commands, carry forward notes, show a message, and yield. Text on the line immediately after an opening marker starts the body. Closing a file block inline preserves a file without a final newline. Escape a literal `<<<` inside a body with three backslashes (`\\\<<<`).

Request a file with `<<<READ BEGIN "path">>>` or use its channel marker, such as `<<<CODE BEGIN "filename">>>`. To page through a file, use `<<<READ BEGIN "path" size="32768" page="1" offset="0">>>`. `page` is zero-based, and the read starts at `offset + page * size`. All three parameters are optional. The default size is 64 KiB, the maximum is 256 KiB, and `page` and `offset` default to zero. The older `limit` spelling is an alias for `size`.

Every `READ` result includes `size`, `page`, and the original base `offset` in the opening marker, with defaults filled in. The size is the requested byte count, even when fewer bytes remain at the end of the file.

For a short command, use `<<<EXEC BEGIN "pwd">>>`. Inside the quoted argument, use real line breaks or `\n` for newlines. Escape double quotes as `\"` and backslashes as `\\`. A malformed marker triggers a retry of the whole reply before any actions run.

For multiline commands, write Bash directly in an `EXEC` body. A trailing `\` continues a command on the next line. Separate commands run together in one `( ... )` group, share shell variables and produce a single result with the last command’s exit status.

```text
<<<EXEC BEGIN limit="32768">>>
name="example"
printf '%s\n' \
    "$name" > .work/logs/example.log
cat .work/logs/example.log
<<<EXEC END>>>
```

The optional `limit` sets the number of bytes returned from each stream independently. It defaults to 32 KiB (32768 bytes) and accepts positive integer byte counts. The quoted form also accepts it, for example `<<<EXEC BEGIN "pwd" limit="1024">>>`.

Command results open with a marker such as `<<<EXEC BEGIN "exit 7"=>"7", stderr="", limit="32768">>>`. The header echoes the original command and stderr on one line, escaping double quotes, backslashes, and control characters. A nonzero exit status also produces a notice before the marker. The body contains only stdout.

When output exceeds the limit, the model receives the first bytes and the header includes the full command log path in `log`. For each truncated stream, `stdout_bytes` or `stderr_bytes` gives its total size. Pass `stdout_offset` or `stderr_offset` as the byte offset in a `READ` of that log with `page="0"` to resume at the first omitted byte.

Each user message, `SAY` block and `THOUGHT` block gets its own `.md` file in `.work/control`, with a UTC timestamp and up to its first 40 words in the filename. Thought filenames follow the pattern `<UTC-timestamp>-thought_<first 40 words>_<PID>.md`. Each preview uses up to 380 bytes or as much as the filesystem allows after the timestamp, role and suffix. Prompt history also reads older `.txt` user messages.

Previews preserve spaces between words, including repeated spaces. A slash `/` becomes `~` and a literal `~` becomes `~~`. For portability, `\`, `:`, `*`, `?`, `"`, `<`, `>`, `|` and ASCII control characters such as tabs and newlines become `-`. These substitutions apply only to filenames. Quote paths containing spaces when using them in shell commands.

Bash runs from the workspace with the environment and filesystem permissions inherited from `my`, including the active Conda toolchain. Commands can access paths outside the workspace such as `/tmp`. Each `EXEC` waits for the foreground Bash command to exit.

For Git workspaces with an SSH remote, `my` uses an inherited SSH agent when it has identities loaded. Otherwise, `my` starts an OpenSSH agent for the session and loads your default SSH keys with `ssh-add`. `EXEC` uses the agent socket and can read your `known_hosts` file for host verification.
