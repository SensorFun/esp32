#include "common/telegram.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string_view>
#include <strings.h>
#include <type_traits>
#include <utility>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "sdkconfig.h"

namespace common {
namespace {

constexpr int64_t max_telegram_id = (int64_t{1} << 52) - 1;
constexpr size_t max_response_size = 64 * 1024;
constexpr int request_timeout_ms = 5000;
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

int64_t integer(const cJSON *object, const char *key, int64_t limit = max_telegram_id) {
    const auto *item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsNumber(item)) return 0;
    const double value = item->valuedouble;
    if (!(value >= -limit && value <= limit) || value != std::trunc(value)) return 0;
    return static_cast<int64_t>(value);
}

int32_t positive_int(const cJSON *object, const char *key) {
    return static_cast<int32_t>(std::max<int64_t>(
        0, integer(object, key, std::numeric_limits<int32_t>::max())));
}

bool valid_chat(int64_t chat_id) {
    return chat_id != 0 && chat_id >= -max_telegram_id && chat_id <= max_telegram_id;
}

esp_err_t write_bytes(esp_http_client_handle_t client, std::string_view bytes) {
    while (!bytes.empty()) {
        const int written = esp_http_client_write(client, bytes.data(), bytes.size());
        if (written <= 0) return ESP_FAIL;
        bytes.remove_prefix(written);
    }
    return ESP_OK;
}

esp_err_t upload(esp_http_client_handle_t client, const TelegramMedia &media,
                 char *buffer, size_t capacity) {
    size_t remaining = media.size;
    while (remaining > 0) {
        const size_t wanted = std::min(remaining, capacity);
        const size_t count = media.read(media.context, reinterpret_cast<uint8_t *>(buffer), wanted);
        if (count == 0 || count > wanted) return ESP_ERR_INVALID_SIZE;
        const auto error = write_bytes(client, {buffer, count});
        if (error != ESP_OK) return error;
        remaining -= count;
    }
    return ESP_OK;
}

TelegramResult request(const std::string &bot_token, const char *method, const char *content_type,
                       std::string_view prefix, Json &reply, int timeout_ms = request_timeout_ms,
                       const TelegramMedia *media = nullptr, std::string_view suffix = {}) {
    // Keep the token in one URL path segment.
    if (bot_token.find_first_not_of("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                    "abcdefghijklmnopqrstuvwxyz:_-") != std::string::npos) {
        return {ESP_ERR_INVALID_ARG};
    }
    const size_t body_size = prefix.size() + (media ? media->size : 0) + suffix.size();
    if (body_size > std::numeric_limits<int>::max()) return {ESP_ERR_INVALID_SIZE};

    const std::string path = "/bot" + bot_token + "/" + method;
    esp_http_client_config_t config{};
    config.host = "api.telegram.org";
    config.path = path.c_str();
    config.transport_type = HTTP_TRANSPORT_OVER_SSL;
    config.method = HTTP_METHOD_POST;
    config.timeout_ms = timeout_ms;
    config.disable_auto_redirect = true;
    config.max_authorization_retries = -1;
#ifdef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    config.crt_bundle_attach = esp_crt_bundle_attach;
#else
    return {ESP_ERR_NOT_SUPPORTED};
#endif

    const std::unique_ptr<std::remove_pointer_t<esp_http_client_handle_t>,
                          decltype(&esp_http_client_cleanup)>
        client(esp_http_client_init(&config), esp_http_client_cleanup);
    if (!client) return {ESP_ERR_NO_MEM};

    esp_err_t error = esp_http_client_set_header(client.get(), "Content-Type", content_type);
    if (error == ESP_OK) error = esp_http_client_open(client.get(), body_size);
    if (error == ESP_OK) error = write_bytes(client.get(), prefix);
    char buffer[1024];
    if (error == ESP_OK && media) error = upload(client.get(), *media, buffer, sizeof(buffer));
    if (error == ESP_OK) error = write_bytes(client.get(), suffix);
    if (error != ESP_OK) return {error};

    const int64_t content_length = esp_http_client_fetch_headers(client.get());
    const int status = esp_http_client_get_status_code(client.get());
    if (content_length < 0) {
        return {content_length == -ESP_ERR_HTTP_EAGAIN ? ESP_ERR_TIMEOUT : ESP_FAIL, status};
    }
    if (content_length > static_cast<int64_t>(max_response_size)) {
        return {ESP_ERR_INVALID_SIZE, status};
    }

    std::string body;
    while (true) {
        const int read = esp_http_client_read(client.get(), buffer, sizeof(buffer));
        if (read < 0) return {read == -ESP_ERR_HTTP_EAGAIN ? ESP_ERR_TIMEOUT : ESP_FAIL, status};
        if (read == 0) {
            if (!esp_http_client_is_complete_data_received(client.get())) {
                return {ESP_ERR_INVALID_RESPONSE, status};
            }
            break;
        }
        if (static_cast<size_t>(read) > max_response_size - body.size()) {
            return {ESP_ERR_INVALID_SIZE, status};
        }
        body.append(buffer, read);
    }
    reply.reset(cJSON_ParseWithLengthOpts(body.c_str(), body.size() + 1, nullptr, true));
    if (status < 200 || status >= 300) {
        const auto *parameters = cJSON_GetObjectItemCaseSensitive(reply.get(), "parameters");
        return {ESP_FAIL, status, positive_int(parameters, "retry_after"),
                integer(parameters, "migrate_to_chat_id")};
    }
    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(reply.get(), "ok"))) {
        return {ESP_ERR_INVALID_RESPONSE, status};
    }
    return {ESP_OK, status};
}

