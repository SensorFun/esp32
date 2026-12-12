"""Build and test the ESP32 Telegram client with a host HTTP adapter."""

import argparse
from email import policy
from email.parser import BytesParser
import getpass
import http.client
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
COMPONENT = ROOT / "projects/common/telegram"
CJSON = ROOT / "projects/webrtc/managed_components/espressif__cjson/cJSON"
HEADERS = {
    "esp_err.h": """#pragma once
using esp_err_t = int;
enum { ESP_OK, ESP_FAIL, ESP_ERR_INVALID_ARG, ESP_ERR_NO_MEM, ESP_ERR_INVALID_SIZE,
       ESP_ERR_INVALID_RESPONSE, ESP_ERR_NOT_SUPPORTED, ESP_ERR_TIMEOUT,
       ESP_ERR_INVALID_STATE };
const char *esp_err_to_name(esp_err_t);
""",
    "esp_log.h": r"""#pragma once
#include <cstdio>
#define ESP_LOGW(tag, ...) do { std::fprintf(stderr, "%s: ", tag); \
    std::fprintf(stderr, __VA_ARGS__); std::fputc('\n', stderr); } while (0)
""",
    "sdkconfig.h": "#define CONFIG_MBEDTLS_CERTIFICATE_BUNDLE 1\n",
    "esp_crt_bundle.h": "#pragma once\ninline int esp_crt_bundle_attach(void *) { return 0; }\n",
    "esp_random.h": "#pragma once\n#include <cstdint>\ninline uint32_t esp_random() { return 37; }\n",
    "esp_http_client.h": """#pragma once
#include "esp_err.h"
#include <cstdint>
enum { HTTP_TRANSPORT_OVER_SSL, HTTP_METHOD_POST, ESP_ERR_HTTP_EAGAIN = 0x7007 };
struct esp_http_client_config_t {
    const char *host;
    const char *path;
    int transport_type, method, timeout_ms;
    bool disable_auto_redirect;
    int max_authorization_retries;
    esp_err_t (*crt_bundle_attach)(void *);
};
struct HttpClient;
using esp_http_client_handle_t = HttpClient *;
HttpClient *esp_http_client_init(const esp_http_client_config_t *);
esp_err_t esp_http_client_set_header(HttpClient *, const char *, const char *);
esp_err_t esp_http_client_open(HttpClient *, int);
int esp_http_client_write(HttpClient *, const char *, int);
int64_t esp_http_client_fetch_headers(HttpClient *);
int esp_http_client_read(HttpClient *, char *, int);
bool esp_http_client_is_complete_data_received(HttpClient *);
int esp_http_client_get_status_code(HttpClient *);
void esp_http_client_cleanup(HttpClient *);
""",
}


def build_harness(folder):
    if not shutil.which("cc") or not shutil.which("c++") or not (CJSON / "cJSON.c").is_file():
        raise FileNotFoundError("Requires cc, c++, and the cJSON dependency from a WebRTC build.")
    for name, source in HEADERS.items():
        (folder / name).write_text(source)
    cjson_object = folder / "cJSON.o"
    executable = folder / "telegram-test"
    subprocess.run(["cc", "-c", CJSON / "cJSON.c", "-o", cjson_object], check=True)
    subprocess.run([
        "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", folder,
        "-I", CJSON, "-I", COMPONENT / "include", COMPONENT / "telegram.cpp",
        ROOT / "tests/telegram_client_harness.cpp", cjson_object, "-o", executable,
    ], check=True)
    return executable


