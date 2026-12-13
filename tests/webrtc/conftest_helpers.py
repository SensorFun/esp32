"""Shared configuration and diagnostic helpers for WebRTC tests."""
import json
import re

from hydra import compose, initialize_config_dir


def compose_config(config_dir, config_name, overrides=()):
    with initialize_config_dir(config_dir=str(config_dir), version_base='1.3'):
        return compose(config_name=config_name, overrides=list(overrides))


BOARD_CREDENTIAL_ENV = ('E2E_WIFI_SSID', 'E2E_WIFI_PASSWORD', 'E2E_CAMERA_PASSWORD')
BOARD_TELEGRAM_TOKEN_ENV = 'E2E_TELEGRAM_BOT_TOKEN'


def expect_wifi_join(setup, *, timeout):
    from playwright.sync_api import expect

    success = 'Connected. Your settings are saved.'
    status = setup.locator('#status')
    joined = status.filter(has_text=re.compile(r'^' + re.escape(success) + r'$'))
    # The setup page re-enables Save and connect only when the join fails
    # or its USB status retries are exhausted.
    failed = setup.locator('#save:enabled')
    expect(joined.or_(failed).first).to_be_visible(timeout=timeout)
    expect(status).to_have_text(success, timeout=1000)


def credential_redactor(values):
    variants = {
        variant
        for value in values if value
        for variant in (value, repr(value)[1:-1], json.dumps(value)[1:-1], json.dumps(value, ensure_ascii=False)[1:-1])
    }
    if not variants:
        return str
    pattern = re.compile('|'.join(re.escape(value) for value in sorted(variants, key=len, reverse=True)))
    return lambda text: pattern.sub('<redacted>', text)
