# Telegram bot client

Add `projects/common` to `EXTRA_COMPONENT_DIRS` and add `telegram` to the
calling component's `PRIV_REQUIRES`. Enable the ESP-IDF certificate bundle
(`CONFIG_MBEDTLS_CERTIFICATE_BUNDLE`). Call the client from a task once the
device has internet access and a synchronized clock.

```cpp
#include "common/telegram.h"

common::Telegram telegram(bot_token, group_chat_id);
int32_t thread_id = saved_thread_id;
if (thread_id == 0) {
    const auto result = telegram.create_topic(sensor_name, thread_id);
    if (!result) {
        // Report the failure to the provisioning caller.
        return;
    }
    // Save thread_id with the device's Telegram settings before sending a message.
}
const auto result = telegram.send_message("Sensor is online.", thread_id);
```

Telegram groups must have Topics enabled for `create_topic`. Give the bot
the **Manage Topics** admin permission. Each device can share the same bot
and chat while persisting its own thread ID. Reuse the saved ID across
reboots. For chat-wide messages, omit the thread ID. For silent delivery,
pass `true` as the third argument to `send_message`.

Calls block and return an ESP-IDF error code, the HTTP status if available,
and Telegram's retry delay in seconds when provided. The client does not
retry requests. A topic creation request that times out may already have
created the topic, so check before retrying. The caller owns credential
storage and the saved topic ID.

Use `send_document` to attach an original file, such as a JPEG at its full
resolution. Pass an `int32_t *` as the final argument to a send method to
receive the sent message ID. Use `delete_message(id)` to
delete that specific message from the configured chat.

## Photos and videos

Call `send_photo(media, caption, thread_id, silent)` for a photo or
`send_video(media, caption, thread_id, silent)` for an MP4. Give
`TelegramMedia` a filename, the total size, and a reader callback. The client
uploads in chunks, so the callback can read directly from a file or a camera
buffer. Keep the source open and positioned at its start until the call
returns. Filenames accept ASCII letters, digits, periods, underscores, and
hyphens. The caption is plain text.

```cpp
common::TelegramMedia media{
    "motion.mp4", video_size,
    [](void *context, uint8_t *buffer, size_t capacity) {
        return fread(buffer, 1, capacity, static_cast<FILE *>(context));
    },
    video_file,
};
const auto result = telegram.send_video(media, "Motion detected", thread_id);
```

## Receiving commands

Call `get_bot_username` once, then call
`poll_commands(username, offset, batch)` from a background task. Start with
offset zero. Each command has a name, arguments, sender ID, topic ID, and
update ID. The client accepts commands from the configured chat, including
commands addressed to this bot by username. Advance to `batch.next_offset`
after processing the batch, even if it contains zero commands. Save the
offset across restarts if the application needs to avoid replaying old
commands.

Use one update consumer per bot token. With several devices using the same
token, let one consumer dispatch commands for them. The application decides
which sender IDs and topic IDs may trigger actions.

## Host tests

From the repository root, run `python -m pytest tests/test_telegram.py` to
test the C++ client with mocked HTTP. The host tests need a C and C++ compiler
and the cJSON source downloaded by a WebRTC firmware build.

Run `python tests/test_telegram.py` for a live test that prompts for the bot
token and group chat ID and posts one silent message. Add `--thread-id ID`
to target an existing topic or `--create-topic NAME` to create a topic and
post the test message there. For a noninteractive run, pass
`--credentials .secrets/telegram-test.json` with `bot_token` and `chat_id`
fields and an optional `thread_id`. The host uses Python HTTPS; the ESP-IDF
network path is exercised only when the firmware runs on hardware.

Use `--photo IMAGE --caption TEXT` or `--video CLIP.mp4 --caption TEXT` for
live media tests. To read a batch without executing any device action, use
`--poll-commands`. Send a group command such as `/status` to test receipt.
Use `--offset N` to resume at the returned `next_offset`.

For single-group setup, add the bot to the intended group, then run
`python tests/test_telegram.py --discover-chat --credentials .secrets/telegram-test.json`.
This lookup needs only `bot_token` and prints the first eligible group ID from
pending updates. Save that number as `chat_id` for subsequent runs.
`--list-chats` shows all groups in pending updates. Telegram retains updates
for up to 24 hours.
