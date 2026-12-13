# my

`my` is a C++23 command-line coding assistant that uses `gpt-6.2-sol`. It keeps plans and chat in `.work/control`, code and experiments in `.work/code`, distilled notes in `.work/knowledge`, and command logs in `.work/logs`.

## Build and start

Use Conda on Linux with Landlock ABI 3 or later for command execution. From the project directory, build and start the chat with these commands.

```bash
conda env update --prefix ./.conda --file environment.yml
conda activate ./.conda
cmake -S . -B build -G Ninja -DCMAKE_PREFIX_PATH="$CONDA_PREFIX"
cmake --build build
ctest --test-dir build --output-on-failure
./build/my
```

If Conda's global cache is read-only, set `XDG_CACHE_HOME` and `CONDA_PKGS_DIRS` to writable directories for the environment update.

Start `my` from the directory containing `.codex/auth.json`. It reads the saved ChatGPT access token and account ID and uses Codex's Responses endpoint. If `.codex/config.toml` specifies a `chatgpt_base_url`, `my` accepts HTTPS hosts on `chatgpt.com`. It also supports an OpenAI API key saved in `auth.json`. If the ChatGPT login expires, refresh it using Codex and rerun the request. [How Codex sends model requests](https://openai.com/index/unrolling-the-codex-agent-loop/)

## Create a calculator

Use `--once` for one request or start the chat for follow-up requests. `/quit` exits the chat. `--workspace` selects an existing directory for file actions, commands, and `.work`, while credentials come from the launch directory.

```bash
mkdir -p build/calculator-demo
./build/my --workspace build/calculator-demo --once \
  'Create calculator.cpp. Read expressions such as 12 / 4, support + - * /, and handle invalid input and division by zero. Build to .work/code/calculator, run tests, then summarize the result.'
printf '12 / 4\n' | build/calculator-demo/.work/code/calculator
```

## Model protocol

The predefined intro lives in [`src/assistant.cpp`](src/assistant.cpp). The request text uses `<<<CHAT BEGIN>>>` and `<<<CHAT END>>>` for the current task, four channel blocks for the latest 100 filenames per channel, and `THOUGHTS`, `READ`, and `EXEC` blocks for the previous step. `nlohmann/json.hpp` is used in `responses.cpp` for saved credentials and the Responses API wire format.

A reply can overwrite or append files, request reads, run Bash commands, carry forward notes, show a message, and yield. Text on the line immediately after an opening marker starts the body. Closing a file block inline preserves a file without a final newline. Escape a literal `<<<` inside a body with three backslashes (`\\\<<<`).

Request a file with `<<<READ BEGIN "path">>>` or use its channel marker, such as `<<<CODE BEGIN "filename">>>`. A read can specify a byte range with `<<<READ BEGIN "path" offset=65536 limit=65536>>>`. Command results open with a marker such as `<<<EXEC BEGIN "exit 7"=>"7">>>`. The body includes a log path and inline output when it fits within 8 KiB.

Chat messages are stored with UTC timestamps and up to their first 20 words in the filenames. Bash runs from the workspace with the active Conda toolchain. When the credentials directory is alongside `.work`, use `.work/code` or an existing project subdirectory for shell-generated files. `WRITE` and `APPEND` can save source files directly at the workspace root.
