#include "assistant.hpp"
#include "interrupt.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <utility>

#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <toml++/toml.hpp>

namespace my {
namespace {

using Json = nlohmann::json;

bool transient_transfer_error(CURLcode code) {
    switch (code) {
    case CURLE_HTTP2:
    case CURLE_HTTP2_STREAM:
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_RESOLVE_PROXY:
    case CURLE_COULDNT_CONNECT:
    case CURLE_OPERATION_TIMEDOUT:
    case CURLE_PARTIAL_FILE:
    case CURLE_GOT_NOTHING:
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
        return true;
    default:
        return false;
    }
}

constexpr std::string_view chatgpt_base = "https://chatgpt.com/backend-api/";
constexpr std::string_view api_url = "https://api.openai.com/v1/responses";

struct Credentials {
    std::string url;
    std::string token;
    std::string account;
};

std::string chatgpt_url(const fs::path& config) {
    std::string base(chatgpt_base);
    if (fs::exists(config)) {
        try {
            base = toml::parse_file(config.string())["chatgpt_base_url"].value_or(base);
        } catch (const toml::parse_error&) {
            throw std::runtime_error("Could not parse .codex/config.toml");
        }
    }
    while (base.ends_with('/')) {
        base.pop_back();
    }

    // Only send saved ChatGPT OAuth tokens to HTTPS ChatGPT backend origins.
    const auto host_start = std::string_view("https://").size();
    const auto path_start = base.find('/', host_start);
    if (!base.starts_with("https://") || path_start == std::string::npos ||
        base.find_first_of("@?#\\") != std::string::npos) {
        throw std::runtime_error("Expected an HTTPS ChatGPT backend in .codex/config.toml");
    }
    const auto host = std::string_view(base).substr(host_start, path_start - host_start);
    if ((host != "chatgpt.com" && !host.ends_with(".chatgpt.com")) ||
        !std::ranges::all_of(host, [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.';
        }) || base.contains('\0')) {
        throw std::runtime_error("The ChatGPT credential endpoint must use a chatgpt.com host");
    }
    if (base.ends_with("/codex/responses")) {
        return base;
    }
    return base.ends_with("/codex") ? base + "/responses" : base + "/codex/responses";
}

Credentials load_credentials(const fs::path& codex_home) {
    const auto auth_path = codex_home / "auth.json";
    std::ifstream auth_file(auth_path);
    if (!auth_file) {
        throw std::runtime_error("Could not open Codex credentials at " + auth_path.string());
    }
    const auto auth = Json::parse(auth_file, nullptr, false);
    if (!auth.is_object()) {
        throw std::runtime_error("Could not parse .codex/auth.json");
    }
    const auto expected = [](const Json& object, const char* key) {
        const auto it = object.find(key);
        if (it == object.end() || !it->is_string()) {
            return std::string{};
        }
        auto value = it->get<std::string>();
        if (value.find_first_of("\r\n") != std::string::npos || value.contains('\0')) {
            throw std::runtime_error("Unexpected newline or NUL in .codex credentials");
        }
        return value;
    };
    const auto mode = expected(auth, "auth_mode");
    if (mode == "chatgpt" || mode == "chatgptAuthTokens" || (mode.empty() && auth.contains("tokens"))) {
        const auto& tokens = auth.at("tokens");
        auto token = expected(tokens, "access_token");
        if (token.empty()) {
            throw std::runtime_error("Missing ChatGPT access token in .codex/auth.json");
        }
        return {chatgpt_url(codex_home / "config.toml"), std::move(token), expected(tokens, "account_id")};
    }
    if (mode.empty() || mode == "apikey" || mode == "api_key") {
        auto key = expected(auth, "OPENAI_API_KEY");
        if (!key.empty()) {
            return {std::string(api_url), std::move(key), {}};
        }
    }
    throw std::runtime_error("Expected a saved ChatGPT login or OpenAI API key in .codex/auth.json");
}

std::string completed_text(const Json& response) {
    if (!response.is_object() || response.value("status", "completed") != "completed" ||
        (response.contains("error") && !response["error"].is_null())) {
        throw std::runtime_error("The model returned an incomplete or failed response");
    }
    std::string text;
    for (const auto& item : response.value("output", Json::array())) {
        if (item.value("type", "") == "message") {
            for (const auto& content : item.value("content", Json::array())) {
                if (content.value("type", "") == "output_text") {
                    text += content.value("text", "");
                }
            }
        }
    }
    return text;
}

class CurlRuntime {
public:
    CurlRuntime() {
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
            throw std::runtime_error("Could not initialize libcurl");
        }
    }
    ~CurlRuntime() { curl_global_cleanup(); }
};

class Headers {
public:
    Headers() = default;
    ~Headers() { curl_slist_free_all(list_); }
    Headers(const Headers&) = delete;
    Headers& operator=(const Headers&) = delete;

    void add(const std::string& value) {
        auto* added = curl_slist_append(list_, value.c_str());
        if (!added) {
            throw std::bad_alloc();
        }
        list_ = added;
    }

    [[nodiscard]] curl_slist* get() const { return list_; }

private:
    curl_slist* list_ = nullptr;
};

std::size_t receive(char* data, std::size_t size, std::size_t count, void* destination) noexcept {
    constexpr std::size_t maximum = 8 * 1024 * 1024;
    auto& response = *static_cast<std::string*>(destination);
    const auto length = size * count;
    if (length > maximum - response.size()) {
        return 0;
    }
    try {
        response.append(data, length);
        return length;
    } catch (...) {
        return 0;
    }
}

}  // namespace