TelegramResult post_json(const std::string &bot_token, const char *method, const cJSON *payload,
                         Json &reply, int timeout_ms = request_timeout_ms) {
    const std::unique_ptr<char, decltype(&cJSON_free)> body(cJSON_PrintUnformatted(payload),
                                                          cJSON_free);
    if (!body) return {ESP_ERR_NO_MEM};
    return request(bot_token, method, "application/json", body.get(), reply, timeout_ms);
}

TelegramResult read_message_id(TelegramResult result, const cJSON *reply, int32_t *message_id) {
    if (!result || !message_id) return result;
    const int32_t sent_id = positive_int(cJSON_GetObjectItemCaseSensitive(reply, "result"), "message_id");
    if (!sent_id) return {ESP_ERR_INVALID_RESPONSE, result.http_status};
    *message_id = sent_id;
    return result;
}

TelegramResult send_media(const std::string &bot_token, int64_t chat_id, const char *method,
                          const char *field, const TelegramMedia &media, size_t size_limit,
                          const char *caption, int32_t thread_id, bool silent, int32_t *message_id) {
    if (!valid_chat(chat_id) || !media.filename || !*media.filename || !media.read ||
        std::strspn(media.filename, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
                                    "0123456789._-") != std::strlen(media.filename) ||
        !caption || thread_id < 0) {
        return {ESP_ERR_INVALID_ARG};
    }
    if (media.size == 0 || media.size > size_limit) return {ESP_ERR_INVALID_SIZE};

    char boundary[41];
    std::snprintf(boundary, sizeof(boundary), "Telegram%08lx%08lx%08lx%08lx",
                  static_cast<unsigned long>(esp_random()), static_cast<unsigned long>(esp_random()),
                  static_cast<unsigned long>(esp_random()), static_cast<unsigned long>(esp_random()));
    const std::string delimiter = std::string("--") + boundary;
    std::string prefix;
    const auto add_field = [&](const char *name, std::string_view value) {
        prefix += delimiter + "\r\nContent-Disposition: form-data; name=\"";
        prefix += name;
        prefix += "\"\r\n\r\n";
        prefix += value;
        prefix += "\r\n";
    };
    add_field("chat_id", std::to_string(chat_id));
    if (*caption) add_field("caption", caption);
    if (thread_id) add_field("message_thread_id", std::to_string(thread_id));
    if (silent) add_field("disable_notification", "true");
    prefix += delimiter + "\r\nContent-Disposition: form-data; name=\"" + field;
    prefix += std::string("\"; filename=\"") + media.filename +
              "\"\r\nContent-Type: application/octet-stream\r\n\r\n";

    const std::string content_type = std::string("multipart/form-data; boundary=") + boundary;
    const std::string suffix = "\r\n" + delimiter + "--\r\n";
    Json reply(nullptr, cJSON_Delete);
    const auto result = request(bot_token, method, content_type.c_str(), prefix, reply, 30000, &media, suffix);
    return read_message_id(result, reply.get(), message_id);
}

