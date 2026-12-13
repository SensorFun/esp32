"""Hardware fixtures for the configured ESP32 board tests."""
from functools import cache
import os
from pathlib import Path
import re
import subprocess
import sys

from hydra import compose, initialize_config_dir
import pytest
import yaml

ROOT = Path(__file__).resolve().parents[3]
TESTS_CONFIG = ROOT / "tests" / "webrtc" / "config"
sys.path.insert(0, str(ROOT / "python"))
from esp32_workspace.flashing import detect_port  # noqa: E402

sys.path.insert(0, str(TESTS_CONFIG.parent))
from conftest_helpers import BOARD_CREDENTIAL_ENV, BOARD_TELEGRAM_TOKEN_ENV, credential_redactor  # noqa: E402

_terminal = None


@pytest.hookimpl(trylast=True)
def pytest_configure(config):
    global _terminal
    _terminal = config.pluginmanager.getplugin('terminalreporter')


def pytest_runtest_logreport(report):
    # Show each failure before the suite moves on to the next test.
    if report.failed and _terminal is not None:
        _terminal.write_sep('=', f'Board failure: {report.nodeid}')
        _terminal.write_line(str(report.longrepr))
        for output in (report.capstdout, report.capstderr):
            if output:
                _terminal.write_line('\n'.join(output.splitlines()[-80:]))


@pytest.hookimpl(hookwrapper=True)
def pytest_runtest_makereport(item, call):
    outcome = yield
    report = outcome.get_result()
    telegram = getattr(item, 'funcargs', {}).get('telegram_credentials')
    secrets = [os.environ.get(name) for name in (*BOARD_CREDENTIAL_ENV, BOARD_TELEGRAM_TOKEN_ENV)]
    if telegram:
        secrets.append(telegram[0])
    redact = credential_redactor(secrets)
    report.sections = [(name, redact(content)) for name, content in report.sections]
    if report.longrepr is not None:
        original = report.longreprtext
        redacted = redact(original)
        if redacted != original:
            report.longrepr = redacted
    xml_path = item.config.getoption('xmlpath')
    if report.failed and xml_path:
        name = re.sub(r'[^a-zA-Z0-9_.-]', '_', report.nodeid)
        path = Path(xml_path).parent / f'{name}.{report.when}.failure.log'
        descriptor = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(descriptor, 'w') as output:
            output.write(str(report.longrepr) + '\n' + report.capstdout + '\n' + report.capstderr)


class Secret(str):
    """A string that never reveals its value in a repr/traceback/locals dump.

    pytest prints fixture values verbatim (via repr) in failure reports, so a
    plain str/tuple holding a real credential leaks into the terminal and any
    captured log on the very first failure. __str__ still returns the real
    value, so formatting/encoding/subprocess use is unaffected.
    """
    __slots__ = ()

    def __repr__(self):
        return "<redacted>"


def _compose(config_dir, config_name, overrides=()):
    # Each call opens and tears down its own Hydra context, so composing the
    # per-device "firmware" config repeatedly here is safe and side-effect-free
    # (no chdir/logging; that only happens under a real @hydra.main entrypoint).
    with initialize_config_dir(config_dir=str(config_dir), version_base="1.3"):
        return compose(config_name=config_name, overrides=list(overrides))


def _board_name(device):
    return _compose(ROOT / "config", "firmware", [f"device={device}"]).board


def pytest_addoption(parser):
    parser.addoption('--board-port', action='append', default=[], help='USB port override as DEVICE=PATH')
    parser.addoption('--board-device', action='append', help='Select a device from tests/webrtc/config/e2e.yaml')