std::string response_text(std::string_view payload) {
    const auto first = payload.find_first_not_of(" \t\r\n");
    if (first != std::string_view::npos && payload[first] == '{') {
        const auto text = completed_text(Json::parse(payload));
        if (!text.empty()) {
            return text;
        }
    } else {
        std::string data;
        std::string complete;
        std::string deltas;
        const auto dispatch = [&] {
            if (data.empty() || data == "[DONE]") {
                data.clear();
                return;
            }
            const auto event = Json::parse(data);
            data.clear();
            const auto type = event.value("type", "");
            if (type == "response.output_text.delta") {
                deltas += event.value("delta", "");
            } else if (type == "response.completed") {
                complete = completed_text(event.at("response"));
                if (complete.empty()) {
                    complete = deltas;
                }
            } else if (type == "response.failed" || type == "response.incomplete" || type == "error") {
                throw std::runtime_error("The model returned an incomplete or failed response");
            }
        };
        while (!payload.empty()) {
            const auto newline = payload.find('\n');
            auto line = payload.substr(0, newline);
            payload.remove_prefix(newline == std::string_view::npos ? payload.size() : newline + 1);
            if (line.ends_with('\r')) {
                line.remove_suffix(1);
            }
            if (line.empty()) {
                dispatch();
            } else if (line.starts_with("data:")) {
                line.remove_prefix(5);
                if (line.starts_with(' ')) {
                    line.remove_prefix(1);
                }
                if (!data.empty()) {
                    data += '\n';
                }
                data.append(line);
            }
        }
        dispatch();
        if (!complete.empty()) {
            return complete;
        }
    }
    throw TransientResponseError("The model returned no completed text to parse");
}

Responses::Responses(fs::path codex_home, std::string_view effort, std::string_view model)
    : codex_home_(std::move(codex_home)), effort_(effort), model_(model) {
    if (model.empty() || model.starts_with('-') || model.find_first_of(" \t\r\n\f\v") != std::string_view::npos) {
        throw std::invalid_argument("--model expects a model name, for example " + std::string(default_model));
    }
    if (effort != "low" && effort != "medium" && effort != "high" && effort != "xhigh" && effort != "max") {
        throw std::invalid_argument("--reasoning expects low, medium, high, xhigh or max");
    }
}

std::string Responses::request_body(std::string_view instructions, std::string_view context) const {
    const Json request{
        {"model", model_}, {"instructions", instructions}, {"stream", true}, {"store", false},
        {"reasoning", {{"effort", effort_}}},
        {"input", Json::array({Json{{"role", "user"}, {"content", context}}})},
        {"tools", Json::array()}, {"tool_choice", "auto"}, {"parallel_tool_calls", true},
    };
    return request.dump(-1, ' ', false, Json::error_handler_t::replace);
}

std::string Responses::operator()(std::string_view instructions, std::string_view context) const {
    static const CurlRuntime runtime;
    // A shared login can change while the request is in flight.
    const auto auth_path = codex_home_ / "auth.json";
    std::error_code ec;
    const auto auth_modified = fs::last_write_time(auth_path, ec);
    const auto credentials = load_credentials(codex_home_);
    const auto body = request_body(instructions, context);
    Headers headers;
    headers.add("Content-Type: application/json");
    headers.add("Accept: text/event-stream");
    headers.add("Authorization: Bearer " + credentials.token);
    if (!credentials.account.empty()) {
        headers.add("ChatGPT-Account-Id: " + credentials.account);
    }

    std::string response;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> client(curl_easy_init(), curl_easy_cleanup);
    if (!client) {
        throw std::runtime_error("Could not create HTTPS client");
    }
    curl_easy_setopt(client.get(), CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(client.get(), CURLOPT_URL, credentials.url.c_str());
    curl_easy_setopt(client.get(), CURLOPT_USERAGENT, "my-assistant/0.1");
    curl_easy_setopt(client.get(), CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(client.get(), CURLOPT_POSTFIELDS, body.data());
    curl_easy_setopt(client.get(), CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    curl_easy_setopt(client.get(), CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(client.get(), CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(client.get(), CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(client.get(), CURLOPT_TIMEOUT, 180L);
    curl_easy_setopt(client.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(client.get(), CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(client.get(), CURLOPT_XFERINFOFUNCTION, +[](void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        return interrupt_pending() ? 1 : 0;
    });
    if (const auto* certificates = std::getenv("SSL_CERT_FILE")) {
        curl_easy_setopt(client.get(), CURLOPT_CAINFO, certificates);
    }
    const auto code = curl_easy_perform(client.get());
    throw_if_interrupted();
    if (code != CURLE_OK) {
        const auto message = std::string("Responses HTTPS request failed: ") + curl_easy_strerror(code);
        if (transient_transfer_error(code)) {
            throw TransientResponseError(message);
        }
        throw std::runtime_error(message);
    }
    long status = 0;
    curl_easy_getinfo(client.get(), CURLINFO_RESPONSE_CODE, &status);
    if (status < 200 || status >= 300) {
        auto error = "Responses endpoint returned HTTP " + std::to_string(status);
        if (status == 408 || status == 500 || status == 502 || status == 503 || status == 504) {
            throw TransientResponseError(error);
        }
        if (status == 401) {
            if (credentials.url == api_url) {
                throw std::runtime_error(error + ". Check the API key in " + auth_path.string());
            }
            throw AuthenticationError(auth_path, auth_modified);
        }
        throw std::runtime_error(error);
    }
    return response_text(response);
}

}  // namespace my
