"""Shared configuration and diagnostic helpers for WebRTC tests."""
import json
import re

from hydra import compose, initialize_config_dir


def compose_config(config_dir, config_name, overrides=()):
    with initialize_config_dir(config_dir=str(config_dir), version_base='1.3'):
        return compose(config_name=config_name, overrides=list(overrides))


BOARD_CREDENTIAL_ENV = ('E2E_WIFI_SSID', 'E2E_WIFI_PASSWORD', 'E2E_CAMERA_PASSWORD')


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
