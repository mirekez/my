# my

`my` is a C++23 command-line coding assistant that uses `gpt-6.2-sol`. It keeps plans and chat in `.work/control`, code and experiments in `.work/code`, distilled notes in `.work/knowledge`, and command logs in `.work/logs`.

## Build and start

Use Conda on Linux with Landlock ABI 3 or later for command execution. From the project directory, build and start the chat with these commands.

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

`my` looks for `.codex/auth.json` in the launch directory and then in its parents, starting with the closest. This lets you run `./my` directly from `build/` using the project's credentials. It reads the saved ChatGPT access token and account ID and uses Codex's Responses endpoint. If the selected `.codex/config.toml` specifies a `chatgpt_base_url`, `my` accepts HTTPS hosts on `chatgpt.com`. It also supports an OpenAI API key saved in `auth.json`. If the ChatGPT login expires, refresh it using Codex and rerun the request. [How Codex sends model requests](https://openai.com/index/unrolling-the-codex-agent-loop/)

## Create a calculator

Use `--once` for one request or start the chat for follow-up requests. `/quit` exits the chat. `--workspace` selects an existing directory for file actions, commands, and `.work`. The workspace defaults to the launch directory, and credential lookup starts there regardless of `--workspace`.

Within a task, `my` pauses for one second before each automatic follow-up request, including format retries.

Use `--verbose` to append the full prompt and each model reply to `.verbose` in the selected workspace. The log uses `//////////////////// REQ:` and `//////////////////// RESP:` on separate lines, including for requests retried after a format error.

```bash
mkdir -p build/calculator-demo
./build/my --workspace build/calculator-demo --once \
  'Create calculator.cpp. Read expressions such as 12 / 4, support + - * /, and handle invalid input and division by zero. Build to .work/code/calculator, run tests, then summarize the result.'
printf '12 / 4\n' | build/calculator-demo/.work/code/calculator
```

## Model protocol

The predefined intro lives in [`src/assistant.cpp`](src/assistant.cpp). The request text uses `<<<CHAT BEGIN>>>` and `<<<CHAT END>>>` for the current task, four channel blocks for the latest 100 filenames per channel, and `THOUGHT`, `READ`, and `EXEC` blocks for the previous step. `nlohmann/json.hpp` is used in `responses.cpp` for saved credentials and the Responses API wire format.

A reply can overwrite or append files, request reads, run Bash commands, carry forward notes, show a message, and yield. Text on the line immediately after an opening marker starts the body. Closing a file block inline preserves a file without a final newline. Escape a literal `<<<` inside a body with three backslashes (`\\\<<<`).

Request a file with `<<<READ BEGIN "path">>>` or use its channel marker, such as `<<<CODE BEGIN "filename">>>`. To page through a file, use `<<<READ BEGIN "path" size="32768" page="1" offset="0">>>`. `page` is zero-based, and the read starts at `offset + page * size`. All three parameters are optional. The default size is 64 KiB, the maximum is 256 KiB, and `page` and `offset` default to zero. The older `limit` spelling is an alias for `size`.

Command results open with a marker such as `<<<EXEC BEGIN "exit 7"=>"7", stderr="">>>`. The marker carries up to 8 KiB of stderr with escaped line breaks. The body contains only stdout when it fits within 8 KiB. The full log records stdout followed by a labeled stderr section.

Each user message and `SAY` block gets its own file in `.work/control`, with a UTC timestamp and up to its first 20 words in the filename. Each `THOUGHT` block also gets its own file there. The filename starts with `thought_` followed by up to its first 10 words, and the file contains the full block body.

Bash runs from the workspace with the active Conda toolchain. When the credentials directory is alongside `.work`, use `.work/code` or an existing project subdirectory for shell-generated files. `WRITE` and `APPEND` can save source files directly at the workspace root.
