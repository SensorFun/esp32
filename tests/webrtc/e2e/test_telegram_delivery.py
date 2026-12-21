"""Exercise delivery and cleanup in a real Telegram topic using the C++ client."""

import json
from pathlib import Path
import sys

import pytest


sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from test_telegram import build_harness, run_client, telegram_request  # noqa: E402


def test_telegram_sends_and_deletes_its_own_message(telegram_credentials, tmp_path):
    token, thread_id = telegram_credentials
    try:
        executable = build_harness(tmp_path)
    except FileNotFoundError as error:
        pytest.skip(str(error))

    error, status, _, chat_id = run_client(executable, telegram_request, token, 0, "discover", "")
    assert (error, status) == (0, 200), "Telegram group discovery failed"
    assert chat_id < 0, ("No recent group update was available for the Telegram bot; "
                         "post a message mentioning the bot in the test group, then run again")

    sent = {}

    def record_send(path, body, *, content_type):
        status, raw = telegram_request(path, body, content_type=content_type)
        if status == 200 and raw:
            response = json.loads(raw)
            if response.get("ok"):
                sent.update(response["result"])
        return status, raw

    try:
        result = run_client(executable, record_send, token, chat_id, "send_id",
                            "ESP32 Telegram end-to-end test", thread_id, silent=True)
        assert result[:3] == (0, 200, 0), "Telegram did not accept the test message"
        assert sent["chat"]["id"] == chat_id
        assert sent["message_thread_id"] == thread_id
        assert sent["message_id"] == result[3] > 0
    finally:
        # Use the ID from this exact send, even if the routing checks failed.
        message_id = sent.get("message_id")
        if message_id and sent.get("chat", {}).get("id") == chat_id:
            deleted = run_client(executable, telegram_request, token, chat_id, "delete",
                                 "", message_id)
            assert deleted == (0, 200, 0, message_id), f"Cleanup failed for test message {message_id}"
            print(f"Telegram confirmed deletion of test message {message_id}.")
