"""Stream each camera through the live website as a remote viewer.

For each camera (one at a time): open the live remote viewer, connect with the
camera password, stream for 5 seconds and disconnect. The cameras must already
be provisioned on Wi-Fi with that password (for example by boards_test.sh).

Two ways to run it:

- From this computer (default): camera IDs are read from the boards over USB,
  and Chromium runs on the test VM (see remote_browser.py) so the website sees
  another public IP. The password comes from tests/.secrets/e2e.yaml.
- In CI or on any other machine: pass --camera ID for each camera and
  --browser local. Cameras are then labelled camera 1, 2, … The machine itself is the remote viewer; the password comes
  from the E2E_CAMERA_PASSWORD environment variable (a CI secret) when it is set.

Neither the password nor the camera IDs are printed: all output is scrubbed of
both, so CI logs can be shared.
"""
import argparse
import fcntl
import os
from pathlib import Path
import re
import subprocess
import sys
import time

from conftest_helpers import compose_config, credential_redactor
import remote_browser

ROOT = Path(__file__).resolve().parents[2]
VIEWER = remote_browser.SITE + 'projects/webrtc'
MANUAL = ROOT / 'tests/webrtc/manual'


def camera_id(port):
    """Reset the board and read its camera ID once it reaches signaling."""
    import serial
    with serial.Serial(port, 115200, timeout=.2) as console:
        console.dtr = False
        for _ in range(2):  # The ESP32-CAM's FT232R can garble the first boot lines.
            console.rts = True
            time.sleep(.1)
            console.rts = False
            buffer, deadline = '', time.monotonic() + 60
            while time.monotonic() < deadline and 'Private signaling connected' not in buffer:
                buffer += console.read(4096).decode(errors='replace')
                if 'waiting for USB provisioning' in buffer:
                    raise RuntimeError('The board is not provisioned; run tests/webrtc/boards_test.sh first')
            if 'Private signaling connected' not in buffer:
                raise RuntimeError('The board did not connect to the signaling server within 60 seconds')
            found = re.search(r'Remote camera ID: ([A-F0-9]{12})', buffer)
            if found:
                return found[1]
    raise RuntimeError('Could not read the camera ID from the board')


def usb_cameras(devices, overrides):
    """Yield (label, camera ID or error) for each board, holding its test lock."""
    sys.path.insert(0, str(ROOT / 'python'))
    from esp32_workspace.flashing import detect_port
    for device in devices:
        board = compose_config(ROOT / 'config', 'firmware', [f'device={device}']).board
        folder = ROOT / 'build/webrtc' / board
        folder.mkdir(parents=True, exist_ok=True)
        with (folder / '.boards-test.lock').open('a') as lock:  # Shared with boards_test.sh.
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                yield device, RuntimeError(f'Another board test is using {board}')
                continue
            try:
                port = overrides.get(device) or detect_port(ROOT, board)
                print(f'{device}: reading the camera ID on {port}…', flush=True)
                yield device, camera_id(port)
            except Exception as error:  # Reported per board; the other boards still run.
                yield device, error


def id_forms(camera):
    """The ways a camera ID (Wi-Fi MAC) can appear in output."""
    pairs = [camera[i:i + 2] for i in range(0, 12, 2)]
    forms = [camera, ':'.join(pairs), '-'.join(pairs)]
    return forms + [form.lower() for form in forms]