const char *string_field(const cJSON *object, const char *key) {
    const auto *item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) ? item->valuestring : "";
}

void append_command(const cJSON *message, int64_t chat_id, const std::string &bot_username,
                    int64_t update_id, std::vector<TelegramCommand> &commands) {
    const auto *chat = cJSON_GetObjectItemCaseSensitive(message, "chat");
    if (integer(chat, "id") != chat_id || cJSON_HasObjectItem(message, "sender_chat")) return;
    const auto *sender = cJSON_GetObjectItemCaseSensitive(message, "from");
    const int64_t sender_id = integer(sender, "id");
    if (sender_id <= 0 || cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(sender, "is_bot"))) return;

    const std::string_view text = string_field(message, "text");
    if (text.empty() || text.front() != '/') return;
    const auto *entities = cJSON_GetObjectItemCaseSensitive(message, "entities");
    const cJSON *entity;
    cJSON_ArrayForEach(entity, entities) {
        const auto *offset = cJSON_GetObjectItemCaseSensitive(entity, "offset");
        if (std::strcmp(string_field(entity, "type"), "bot_command") != 0 ||
            !cJSON_IsNumber(offset) || offset->valuedouble != 0) continue;
        const auto length = static_cast<size_t>(positive_int(entity, "length"));
        if (length < 2 || length > text.size()) return;
        // Telegram command names and usernames are ASCII, so their byte and UTF-16 lengths agree.
        const auto command = text.substr(1, length - 1);
        if (command.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
                                      "0123456789_@") != std::string_view::npos) return;
        const auto mention = command.find('@');
        if (mention == 0) return;
        if (mention != std::string_view::npos) {
            const std::string target(command.substr(mention + 1));
            if (strcasecmp(target.c_str(), bot_username.c_str()) != 0) return;
        }
        const auto arguments = text.find_first_not_of(" \t\r\n", length);
        commands.push_back({update_id, sender_id, positive_int(message, "message_thread_id"),
                            std::string(command.substr(0, mention)),
                            arguments == std::string_view::npos ? "" : std::string(text.substr(arguments))});
        return;
    }
}

}  // namespace

Telegram::Telegram(std::string bot_token, int64_t chat_id)
    : bot_token_(std::move(bot_token)), chat_id_(chat_id) {}

bool Telegram::has_bot_token() const {
    if (!bot_token_.empty()) return true;
    ESP_LOGW("telegram", "Telegram is not connected. No bot token configured.");
    return false;
}

TelegramResult Telegram::create_topic(const char *name, int32_t &thread_id) const {
    if (!has_bot_token()) return {ESP_ERR_INVALID_STATE};
    if (!valid_chat(chat_id_) || !name || !*name) return {ESP_ERR_INVALID_ARG};
    const Json payload(cJSON_CreateObject(), cJSON_Delete);
    if (!payload || !cJSON_AddNumberToObject(payload.get(), "chat_id", chat_id_) ||
        !cJSON_AddStringToObject(payload.get(), "name", name)) return {ESP_ERR_NO_MEM};

    Json reply(nullptr, cJSON_Delete);
    const auto result = post_json(bot_token_, "createForumTopic", payload.get(), reply);
    if (!result) return result;
    const auto *topic = cJSON_GetObjectItemCaseSensitive(reply.get(), "result");
    const int32_t created_id = positive_int(topic, "message_thread_id");
    if (!created_id) return {ESP_ERR_INVALID_RESPONSE, result.http_status};
    thread_id = created_id;
    return result;
}

