"""Run the hardware tests one board at a time, or build a single board.

The tests use locally built firmware and a locally served website. This
computer joins the cameras' Wi-Fi for the run (see wifi_link.py) so the local
viewer checks can reach the boards.
"""
import argparse
import fcntl
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import json

import yaml

from conftest_helpers import (BOARD_CREDENTIAL_ENV, BOARD_TELEGRAM_TOKEN_ENV,
                              compose_config, credential_redactor)
import wifi_link

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'python'))
from esp32_workspace.flashing import detect_port  # noqa: E402


def firmware_build(device):
    config = compose_config(ROOT / 'config', 'firmware', [f'device={device}'])
    board = config.board
    folder = ROOT / 'build' / 'webrtc' / board
    if not (folder / 'sdkconfig').is_file():
        raise RuntimeError(f'Configure signaling in build/webrtc/{board}/sdkconfig before hardware tests')
    components = folder / 'managed_components'
    components.mkdir(parents=True, exist_ok=True)
    lock = folder / 'dependencies.lock'
    if not lock.exists():
        shutil.copyfile(ROOT / 'projects/webrtc/dependencies.lock', lock)
    command = ['docker', 'run', '--rm']
    for name in ('tools/build.py', 'tools/_docker.py', 'python', 'config', 'boards', 'cmake', 'projects/common', 'projects/webrtc'):
        command += ['--mount', f'type=bind,source={ROOT / name},target=/workspace/{name},readonly']
    for source, target in ((folder, f'build/webrtc/{board}'),
                           (components, 'projects/webrtc/managed_components'),
                           (lock, 'projects/webrtc/dependencies.lock')):
        command += ['--mount', f'type=bind,source={source},target=/workspace/{target}']
    command += ['-e', 'ESP32_IN_DOCKER=1', '-e', 'PYTHONPATH=/workspace/python',
                'espressif/idf:v6.1', 'bash', '-c',
                'python -m pip install --quiet hydra-core && exec python /workspace/tools/build.py project=webrtc "device=$1"',
                'bash', device]
    return subprocess.call(command, cwd=ROOT)


def secrets_file():
    path = ROOT / 'tests/.secrets/e2e.yaml'
    try:
        values = yaml.safe_load(path.read_text(encoding='utf-8'))
    except FileNotFoundError:
        raise RuntimeError('Create tests/.secrets/e2e.yaml with the board test credentials') from None
    except (yaml.YAMLError, UnicodeError):
        raise RuntimeError('tests/.secrets/e2e.yaml must contain valid UTF-8 YAML') from None
    if not isinstance(values, dict):
        raise RuntimeError('tests/.secrets/e2e.yaml must contain a mapping')
    return values


def credentials(values=None):
    values = secrets_file() if values is None else values
    env = {}
    fields = (('wifi_ssid', 1, 32), ('wifi_password', 1, 64), ('camera_password', 12, 96))
    for name, (key, minimum, maximum) in zip(BOARD_CREDENTIAL_ENV, fields, strict=True):
        value = values.get(key)
        if not isinstance(value, str) or any(c in value for c in '\r\n\0'):
            raise RuntimeError(f'{key} must be a quoted string without newlines or NUL bytes')
        if not minimum <= len(value.encode('utf-8')) <= maximum:
            raise RuntimeError(f'{key} must be {minimum}–{maximum} UTF-8 bytes')
        env[name] = value
    token = values.get('bot_token', '')
    if not isinstance(token, str) or (token and (len(token) > 128 or
                                              not re.fullmatch(r'[0-9]+:[A-Za-z0-9_-]+', token))):
        raise RuntimeError('bot_token must be a valid Telegram bot token or an empty string')
    env[BOARD_TELEGRAM_TOKEN_ENV] = token
    return env


TELEGRAM_WAIT_SECONDS = 15 * 60


def telegram_group_seen(token, wait=0):
    """Whether the bot has a pending update from a group, waiting up to `wait` s.

    Without an offset getUpdates acknowledges nothing, so the board and the
    tests still see the same updates afterwards.
    """
    request = urllib.request.Request(
        f'https://api.telegram.org/bot{token}/getUpdates',
        data=json.dumps({'limit': 8, 'timeout': wait}).encode(),
        headers={'Content-Type': 'application/json'})
    with urllib.request.urlopen(request, timeout=wait + 15) as response:
        updates = json.load(response).get('result') or []
    for update in updates:
        event = update.get('my_chat_member') or update.get('message') or {}
        chat = event.get('chat') or {}
        if chat.get('type') in ('group', 'supergroup') and chat.get('id', 0) < 0:
            return True
    return False