def camera_password(use_environment):
    value = os.environ.get('E2E_CAMERA_PASSWORD') if use_environment else None
    if value is None:
        from boards_launcher import credentials
        return credentials()['E2E_CAMERA_PASSWORD']
    if not 12 <= len(value.encode('utf-8')) <= 96 or any(c in value for c in '\r\n\0'):
        raise RuntimeError('E2E_CAMERA_PASSWORD must be 12–96 UTF-8 bytes without newlines')
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--device', action='append', help='Limit to a configured device; repeat to select several')
    parser.add_argument('--port', action='append', default=[], metavar='DEVICE=PATH',
                        help='Override USB detection for a selected device')
    parser.add_argument('--camera', action='append', metavar='ID',
                        help='Camera ID (12 hex digits) instead of reading it over USB; repeat for several')
    parser.add_argument('--browser', choices=('vm', 'local'), default='vm',
                        help='Run Chromium on the test VM (default) or on this machine (CI)')
    parser.add_argument('--seconds', type=float, default=5, help='How long to stream each camera')
    parser.add_argument('--setup-vm', action='store_true', help='Install the test browser on the VM and exit')
    args = parser.parse_args()
    if args.setup_vm:
        from boards_launcher import secrets_file
        remote_browser.setup(remote_browser.vm_settings(secrets_file()))
        return 0
    if args.camera:
        if args.device or args.port:
            parser.error('--camera replaces USB detection; do not combine it with --device or --port')
        if any(not re.fullmatch(r'[A-Fa-f0-9]{12}', c) for c in args.camera):
            parser.error('--camera must be a 12-digit hexadecimal camera ID')
        # Labelled by position: camera IDs are never printed (CI logs are shared).
        cameras = [(f'camera {n}', c.upper()) for n, c in enumerate(args.camera, 1)]
    else:
        config = compose_config(ROOT / 'tests/webrtc/config', 'e2e')
        devices = args.device if args.device is not None else list(config.devices)
        if not devices or len(set(devices)) != len(devices) or any(d not in config.devices for d in devices):
            parser.error('Choose distinct devices listed in tests/webrtc/config/e2e.yaml')
        overrides = dict(override.partition('=')[::2] for override in args.port)
        if any(d not in devices or not p for d, p in overrides.items()):
            parser.error('--port must be DEVICE=PATH for a selected device')
        cameras = None
    password = camera_password(args.browser == 'local')
    redact = credential_redactor([password])
    env = dict(os.environ)
    env.pop('E2E_CAMERA_PASSWORD', None)  # Passed to the check on stdin only.
    viewer = None
    try:
        if args.browser == 'vm':
            from boards_launcher import secrets_file
            vm = remote_browser.vm_settings(secrets_file())
            host_ip, vm_ip = remote_browser.host_public_ip(), remote_browser.vm_public_ip(vm)
            print(f'Starting the test browser on the VM ({vm_ip}); this computer is {host_ip}…', flush=True)
            env['E2E_BROWSER_WS'], viewer = remote_browser.start(vm)
            env.update(HOST_PUBLIC_IP=host_ip, E2E_BROWSER_PUBLIC_IP=vm_ip)
            subprocess.run([sys.executable, str(MANUAL / 'check_egress.py')], cwd=ROOT, env=env, check=True)
        else:
            env.pop('E2E_BROWSER_WS', None)
            print(f'Viewing from this machine ({remote_browser.host_public_ip()})', flush=True)
        failed, total = [], 0
        for label, camera in cameras or usb_cameras(devices, overrides):
            total += 1
            if isinstance(camera, Exception):
                print(f'{label}: FAIL: {redact(str(camera))}', flush=True)
                failed.append(label)
                continue
            redact_all = credential_redactor([password, *id_forms(camera)])
            print(f'{label}: streaming for {args.seconds:g} s on {VIEWER}…', flush=True)
            result = subprocess.run([sys.executable, str(MANUAL / 'check_web_stream.py'), '--url', VIEWER,
                                     '--mac', camera, '--seconds', str(args.seconds)],
                                    cwd=ROOT, env=env, input=password + '\n', text=True, capture_output=True)
            print(redact_all(result.stdout + result.stderr).rstrip(), flush=True)
            if result.returncode:
                failed.append(label)
    finally:
        if viewer:
            remote_browser.stop(viewer)
    print(f'Web test: {total - len(failed)}/{total} cameras streamed'
          + (f'; failed: {", ".join(failed)}' if failed else ''), flush=True)
    return 1 if failed else 0


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except (RuntimeError, ValueError, OSError, subprocess.CalledProcessError) as error:
        print(f'Web test launcher: {error}', file=sys.stderr)
        raise SystemExit(1) from None
    except KeyboardInterrupt:
        print('Web test interrupted.', file=sys.stderr)
        raise SystemExit(130) from None