TelegramResult Telegram::send_message(const char *text, int32_t thread_id, bool silent,
                                      int32_t *message_id) const {
    if (!has_bot_token()) return {ESP_ERR_INVALID_STATE};
    if (!valid_chat(chat_id_) || !text || !*text || thread_id < 0) return {ESP_ERR_INVALID_ARG};
    const Json payload(cJSON_CreateObject(), cJSON_Delete);
    if (!payload || !cJSON_AddNumberToObject(payload.get(), "chat_id", chat_id_) ||
        !cJSON_AddStringToObject(payload.get(), "text", text) ||
        (thread_id > 0 && !cJSON_AddNumberToObject(payload.get(), "message_thread_id", thread_id)) ||
        (silent && !cJSON_AddTrueToObject(payload.get(), "disable_notification"))) {
        return {ESP_ERR_NO_MEM};
    }
    Json reply(nullptr, cJSON_Delete);
    const auto result = post_json(bot_token_, "sendMessage", payload.get(), reply);
    return read_message_id(result, reply.get(), message_id);
}

TelegramResult Telegram::send_photo(const TelegramMedia &photo, const char *caption,
                                    int32_t thread_id, bool silent, int32_t *message_id) const {
    if (!has_bot_token()) return {ESP_ERR_INVALID_STATE};
    return send_media(bot_token_, chat_id_, "sendPhoto", "photo", photo, 10 * 1024 * 1024,
                      caption, thread_id, silent, message_id);
}

TelegramResult Telegram::send_video(const TelegramMedia &video, const char *caption,
                                    int32_t thread_id, bool silent, int32_t *message_id) const {
    if (!has_bot_token()) return {ESP_ERR_INVALID_STATE};
    return send_media(bot_token_, chat_id_, "sendVideo", "video", video, 50 * 1024 * 1024,
                      caption, thread_id, silent, message_id);
}

TelegramResult Telegram::send_document(const TelegramMedia &document, const char *caption,
                                       int32_t thread_id, bool silent, int32_t *message_id) const {
    if (!has_bot_token()) return {ESP_ERR_INVALID_STATE};
    return send_media(bot_token_, chat_id_, "sendDocument", "document", document, 50 * 1024 * 1024,
                      caption, thread_id, silent, message_id);
}

TelegramResult Telegram::delete_message(int32_t message_id) const {
    if (!has_bot_token()) return {ESP_ERR_INVALID_STATE};
    if (!valid_chat(chat_id_) || message_id <= 0) return {ESP_ERR_INVALID_ARG};
    const Json payload(cJSON_CreateObject(), cJSON_Delete);
    if (!payload || !cJSON_AddNumberToObject(payload.get(), "chat_id", chat_id_) ||
        !cJSON_AddNumberToObject(payload.get(), "message_id", message_id)) return {ESP_ERR_NO_MEM};

    Json reply(nullptr, cJSON_Delete);
    const auto result = post_json(bot_token_, "deleteMessage", payload.get(), reply);
    if (result && !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(reply.get(), "result"))) {
        return {ESP_ERR_INVALID_RESPONSE, result.http_status};
    }
    return result;
}

TelegramResult Telegram::get_bot_username(std::string &username) const {
    if (!has_bot_token()) return {ESP_ERR_INVALID_STATE};
    Json reply(nullptr, cJSON_Delete);
    const auto result = request(bot_token_, "getMe", "application/json", "{}", reply);
    if (!result) return result;
    const char *name = string_field(cJSON_GetObjectItemCaseSensitive(reply.get(), "result"), "username");
    if (!*name) return {ESP_ERR_INVALID_RESPONSE, result.http_status};
    username = name;
    return result;
}