@cache
def _board_params(selected):
    e2e = _compose(TESTS_CONFIG, "e2e")
    if not e2e.devices:
        raise pytest.UsageError("tests/webrtc/config/e2e.yaml lists no devices; set devices to the boards under test")
    devices = selected if selected is not None else list(e2e.devices)
    if len(set(devices)) != len(devices) or any(d not in e2e.devices for d in devices):
        raise pytest.UsageError('Select distinct devices listed in tests/webrtc/config/e2e.yaml')
    params = [{"device": device, "board": _board_name(device), "browser": e2e.browser}
              for device in devices]
    if len({p['board'] for p in params}) != len(params):
        raise pytest.UsageError('Devices must have distinct board build directories')
    return params


def pytest_generate_tests(metafunc):
    if "board" not in metafunc.fixturenames:
        return
    selected = metafunc.config.getoption('--board-device')
    # Reuse the same parameter objects for both tests so pytest shares the
    # session-scoped firmware build between them.
    params = _board_params(tuple(selected) if selected is not None else None)
    metafunc.parametrize("board", params, ids=[p['device'] for p in params], indirect=True)


@pytest.hookimpl(trylast=True)
def pytest_collection_modifyitems(items):
    # Keep the original test order within each device and run the devices in
    # the order they were parametrized (configuration or --device order).
    items.sort(key=lambda item: getattr(getattr(item, 'callspec', None), 'indices', {}).get('board', -1))


@pytest.fixture(scope="session")
def board(request, board_credentials):
    info = dict(request.param)
    if not info["browser"]:
        raise pytest.UsageError("tests/webrtc/config/e2e.yaml: set browser to an installed Chromium executable")
    overrides = dict(option.split('=', 1) for option in request.config.getoption('--board-port'))
    device = info["device"]
    info["port"] = overrides[device] if device in overrides else detect_port(ROOT, info["board"])
    command = [sys.executable, str(ROOT / 'tests/webrtc/boards_launcher.py'), '--build', device]
    xml_path = request.config.getoption('xmlpath')
    print(f'Building firmware for {device}…', flush=True)
    if xml_path:
        log = Path(xml_path).parent / f'build-{device}.log'
        descriptor = os.open(log, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(descriptor, 'w') as output:
            result = subprocess.run(command, cwd=ROOT, stdout=output, stderr=subprocess.STDOUT)
        if result.returncode:
            redact = credential_redactor(board_credentials)
            tail = log.read_text(errors='replace').splitlines()[-15:]
            print(redact('\n'.join(tail)), flush=True)
            pytest.fail(f'Firmware build failed for {device}. See {log}', pytrace=False)
    elif subprocess.run(command, cwd=ROOT).returncode:
        pytest.fail(f'Firmware build failed for {device}', pytrace=False)
    return info


@pytest.fixture(scope="session")
def board_credentials():
    try:
        return tuple(Secret(os.environ[name]) for name in BOARD_CREDENTIAL_ENV)
    except KeyError:
        raise pytest.UsageError("Run hardware tests with tests/webrtc/boards_test.sh") from None


@pytest.fixture(scope="session")
def board_bot_token():
    return Secret(os.environ.get(BOARD_TELEGRAM_TOKEN_ENV, ""))


@pytest.fixture(scope="session")
def telegram_credentials():
    try:
        settings = yaml.safe_load((ROOT / "tests/.secrets/e2e.yaml").read_text()) or {}
        token = Secret(settings["bot_token"])
        thread_id = int(settings["thread_id"])
    except (FileNotFoundError, KeyError):
        pytest.skip("Set bot_token and thread_id in tests/.secrets/e2e.yaml")
    except (OSError, TypeError, ValueError, yaml.YAMLError):
        pytest.fail("Could not read valid Telegram credentials", pytrace=False)
    if not token:
        pytest.skip("Telegram is disabled in tests/.secrets/e2e.yaml")
    if len(token) > 128 or not re.fullmatch(r"[0-9]+:[A-Za-z0-9_-]+", token) or not 0 < thread_id < (1 << 31):
        pytest.fail("Telegram credentials require a valid bot token and topic ID", pytrace=False)
    return token, thread_id