def wait_for_telegram_group(token):
    # Bots learn their group only from updates, which Telegram keeps for 24
    # hours: wait for someone to post in the group before the run starts.
    try:
        if telegram_group_seen(token):
            print('Telegram: the bot has a recent message from its group.', flush=True)
            return
        print('Telegram: the bot has no recent message from its group. Post a message mentioning the bot '
              '(for example "@YourBot hi") in the test group; the tests start when it arrives. '
              'Press Ctrl+C to stop.', flush=True)
        deadline = time.monotonic() + TELEGRAM_WAIT_SECONDS
        while time.monotonic() < deadline:
            if telegram_group_seen(token, wait=50):
                print('Telegram: group message received.', flush=True)
                return
        print(f'Telegram: no group message after {TELEGRAM_WAIT_SECONDS // 60} minutes; '
              'continuing, the Telegram tests will fail.', flush=True)
    except (OSError, ValueError) as error:
        # Never print the request URL: it contains the bot token.
        print(f'Telegram: could not check the bot for group messages ({type(error).__name__}); continuing.', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--device', action='append', help='Limit to a configured device; repeat to select several')
    parser.add_argument('--port', action='append', default=[], metavar='DEVICE=PATH',
                        help='Override USB detection for a selected device; repeat for multiple devices')
    parser.add_argument('--collect-only', action='store_true', help='List tests without accessing hardware or credentials')
    parser.add_argument('--build', metavar='DEVICE', help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.build:
        return firmware_build(args.build)
    config = compose_config(ROOT / 'tests/webrtc/config', 'e2e')
    devices = args.device if args.device is not None else list(config.devices)
    if not devices or len(set(devices)) != len(devices) or any(d not in config.devices for d in devices):
        parser.error('Choose distinct devices listed in tests/webrtc/config/e2e.yaml')
    overrides = {}
    for override in args.port:
        device, separator, port = override.partition('=')
        if not separator or device not in devices or not port or device in overrides:
            parser.error('--port must be DEVICE=PATH for a selected device, once per device')
        overrides[device] = port
    boards = [compose_config(ROOT / 'config', 'firmware', [f'device={d}']).board for d in devices]
    if len(set(boards)) != len(boards):
        parser.error('Selected devices must have distinct board build directories')
    command = [sys.executable, '-m', 'pytest', '-p', 'no:xdist', 'tests/webrtc/e2e', '--tb=short']
    for device in devices:
        command += ['--board-device', device]
    if args.collect_only:
        command += ['-q', '--collect-only']
        return subprocess.call(command, cwd=ROOT)
    for executable in ('docker', 'npm', 'node'):
        if not shutil.which(executable):
            raise RuntimeError(f'{executable} is required')
    subprocess.run(['docker', 'info', '--format', '{{.ServerVersion}}'], check=True, stdout=subprocess.DEVNULL)
    if not Path(config.browser).is_file():
        raise RuntimeError('Set browser in tests/webrtc/config/e2e.yaml to an installed Chromium executable')
    locks = []
    wifi = None
    try:
        ports = []
        for device, board in zip(devices, boards):
            folder = ROOT / 'build/webrtc' / board
            if not (folder / 'sdkconfig').is_file():
                raise RuntimeError(f'Missing build/webrtc/{board}/sdkconfig')
            lock = (folder / '.boards-test.lock').open('a')
            locks.append(lock)
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                raise RuntimeError(f'Another board test is using {board}') from None
            try:
                port = overrides[device] if device in overrides else detect_port(ROOT, board)
            except ValueError as error:
                raise RuntimeError(f'{device}: {error} Use --port {device}=/dev/<port>.') from None
            path = Path(port).resolve()
            if not path.is_char_device():
                raise RuntimeError(f'{device}: {port} is not a serial device')
            ports.append(str(path))
            command += ['--board-port', f'{device}={path}']
        if len(set(ports)) != len(ports):
            raise RuntimeError('Multiple devices resolve to the same USB port')
        board_env = credentials()
        redact = credential_redactor(board_env.values())
        env = {**os.environ, **board_env}
        reports = ROOT / 'build/board-tests'
        reports.mkdir(parents=True, exist_ok=True)
        report = Path(tempfile.mkdtemp(prefix='run-', dir=reports))
        print(f'Full test report: {report / "run.log"}', flush=True)
        # Waits for a group message before the boards are touched.
        if board_env[BOARD_TELEGRAM_TOKEN_ENV]:
            wait_for_telegram_group(board_env[BOARD_TELEGRAM_TOKEN_ENV])
        wifi = wifi_link.connect(board_env['E2E_WIFI_SSID'], board_env['E2E_WIFI_PASSWORD'],
                                 config.get('wifi_module'), ROOT / 'build/board-tests/wifi.lock')
        print(f'Running board tests in order: {", ".join(devices)}', flush=True)
        command += ['-v', '--junitxml', str(report / 'results.xml'), '-o', 'junit_logging=all']
        with (report / 'run.log').open('x') as log:
            (report / 'run.log').chmod(0o600)
            with subprocess.Popen(command, cwd=ROOT, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, env=env, encoding='utf-8',
                                  errors='replace') as process:
                for line in process.stdout:
                    line = redact(line)
                    log.write(line)
                    log.flush()
                    print(line, end='', flush=True)
                return process.wait()
    finally:
        if wifi:
            wifi_link.disconnect(wifi)
        for lock in locks:
            lock.close()


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except (RuntimeError, ValueError, OSError, subprocess.CalledProcessError) as error:
        print(f'Board test launcher: {error}', file=sys.stderr)
        raise SystemExit(1) from None
    except KeyboardInterrupt:
        print('Board tests interrupted.', file=sys.stderr)
        raise SystemExit(130) from None
