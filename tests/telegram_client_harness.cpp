#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

#include "cJSON.h"
#include "common/telegram.h"
#include "esp_http_client.h"

namespace {
bool allow_http = false;
}

struct HttpClient {
    esp_http_client_config_t config;
    std::string content_type;
    std::string body;
    std::string response;
    size_t body_size = 0;
    size_t read_offset = 0;
    int status = 0;
};

HttpClient *esp_http_client_init(const esp_http_client_config_t *config) {
    assert(allow_http);
    assert(std::string_view(config->host) == "api.telegram.org");
    assert(config->transport_type == HTTP_TRANSPORT_OVER_SSL);
    assert(config->method == HTTP_METHOD_POST);
    assert(config->crt_bundle_attach && config->disable_auto_redirect);
    return new HttpClient{*config, {}, {}, {}};
}

esp_err_t esp_http_client_set_header(HttpClient *client, const char *name, const char *value) {
    assert(std::string_view(name) == "Content-Type");
    client->content_type = value;
    return ESP_OK;
}

esp_err_t esp_http_client_open(HttpClient *client, int length) {
    client->body_size = length;
    return ESP_OK;
}

int esp_http_client_write(HttpClient *client, const char *data, int length) {
    const int count = std::min(length, 513);  // Exercise partial writes.
    client->body.append(data, count);
    return count;
}

int64_t esp_http_client_fetch_headers(HttpClient *client) {
    assert(client->body.size() == client->body_size);
    std::cout << "request\n" << client->config.path << '\n' << client->content_type
              << '\n' << client->body.size() << '\n';
    std::cout.write(client->body.data(), client->body.size());
    std::cout.flush();

    std::string status;
    if (!std::getline(std::cin, status) || !std::getline(std::cin, client->response)) return -1;
    client->status = std::stoi(status);
    if (client->status == 0) return -ESP_ERR_HTTP_EAGAIN;
    // Simulate a chunked response with its entire body already cached by the HTTP parser.
    return 0;
}

int esp_http_client_read(HttpClient *client, char *buffer, int length) {
    const size_t count = std::min<size_t>(length, client->response.size() - client->read_offset);
    std::memcpy(buffer, client->response.data() + client->read_offset, count);
    client->read_offset += count;
    return count;
}

bool esp_http_client_is_complete_data_received(HttpClient *) {
    return true;
}

int esp_http_client_get_status_code(HttpClient *client) {
    return client->status;
}

void esp_http_client_cleanup(HttpClient *client) {
    delete client;
}

void print_json(cJSON *json) {
    const std::unique_ptr<cJSON, decltype(&cJSON_Delete)> object(json, cJSON_Delete);
    const std::unique_ptr<char, decltype(&cJSON_free)> serialized(cJSON_PrintUnformatted(json),
                                                                cJSON_free);
    std::cout << serialized.get() << '\n';
}

int main(int argc, char **argv) {
    if (argc != 7) return 2;
    std::string bot_token;
    if (!std::getline(std::cin, bot_token)) return 2;
    allow_http = !bot_token.empty();
    const common::Telegram telegram(bot_token, std::stoll(argv[2]));
    const std::string_view action(argv[1]);
    int64_t value = std::stoll(argv[4]);
    const bool silent = std::string_view(argv[5]) == "1";
    common::TelegramResult result;
    std::string username;
    common::TelegramCommandBatch batch;

    if (action == "create" || action == "migrate") {
        auto thread = static_cast<int32_t>(value);
        result = telegram.create_topic(argv[3], thread);
        value = action == "migrate" ? result.migrate_to_chat_id : thread;
    } else if (action == "send" || action == "send_id") {
        int32_t message_id = 0;
        result = telegram.send_message(argv[3], value, silent,
                                       action == "send_id" ? &message_id : nullptr);
        if (action == "send_id") value = message_id;
    } else if (action == "delete") {
        result = telegram.delete_message(value);
    } else if (action == "photo" || action == "video" || action == "document") {
        const auto close_file = [](FILE *handle) { fclose(handle); };
        std::unique_ptr<FILE, decltype(close_file)> file(fopen(argv[6], "rb"), close_file);
        if (!file || fseek(file.get(), 0, SEEK_END) != 0) return 2;
        const auto length = ftell(file.get());
        if (length < 0 || fseek(file.get(), 0, SEEK_SET) != 0) return 2;
        const auto filename = std::filesystem::path(argv[6]).filename().string();
        const common::TelegramMedia media{
            filename.c_str(), static_cast<size_t>(length),
            [](void *context, uint8_t *buffer, size_t capacity) {
                // Exercise a source that returns fewer bytes than requested.
                return fread(buffer, 1, std::min<size_t>(capacity, 509), static_cast<FILE *>(context));
            },
            file.get(),
        };
        if (action == "photo") result = telegram.send_photo(media, argv[3], value, silent);
        else if (action == "video") result = telegram.send_video(media, argv[3], value, silent);
        else result = telegram.send_document(media, argv[3], value, silent);
    } else if (action == "identity") {
        result = telegram.get_bot_username(username);
    } else if (action == "discover") {
        result = telegram.discover_group(value);
    } else if (action == "poll") {
        result = telegram.poll_commands(argv[3], value, batch, std::stoi(argv[6]));
        value = batch.next_offset;
    } else {
        return 2;
    }

    std::cout << "result " << result.error << ' ' << result.http_status << ' '
              << result.retry_after_seconds << ' ' << value << '\n';
    if (action == "identity") print_json(cJSON_CreateString(username.c_str()));
    if (action == "poll") {
        auto *commands = cJSON_CreateArray();
        for (const auto &command : batch.commands) {
            auto *item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "update_id", command.update_id);
            cJSON_AddNumberToObject(item, "sender_id", command.sender_id);
            cJSON_AddNumberToObject(item, "thread_id", command.thread_id);
            cJSON_AddStringToObject(item, "name", command.name.c_str());
            cJSON_AddStringToObject(item, "arguments", command.arguments.c_str());
            cJSON_AddItemToArray(commands, item);
        }
        print_json(commands);
    }
}