def run_client(executable, respond, token, chat_id, action, text, thread_id=0, silent=False, extra=""):
    command = [executable, action, str(chat_id), text, str(thread_id), str(int(silent)), str(extra)]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        process.stdin.write((token + "\n").encode())
        process.stdin.flush()
        line = process.stdout.readline()
        if line == b"request\n":
            path = process.stdout.readline().decode().rstrip("\n")
            content_type = process.stdout.readline().decode().rstrip("\n")
            body = process.stdout.read(int(process.stdout.readline()))
            status, response = respond(path, body, content_type=content_type)
            process.stdin.write(f"{status}\n{response}\n".encode())
            process.stdin.flush()
            line = process.stdout.readline()
        details = process.stdout.readline() if action in ("identity", "poll") else b""
        if process.wait(timeout=10) != 0 or not line.startswith(b"result "):
            raise RuntimeError("Telegram test executable failed")
        result = tuple(map(int, line.split()[1:]))
        return (result, json.loads(details)) if details else result


class TestTelegram(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(folder.cleanup)
        try:
            cls.executable = build_harness(Path(folder.name))
        except FileNotFoundError as error:
            raise unittest.SkipTest(str(error)) from error

    def test_requests_without_a_bot_token_log_and_skip_http(self):
        media = self.executable.parent / "sensor.jpg"
        media.write_bytes(b"image")
        for action, text, value, extra in (
            ("send", "Motion detected", 42, ""),
            ("photo", "Motion detected", 42, media),
            ("video", "Motion detected", 42, media),
            ("document", "Motion detected", 42, media),
            ("create", "Test camera", 17, ""),
            ("delete", "", 42, ""),
            ("identity", "", 0, ""),
            ("discover", "", 17, ""),
            ("poll", "TestBot", 0, 0),
        ):
            for chat_id in (0, -12345):
                with self.subTest(action=action, chat_id=chat_id):
                    result = subprocess.run(
                        [self.executable, action, str(chat_id), text, str(value), "0", str(extra)],
                        input="\n", text=True, capture_output=True, check=True, timeout=5,
                    )
                    self.assertNotIn("request\n", result.stdout)
                    self.assertEqual(result.stdout.splitlines()[0], f"result 8 0 0 {value}")
                    self.assertEqual(result.stderr.strip(), "telegram: Telegram is not connected. No bot token configured.")

    def test_webrtc_discards_motion_alert_when_telegram_is_disabled(self):
        main = ROOT / "projects/webrtc/main"
        shared = ROOT / "projects/common"
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            stubs = {
                "esp_err.h": HEADERS["esp_err.h"],
                "esp_camera.h": "#pragma once\nstruct camera_fb_t;\n",
                "esp_heap_caps.h": """#pragma once
#include <cstddef>
constexpr int MALLOC_CAP_SPIRAM = 1, MALLOC_CAP_8BIT = 2;
void *heap_caps_malloc(size_t, int);
void heap_caps_free(void *);
""",
                "freertos/FreeRTOS.h": """#pragma once
constexpr int portMAX_DELAY = -1, pdTRUE = 1, pdPASS = 1;
inline int pdMS_TO_TICKS(int ms) { return ms; }
""",
                "freertos/queue.h": """#pragma once
#include <cstddef>
using QueueHandle_t = void *;
QueueHandle_t xQueueCreate(int, size_t);
int xQueueReceive(QueueHandle_t, void *, int);
int xQueueSend(QueueHandle_t, const void *, int);
unsigned uxQueueSpacesAvailable(QueueHandle_t);
""",
                "freertos/semphr.h": """#pragma once
using SemaphoreHandle_t = void *;
SemaphoreHandle_t xSemaphoreCreateMutex();
int xSemaphoreTake(SemaphoreHandle_t, int);
int xSemaphoreGive(SemaphoreHandle_t);
""",
                "freertos/task.h": """#pragma once
using TaskHandle_t = void *;
int xTaskCreate(void (*)(void *), const char *, int, void *, int, TaskHandle_t *);
int ulTaskNotifyTake(int, int);
void xTaskNotifyGive(TaskHandle_t);
""",
                "nvs.h": """#pragma once
#include <cstddef>
#include "esp_err.h"
using nvs_handle_t = int;
constexpr int NVS_READONLY = 0, NVS_READWRITE = 1, ESP_ERR_NVS_NOT_FOUND = 2;
esp_err_t nvs_open(const char *, int, nvs_handle_t *);
esp_err_t nvs_get_blob(nvs_handle_t, const char *, void *, size_t *);
esp_err_t nvs_set_blob(nvs_handle_t, const char *, const void *, size_t);
esp_err_t nvs_erase_key(nvs_handle_t, const char *);
esp_err_t nvs_commit(nvs_handle_t);
void nvs_close(nvs_handle_t);
""",
            }
            for name, source in stubs.items():
                path = folder / name
                path.parent.mkdir(exist_ok=True)
                path.write_text(source)
            subprocess.run([sys.executable, main / "generate_motion.py", ROOT,
                            folder / "motion_config.h"], check=True)
            source = folder / "motion_alert_test.cpp"
            source.write_text("""
#include "diagnostics.h"
#include "esp_heap_caps.h"
#include "freertos/queue.h"
#include "provisioning.h"
#include "telegram_alerts.h"
#include <cassert>
#include <cstdlib>
#include <string_view>

int warnings = 0;
bool provisioning_is_ready() { return false; }
int xQueueSend(QueueHandle_t, const void *, int) { std::abort(); }
unsigned uxQueueSpacesAvailable(QueueHandle_t) { std::abort(); }
void *heap_caps_malloc(size_t, int) { std::abort(); }
void heap_caps_free(void *) { std::abort(); }
void diagnostic_event(const char *level, const char *message) {
    assert(std::string_view(level) == "warning");
    assert(std::string_view(message) == "Telegram is not connected. Motion alert skipped.");
    ++warnings;
}
int main() {
    assert(!telegram_alerts::configured());
    assert(telegram_alerts::destination() == 0);
    const uint8_t jpeg[] = {0xff, 0xd8, 0xff, 0xd9};
    for (uint32_t destination : {0, 1}) {
        assert(!telegram_alerts::queue_jpeg(destination, jpeg, sizeof(jpeg)));
    }
    assert(warnings == 2);
}
""")
            binary = folder / "motion-alert-test"
            # Discard the worker and USB setup paths. This test exercises the
            # JPEG entry point while no token or queue exists.
            subprocess.run([
                "c++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-I", folder, "-I", main, "-I", CJSON, "-I", COMPONENT / "include",
                "-I", shared / "camera_access/include", "-I", shared / "provisioning/include",
                main / "telegram_alerts.cpp", source, "-o", binary,
            ], check=True)
            subprocess.run([binary], cwd=folder, check=True, timeout=5)

    def test_create_topic(self):
        def respond(path, body, *, content_type):
            self.assertEqual(content_type, "application/json")
            self.assertEqual(path, "/bot123:test/createForumTopic")
            self.assertEqual(json.loads(body), {"chat_id": -1001234567890, "name": "Test sensor"})
            return 200, '{"ok":true,"result":{"message_thread_id":42}}'

        result = run_client(self.executable, respond, "123:test", -1001234567890,
                            "create", "Test sensor")
        self.assertEqual(result, (0, 200, 0, 42))

    def test_topic_creation_reports_supergroup_migration(self):
        def respond(path, body, *, content_type):
            self.assertEqual(path, "/bot123:test/createForumTopic")
            self.assertEqual(json.loads(body), {"chat_id": -12345, "name": "AABBCCDDEEFF"})
            return 400, '{"ok":false,"parameters":{"migrate_to_chat_id":-1001234567890}}'

        result = run_client(self.executable, respond, "123:test", -12345,
                            "migrate", "AABBCCDDEEFF")
        self.assertEqual(result, (1, 400, 0, -1001234567890))

    def test_discovers_first_group_without_acknowledging_updates(self):
        def respond(path, body, *, content_type):
            self.assertEqual(path, "/bot123:test/getUpdates")
            self.assertEqual(json.loads(body), {"limit": 8})
            return 200, json.dumps({"ok": True, "result": [
                {"message": {"chat": {"id": 10, "type": "private"}}},
                {"my_chat_member": {"chat": {"id": -123, "type": "group"},
                                    "new_chat_member": {"status": "member"}}},
                {"my_chat_member": {"chat": {"id": -123, "type": "group"},
                                    "new_chat_member": {"status": "left"}}},
                {"my_chat_member": {"chat": {"id": -456, "type": "group"},
                                    "new_chat_member": {"status": "administrator"}}},
                {"message": {"chat": {"id": -1001234567890, "type": "supergroup"}}},
            ]})

        result = run_client(self.executable, respond, "123:test", 0, "discover", "")
        self.assertEqual(result, (0, 200, 0, -456))

    def test_discovery_follows_the_first_groups_migration(self):
        old = {"id": -12345, "type": "group"}
        forum = {"id": -1001234567890, "type": "supergroup"}
        unrelated = {"id": -456, "type": "group"}
        updates = [
            {"message": {"chat": old}},
            {"message": {"chat": unrelated}},
            {"my_chat_member": {"chat": forum, "new_chat_member": {"status": "member"}}},
            {"message": {"chat": forum, "migrate_from_chat_id": old["id"]}},
            {"message": {"chat": old, "migrate_to_chat_id": forum["id"]}},
            {"message": {"chat": old}},
        ]
        result = run_client(self.executable,
                            lambda *_, **__: (200, json.dumps({"ok": True, "result": updates})),
                            "123:test", 0, "discover", "")
        self.assertEqual(result, (0, 200, 0, forum["id"]))

    def test_send_message(self):
        text = 'Temperature warning\nCheck "sensor"'
        for thread_id, silent in ((0, False), (42, True)):
            with self.subTest(thread_id=thread_id, silent=silent):
                def respond(path, body, *, content_type):
                    self.assertEqual(content_type, "application/json")
                    self.assertEqual(path, "/bot123:test/sendMessage")
                    expected = {"chat_id": -1001234567890, "text": text}
                    if thread_id:
                        expected["message_thread_id"] = thread_id
                    if silent:
                        expected["disable_notification"] = True
                    self.assertEqual(json.loads(body), expected)
                    return 200, '{"ok":true,"result":{"message_id":43}}'

                result = run_client(self.executable, respond, "123:test", -1001234567890,
                                    "send", text, thread_id, silent)
                self.assertEqual(result, (0, 200, 0, thread_id))

    def test_send_returns_the_id_and_delete_uses_that_id(self):
        def sent(path, body, *, content_type):
            self.assertEqual(path, "/bot123:test/sendMessage")
            self.assertEqual(json.loads(body), {"chat_id": -12345, "text": "Test", "message_thread_id": 42})
            return 200, '{"ok":true,"result":{"message_id":123,"message_thread_id":42}}'

        result = run_client(self.executable, sent, "123:test", -12345, "send_id", "Test", 42)
        self.assertEqual(result, (0, 200, 0, 123))

        def deleted(path, body, *, content_type):
            self.assertEqual(path, "/bot123:test/deleteMessage")
            self.assertEqual(json.loads(body), {"chat_id": -12345, "message_id": result[3]})
            return 200, '{"ok":true,"result":true}'

        result = run_client(self.executable, deleted, "123:test", -12345, "delete", "", result[3])
        self.assertEqual(result, (0, 200, 0, 123))

    def test_delete_rejects_invalid_ids_and_unconfirmed_responses(self):
        def unexpected(*_, **__):
            self.fail("An invalid message ID should never reach HTTP")

        result = run_client(self.executable, unexpected, "123:test", -12345, "delete", "", 0)
        self.assertEqual(result, (2, 0, 0, 0))
        for status, body, error in (
            (200, '{"ok":true,"result":false}', 5),
            (403, '{"ok":false}', 1),
        ):
            with self.subTest(status=status):
                result = run_client(self.executable, lambda *_, **__: (status, body),
                                    "123:test", -12345, "delete", "", 123)
                self.assertEqual(result, (error, status, 0, 123))

    def test_failed_creation_preserves_topic_id(self):
        for status, body, expected in (
            (429, '{"ok":false,"parameters":{"retry_after":5}}', (1, 429, 5, 17)),
            (200, '{"ok":true,"result":{"message_thread_id":1.5}}', (5, 200, 0, 17)),
            (200, "x" * (64 * 1024 + 1), (4, 200, 0, 17)),
            (0, "", (7, 0, 0, 17)),
        ):
            with self.subTest(status=status, error=expected[0]):
                result = run_client(self.executable, lambda *_, **__: (status, body),
                                    "123:test", -1001234567890, "create", "Test sensor", 17)
                self.assertEqual(result, expected)

    def test_uploads_media_and_caption(self):
        for action, method, filename in (
            ("photo", "sendPhoto", "sensor.jpg"), ("video", "sendVideo", "sensor.mp4"),
            ("document", "sendDocument", "original.jpg"),
        ):
            with self.subTest(action=action), tempfile.TemporaryDirectory() as folder:
                payload = bytes(range(256)) * (256 if action == "document" else 12)
                media = Path(folder) / filename
                media.write_bytes(payload)

                def respond(path, body, *, content_type):
                    self.assertEqual(path, f"/bot123:test/{method}")
                    headers = f"Content-Type: {content_type}\r\nMIME-Version: 1.0\r\n\r\n".encode()
                    message = BytesParser(policy=policy.default).parsebytes(headers + body)
                    parts = {part.get_param("name", header="Content-Disposition"): part
                             for part in message.iter_parts()}
                    self.assertEqual(parts["caption"].get_payload(decode=True), "Camera ☀".encode())
                    self.assertEqual(parts["chat_id"].get_payload(), "-1001234567890")
                    self.assertEqual(parts["message_thread_id"].get_payload(), "42")
                    self.assertEqual(parts["disable_notification"].get_payload(), "true")
                    self.assertEqual(parts[action].get_filename(), filename)
                    self.assertEqual(parts[action].get_payload(decode=True), payload)
                    return 200, '{"ok":true,"result":{"message_id":43}}'

                result = run_client(self.executable, respond, "123:test", -1001234567890,
                                    action, "Camera ☀", 42, True, media)
                self.assertEqual(result, (0, 200, 0, 42))

    def test_polls_commands_only_from_configured_chat_and_addressee(self):
        def respond(path, body, *, content_type):
            self.assertEqual(path, "/bot123:test/getUpdates")
            self.assertEqual(content_type, "application/json")
            self.assertEqual(json.loads(body), {"offset": 8, "limit": 4, "timeout": 10})
            updates = []
            for update_id, address, chat_id, sender_is_bot, entity_offset in (
                (8, "sEnSoRbOt", -1001234567890, False, 0),
                (9, "OtherBot", -1001234567890, False, 0),
                (10, "SensorBot", -1000987654321, False, 0),
                (11, "SensorBot", -1001234567890, True, 0),
                (12, "SensorBot", -1001234567890, False, 1),
            ):
                command = f"/status@{address}"
                updates.append({"update_id": update_id, "message": {
                    "chat": {"id": chat_id}, "from": {"id": 123, "is_bot": sender_is_bot},
                    "message_thread_id": 42, "text": f"{command}   café",
                    "entities": [{"type": "bot_command", "offset": entity_offset, "length": len(command)}],
                }})
            return 200, json.dumps({"ok": True, "result": updates})

        result, commands = run_client(self.executable, respond, "123:test", -1001234567890,
                                      "poll", "SensorBot", 8, extra=10)
        self.assertEqual(result, (0, 200, 0, 13))
        self.assertEqual(commands, [{"update_id": 8, "sender_id": 123, "thread_id": 42,
                                     "name": "status", "arguments": "café"}])


def telegram_request(path, body, response_limit=64 * 1024, *, content_type="application/json",
                     timeout=35):
    connection = http.client.HTTPSConnection("api.telegram.org", timeout=timeout)
    try:
        if isinstance(body, str):
            body = body.encode("utf-8")
        connection.request("POST", path, body, {"Content-Type": content_type})
        response = connection.getresponse()
        raw = response.read(response_limit + 1)
        if len(raw) > response_limit:
            return response.status, "x" * (response_limit + 1)
        try:
            return response.status, json.dumps(json.loads(raw), ensure_ascii=False, separators=(",", ":"))
        except ValueError:
            return response.status, ""
    finally:
        connection.close()


def recent_groups(updates):
    groups = {}
    for update in updates:
        for kind in ("message", "edited_message", "my_chat_member"):
            event = update.get(kind, {})
            chat = event.get("chat", {})
            if chat.get("type") not in ("group", "supergroup"):
                continue
            membership = event.get("new_chat_member", {})
            if membership.get("status") in ("left", "kicked") or membership.get("is_member") is False:
                groups.pop(chat["id"], None)
            else:
                groups[chat["id"]] = chat.get("title", "")
    return groups


class TestRecentGroups(unittest.TestCase):
    def test_lists_groups_once_and_excludes_private_chats_and_removed_bots(self):
        group = {"type": "supergroup", "id": -1001234567890, "title": "Test sensors"}
        removed = {"type": "group", "id": -12345, "title": "Old group"}
        updates = [
            {"message": {"chat": {"type": "private", "id": 123}}},
            {"my_chat_member": {"chat": removed, "new_chat_member": {"status": "member"}}},
            {"my_chat_member": {"chat": group, "new_chat_member": {"status": "administrator"}}},
            {"message": {"chat": group}},
            {"my_chat_member": {"chat": removed, "new_chat_member": {"status": "left"}}},
        ]
        self.assertEqual(recent_groups(updates), {-1001234567890: "Test sensors"})

    def test_group_discovery_preserves_order(self):
        updates = [
            {"my_chat_member": {
                "chat": {"type": "supergroup", "id": group_id},
                "new_chat_member": {"status": "member"},
            }}
            for group_id in (-200, -100)
        ]
        self.assertEqual(list(recent_groups(updates)), [-200, -100])


def main():
    parser = argparse.ArgumentParser(description="Run the Telegram client against the live API.")
    parser.add_argument("--credentials", type=Path, help="JSON file with bot_token and optional chat_id")
    routing = parser.add_mutually_exclusive_group()
    routing.add_argument("--thread-id", type=int, help="Send to an existing topic")
    routing.add_argument("--create-topic", metavar="NAME", help="Create a topic before sending")
    routing.add_argument("--list-chats", action="store_true", help="List groups in pending bot updates")
    routing.add_argument("--discover-chat", action="store_true", help="Print the first group ID in pending updates")
    actions = parser.add_mutually_exclusive_group()
    actions.add_argument("--photo", type=Path, help="Upload a photo in the live delivery test")
    actions.add_argument("--video", type=Path, help="Upload an MP4 in the live delivery test")
    actions.add_argument("--poll-commands", action="store_true", help="Read one batch of commands from the group")
    parser.add_argument("--caption", help="Caption for the test photo or video")
    parser.add_argument("--offset", type=int, default=0, help="Telegram update offset for command polling")
    parser.add_argument("--wait", type=int, choices=range(31), default=10,
                        metavar="SECONDS", help="Wait for commands for up to 30 seconds")
    args = parser.parse_args()
    if (args.list_chats or args.discover_chat) and (args.photo or args.video or args.poll_commands):
        parser.error("Chat discovery requires a separate run.")
    if args.poll_commands and (args.create_topic or args.thread_id is not None):
        parser.error("Command polling takes the group chat ID and reads all its topics.")
    if args.caption is not None and not (args.photo or args.video):
        parser.error("A caption requires a photo or video.")

    try:
        config = json.loads(args.credentials.read_text()) if args.credentials else {}
        token = config["bot_token"] if args.credentials else getpass.getpass("Telegram bot token: ").strip()
    except (KeyError, OSError, TypeError, ValueError):
        parser.error("Provide a bot token in the credentials file.")
    if not isinstance(token, str) or not re.fullmatch(r"[0-9]+:[A-Za-z0-9_-]+", token):
        parser.error("Invalid bot token format.")

    if args.list_chats or args.discover_chat:
        try:
            status, body = telegram_request(f"/bot{token}/getUpdates", "{}", 4 * 1024 * 1024)
            if status == 409:
                parser.exit(1, "Telegram reports a webhook or another polling client is active.\n")
            if status != 200:
                parser.exit(1, f"Telegram chat lookup failed (HTTP {status}).\n")
            groups = recent_groups(json.loads(body)["result"])
        except (KeyError, OSError, TypeError, ValueError, http.client.HTTPException):
            parser.exit(1, "Could not read recent Telegram updates.\n")
        if args.discover_chat:
            if not groups:
                parser.exit(1, "No group found in pending updates. Add the bot to the intended group and try again.\n")
            print(next(iter(groups)))
        elif groups:
            for group_id, title in groups.items():
                print(f"{group_id}\t{title}")
        else:
            print("No groups found in pending Telegram updates.")
        return

    try:
        chat_id = int(config["chat_id"] if args.credentials else input("Telegram chat ID: ").strip())
        thread_id = args.thread_id
        if thread_id is None:
            thread_id = int(config.get("thread_id", 0))
        if not (0 < abs(chat_id) < (1 << 52)) or not (0 <= thread_id < (1 << 31)):
            parser.error("Invalid chat or topic ID.")
    except (KeyError, OSError, TypeError, ValueError):
        parser.error("Provide a bot token and numeric chat ID, plus an optional numeric topic ID.")

    try:
        with tempfile.TemporaryDirectory() as folder:
            executable = build_harness(Path(folder))
            def run_live(action, text="", value=0, silent=False, extra=""):
                return run_client(executable, telegram_request, token, chat_id, action,
                                  text, value, silent, extra)

            if args.poll_commands:
                result, username = run_live("identity")
                if result[0] != 0:
                    parser.exit(1, f"Bot lookup failed (HTTP {result[1]}, client error {result[0]}).\n")
                result, commands = run_live("poll", username, args.offset, extra=args.wait)
                if result[0] != 0:
                    parser.exit(1, f"Command poll failed (HTTP {result[1]}, client error {result[0]}).\n")
                print(json.dumps({"next_offset": result[3], "commands": commands}))
                return
            if args.create_topic:
                result = run_live("create", args.create_topic)
                if result[0] != 0:
                    parser.exit(1, f"Topic creation failed (HTTP {result[1]}, client error {result[0]}).\n")
                thread_id = result[3]
                print(f"Created Telegram topic {thread_id}.")
            action = "photo" if args.photo else "video" if args.video else "send"
            text = args.caption if args.caption is not None else "ESP32 Telegram client test from the host."
            result = run_live(action, text, thread_id, silent=True, extra=args.photo or args.video or "")
            if result[0] != 0:
                parser.exit(1, f"Message failed (HTTP {result[1]}, client error {result[0]}).\n")
            print(f"Telegram accepted the test message (HTTP {result[1]}).")
    except (OSError, http.client.HTTPException, RuntimeError, subprocess.SubprocessError):
        parser.exit(1, "Host build or HTTPS request failed. Check the build prerequisites and network.\n")


if __name__ == "__main__":
    main()