TelegramResult Telegram::discover_group(int64_t &chat_id) const {
    if (!has_bot_token()) return {ESP_ERR_INVALID_STATE};
    Json reply(nullptr, cJSON_Delete);
    const auto result = request(bot_token_, "getUpdates", "application/json", "{\"limit\":8}", reply);
    if (!result) return result;
    const auto *updates = cJSON_GetObjectItemCaseSensitive(reply.get(), "result");
    if (!cJSON_IsArray(updates)) return {ESP_ERR_INVALID_RESPONSE, result.http_status};

    std::vector<int64_t> groups;
    std::vector<int64_t> migrated_groups;
    const cJSON *update;
    cJSON_ArrayForEach(update, updates) {
        const auto *membership = cJSON_GetObjectItemCaseSensitive(update, "my_chat_member");
        const auto *event = membership ? membership : cJSON_GetObjectItemCaseSensitive(update, "message");
        const auto *chat = cJSON_GetObjectItemCaseSensitive(event, "chat");
        const std::string_view type = string_field(chat, "type");
        int64_t id = integer(chat, "id");
        if (id >= 0 || (type != "group" && type != "supergroup")) continue;
        const int64_t migrated_from = integer(event, "migrate_from_chat_id");
        const int64_t migrated_to = integer(event, "migrate_to_chat_id");
        // Telegram may report the same migration from both chats. Keep the
        // original group's position and ignore later events for its old ID.
        const int64_t previous_id = migrated_from < 0 ? migrated_from : id;
        const int64_t current_id = migrated_to < 0 ? migrated_to : id;
        if (previous_id != current_id) {
            std::replace(groups.begin(), groups.end(), previous_id, current_id);
            migrated_groups.push_back(previous_id);
            id = current_id;
        }
        if (std::find(migrated_groups.begin(), migrated_groups.end(), id) != migrated_groups.end()) continue;
        const auto *member = cJSON_GetObjectItemCaseSensitive(membership, "new_chat_member");
        const std::string_view status = string_field(member, "status");
        if (status == "left" || status == "kicked" ||
            cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(member, "is_member"))) {
            groups.erase(std::remove(groups.begin(), groups.end(), id), groups.end());
        } else if (std::find(groups.begin(), groups.end(), id) == groups.end()) groups.push_back(id);
    }
    chat_id = groups.empty() ? 0 : groups.front();
    return result;
}

TelegramResult Telegram::poll_commands(const std::string &bot_username, int64_t offset,
                                       TelegramCommandBatch &batch, int wait_seconds) const {
    if (!has_bot_token()) return {ESP_ERR_INVALID_STATE};
    if (!valid_chat(chat_id_) || bot_username.empty() || offset < 0 || offset > max_telegram_id ||
        wait_seconds < 0 || wait_seconds > 30) return {ESP_ERR_INVALID_ARG};

    const Json payload(cJSON_CreateObject(), cJSON_Delete);
    if (!payload || !cJSON_AddNumberToObject(payload.get(), "offset", offset) ||
        !cJSON_AddNumberToObject(payload.get(), "limit", 4) ||
        !cJSON_AddNumberToObject(payload.get(), "timeout", wait_seconds)) return {ESP_ERR_NO_MEM};

    Json reply(nullptr, cJSON_Delete);
    const auto result = post_json(bot_token_, "getUpdates", payload.get(), reply,
                                  request_timeout_ms + wait_seconds * 1000);
    if (!result) return result;
    const auto *updates = cJSON_GetObjectItemCaseSensitive(reply.get(), "result");
    if (!cJSON_IsArray(updates)) return {ESP_ERR_INVALID_RESPONSE, result.http_status};

    TelegramCommandBatch received{offset, {}};
    const cJSON *update;
    cJSON_ArrayForEach(update, updates) {
        const int64_t update_id = integer(update, "update_id");
        if (update_id <= 0 || update_id == max_telegram_id) {
            return {ESP_ERR_INVALID_RESPONSE, result.http_status};
        }
        received.next_offset = std::max(received.next_offset, update_id + 1);
        append_command(cJSON_GetObjectItemCaseSensitive(update, "message"), chat_id_, bot_username,
                       update_id, received.commands);
    }
    batch = std::move(received);
    return result;
}

}  // namespace common
