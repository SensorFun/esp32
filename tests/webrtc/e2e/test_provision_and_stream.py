"""Flash a board, provision it like a real user, and stream through the real
public signaling tunnel from a locally served copy of the website.

This is the full first-run path end to end: build + flash the firmware,
`wifi-reset` any previous provisioning and check the board then waits for USB
provisioning without opening a setup access point, provision fresh through the
browser over USB (a failed first attempt must not open one either), verify
Wi-Fi recovery and reapply the configured camera password. Check that the local
viewer requires the password and that the board reaches the public signaling server,
then drive a real browser against a local static build of the site to
confirm it streams with default settings. Then change and save every available
camera setting once, verify it after one reboot, and reset and save the defaults.

Runs once per board listed in tests/webrtc/config/e2e.yaml (see tests/webrtc/e2e/conftest.py);
each board's USB port is auto-detected, since it can change between runs.
Assumes `tools/build.py`/`tools/flash.py` already have a working local
sdkconfig for that device (board selection and signaling API secret
configured via menuconfig, matching the built-in signaling service), per
tools/signal_server/README.md and projects/webrtc/README.md. Does not touch
tools/signal_server/.secrets or any other board's saved provisioning.
"""
from collections import deque
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import re
import secrets
import subprocess
import sys
from threading import Event, Thread
import time

import serial
from playwright.sync_api import expect, sync_playwright
from conftest_helpers import credential_redactor, expect_wifi_join

ROOT = Path(__file__).resolve().parents[3]


class QuietHandler(SimpleHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def translate_path(self, path):
        # Like GitHub Pages: /projects/webrtc serves projects/webrtc.html.
        local = super().translate_path(path)
        return local + '.html' if not Path(local).exists() and Path(local + '.html').is_file() else local


def run(args, cwd=ROOT, *, stage, **kwargs):
    result = subprocess.run(args, cwd=cwd, **kwargs)
    if result.returncode:
        raise RuntimeError(f'{stage} failed (exit {result.returncode}); see captured output and the full run report')


def wait_for(console, *needles, timeout, on_line=None):
    deadline = time.monotonic() + timeout
    buffer = ''
    while time.monotonic() < deadline:
        chunk = console.read(4096).decode(errors='replace')
        if chunk and on_line:
            for line in chunk.splitlines():
                on_line(line)
        buffer += chunk
        if all(needle in buffer for needle in needles):
            return buffer
        if 'Guru Meditation' in buffer or 'abort() was called' in buffer:
            raise RuntimeError('Firmware crashed while waiting for: ' + ', '.join(needles))
    raise TimeoutError('Timed out waiting for: ' + ', '.join(needles))


def assert_no_access_point(output):
    # ESP-IDF logs "mode : sta (...)" or "mode : sta (...) + softAP (...)".
    assert 'softAP' not in output and 'Setup Wi-Fi:' not in output, 'The board opened a setup access point'


def reset_to_setup(port):
    # A board left over from a previous run is already connected to Wi-Fi;
    # wifi-reset clears its saved credentials and restarts. Wi-Fi setup is
    # USB-only: the board must wait for it instead of opening an access point.
    console = serial.Serial(port, 115200, timeout=.2)
    try:
        console.dtr = False
        console.rts = True
        time.sleep(.1)
        console.rts = False
        # Right after esptool's own post-flash reset, the app's console reader
        # task needs a moment to start; wait for its startup banner before
        # writing, or the command can land before anything is reading stdin.
        wait_for(console, 'Type wifi-reset', timeout=30)
        console.write(b'wifi-reset\n')
        # Startup logs the radio mode before the provisioning state.
        assert_no_access_point(wait_for(console, 'wifi:mode', 'No saved Wi-Fi; waiting for USB provisioning', timeout=60))
    finally:
        console.close()


def provision_telegram(port, token):
    with serial.Serial(baudrate=115200, timeout=.2, write_timeout=3) as console:
        console.port = port
        console.dtr = console.rts = False
        console.open()

        def exchange(command):
            console.write(f'sensorfan-usb telegram {command}\n'.encode('ascii'))
            deadline = time.monotonic() + 4
            buffer = b''
            prefix = b'SENSORFUN_USB '
            while time.monotonic() < deadline:
                buffer += console.read(4096)
                lines = buffer.split(b'\n')
                buffer = lines.pop()
                for line in lines:
                    if prefix not in line:
                        continue
                    try:
                        reply = json.loads(line.split(prefix, 1)[1])
                    except ValueError:
                        continue
                    if reply.get('result', '').startswith('telegram_'):
                        return reply
            return {}

        for _ in range(3):
            if exchange('status').get('result') == 'telegram_status':
                break
        else:
            raise RuntimeError('The board did not answer the Telegram USB status command')
        reply = exchange(f'set {token}')
        if reply.get('result') != 'telegram_saved':
            raise RuntimeError('The board did not confirm saving the Telegram bot token')
        deadline = time.monotonic() + 90
        state = reply.get('telegram')
        while state != 'ready' and time.monotonic() < deadline:
            time.sleep(2)
            state = exchange('status').get('telegram', state)
        if state == 'searching':
            raise RuntimeError('The board could not discover the Telegram group. Send a message the bot can receive.')
        if state != 'ready':
            raise RuntimeError(f'Telegram did not become ready on the board (state: {state})')


def provision_in_browser(url, browser_path, port, ssid, wifi_password, camera_password):
    # Bridge Chromium's Web Serial boundary to real hardware without interacting
    # with the native chooser. The production flasher and firmware exchange bytes.
    transcript = bytearray()  # Everything the board prints, checked for an access point.

    def read():
        if not console.is_open:
            return []
        data = console.read(4096)
        transcript.extend(data)
        return list(data)

    with serial.Serial(baudrate=115200, timeout=.15) as console, sync_playwright() as playwright:
        console.port = port
        console.dtr = console.rts = False
        browser = playwright.chromium.launch(executable_path=browser_path, args=['--no-sandbox'])
        page = browser.new_page(viewport={'width': 390, 'height': 900})

        def open_port():
            console.open()
            console.reset_input_buffer()

        page.expose_function('testSerialOpen', open_port)
        page.expose_function('testSerialRead', read)
        page.expose_function('testSerialWrite', lambda data: console.write(bytes(data)))
        page.expose_function('testSerialClose', console.close)
        page.add_init_script("""
          const port = {
            getInfo: () => ({}),
            async open() {
              await testSerialOpen();
              let reading = true;
              this.readable = new ReadableStream({
                async pull(controller) {
                  while (reading) {
                    const bytes = await testSerialRead();
                    if (bytes.length && reading) {
                      controller.enqueue(Uint8Array.from(bytes));
                      break;
                    }
                  }
                },
                cancel() { reading = false; },
              });
              this.writable = new WritableStream({ write: bytes => testSerialWrite([...bytes]) });
            },
            close: () => testSerialClose(),
          };
          const api = new EventTarget();
          api.getPorts = async () => [];
          api.requestPort = async () => port;
          Object.defineProperty(navigator, 'serial', { value: api });
        """)
        page.goto(url + 'tools/flasher')
        page.get_by_role('tab', name='USB Port', exact=True).click()
        page.get_by_role('button', name='Select USB port').click()
        page.get_by_role('tab', name='Flash', exact=True).click()
        page.get_by_role('button', name='Provision', exact=True).click()
        popup = page.get_by_role('dialog', name='Provision WebRTC')
        setup = page.frame_locator('.flasher-provisioning iframe')
        status = setup.locator('#status')

        def open_setup():
            if not popup.is_visible():
                page.get_by_role('button', name='Provision', exact=True).click()
            expect(status).to_have_text(re.compile(r'Choose your network|No networks found'), timeout=90000)

        def connect(network, password, camera=None):
            # The firmware's own setup page; values are set without logging them.
            setup.locator('#ssid').select_option('manual')
            setup.locator('#manual-ssid').evaluate('(input, value) => { input.value = value; }', network)
            setup.locator('#password').evaluate('(input, value) => { input.value = value; }', password)
            change_password = setup.get_by_role('checkbox', name='Change camera password')
            if camera is not None and change_password.is_visible():
                change_password.check()
            assert setup.locator('#camera-access').is_visible() == (camera is not None)
            if camera is not None:
                setup.locator('#camera-password').evaluate('(input, value) => { input.value = value; }', camera)
            setup.get_by_role('button', name='Save and connect').click()

        def close_setup():
            popup.get_by_role('button', name='Close').click()
            expect(popup).to_be_hidden()

        def wait_for_join():
            try:
                expect_wifi_join(setup, timeout=60000)
            except AssertionError:
                redact = credential_redactor((ssid, wifi_password, camera_password))
                print('USB Wi-Fi diagnostics:', flush=True)
                for line in transcript.decode(errors='replace').splitlines():
                    if 'provisioning:' in line or 'wifi:state:' in line:
                        print(redact(line), flush=True)
                raise

        open_setup()
        # A failed first join leaves the board waiting for USB, not broadcasting setup Wi-Fi.
        connect('missing-' + secrets.token_hex(8), '', camera_password)
        expect(status).to_contain_text('Could not connect', timeout=60000)
        connect(ssid, wifi_password, camera_password)
        wait_for_join()
        link = setup.locator('#local-viewer-link')
        expect(link).to_have_attribute('href', re.compile(r'^https://[\d.]+/$'))
        advertised = link.get_attribute('href')
        assert page.evaluate('document.documentElement.scrollWidth <= innerWidth')
        close_setup()
        open_setup()  # The saved camera password is kept; the page no longer asks for it.
        connect(ssid, wifi_password)
        wait_for_join()
        close_setup()
        open_setup()
        expect(setup.get_by_role('checkbox', name='Change camera password')).to_be_visible()
        connect(ssid, wifi_password, camera_password)
        wait_for_join()
        # The link shown after the last successful setup is the one a user opens.
        expect(link).to_have_attribute('href', re.compile(r'^https://[\d.]+/$'))
        advertised = link.get_attribute('href')
        # The camera ID arrives over the framed USB protocol, unlike the boot
        # log, which some USB serial adapters (the ESP32-CAM's FT232R) garble.
        remote = setup.locator('#remote-viewer-link')
        expect(remote).to_have_attribute('href', re.compile(r'[0-9A-F]{12}$'))
        camera_id = remote.get_attribute('href')[-12:]
        close_setup()
        open_setup()
        connect('missing-' + secrets.token_hex(8), '')
        expect(status).to_contain_text('reconnected to its saved network', timeout=60000)
        close_setup()
        browser.close()
    output = transcript.decode(errors='replace')
    assert 'Wi-Fi connection unavailable; waiting for USB provisioning' in output, 'The failed join was not reported'
    assert_no_access_point(output)
    return advertised, camera_id


def discover(port, lines, camera_id):
    """Reset the board and wait until it serves the viewer and reaches signaling.

    Returns the local viewer URL and the open console.
    """
    console = serial.Serial(port, 115200, timeout=.2)
    console.dtr = False
    # Some USB serial adapters (the ESP32-CAM's FT232R) garble boot lines after
    # the reset; reset and read the boot log once more before failing.
    for attempt in range(2):
        console.rts = True
        time.sleep(.1)
        console.rts = False
        try:
            buffer = wait_for(console, 'Local camera ready:', 'Private signaling connected',
                              timeout=60, on_line=lines.append)
        except Exception:
            console.close()
            raise
        local = re.search(r'Local camera ready: (https://[\d.]+/)', buffer)
        if local:
            break
        lines.append('Local viewer line unreadable; resetting to read the boot log again')
    if not local:
        console.close()
        raise RuntimeError('Local viewer URL missing from startup diagnostics')
    # Garbled text can still look like an ID, so a mismatch is only reported.
    logged = re.search(r'Remote camera ID: ([A-F0-9]{12})\b', buffer)
    if logged and logged[1] != camera_id:
        lines.append(f'Boot log camera ID {logged[1]} differs from the provisioned {camera_id}')
    return local[1], console


def test_provision_and_stream(board, board_credentials, board_bot_token, tmp_path):
    device, port = board['device'], board['port']
    wifi_ssid, wifi_password, camera_password = board_credentials

    print('Flashing board…', flush=True)
    run([sys.executable, 'tools/flash.py', 'project=webrtc', f'device={device}', f'port={port}'], stage='Firmware flash')

    print('Resetting any previous provisioning…', flush=True)
    # wifi-reset also erases saved camera and motion settings, so every run
    # starts from defaults.
    reset_to_setup(port)
    local_url = None
    http_server = None
    console = None
    diagnostics = deque(maxlen=50)
    stop = Event()
    reader = None
    settings_check_started = False
    try:
        site_output = tmp_path / 'site-dist'
        print('Building the website against the public signaling server…', flush=True)
        run(['npm', 'run', 'build', '--', '--outDir', str(site_output)],
            cwd=ROOT / 'site', stage='Website build')
        http_server = ThreadingHTTPServer(('127.0.0.1', 0), partial(QuietHandler, directory=str(site_output)))
        Thread(target=http_server.serve_forever, daemon=True).start()
        site_url = f'http://127.0.0.1:{http_server.server_port}/'
        print('Testing browser USB provisioning, Wi-Fi recovery and camera password setup…', flush=True)
        local_url, camera_id = provision_in_browser(site_url, board['browser'], port, wifi_ssid, wifi_password, camera_password)
        print(f'Provisioning advertised the local viewer link {local_url}', flush=True)
        print('Waiting for the camera to reach the public signaling server…', flush=True)
        logged_url, console = discover(port, diagnostics, camera_id)
        assert logged_url == local_url, f'The board serves {logged_url}, not the advertised link {local_url}'
        print('Provisioned camera ID:', camera_id, flush=True)

        def drain():
            while not stop.is_set():
                try:
                    chunk = console.read(4096).decode(errors='replace')
                except (OSError, serial.SerialException):
                    return
                for line in chunk.splitlines():
                    diagnostics.append(line)
                    if 'Received settings Save (' in line or 'camera_transport:' in line:
                        print('Transport diagnostic:', line, flush=True)
        reader = Thread(target=drain, daemon=True)
        reader.start()

        print('Driving a real browser through the public signaling tunnel…', flush=True)
        run([sys.executable, str(ROOT / 'tests/webrtc/manual/check-e2e.py'), '--browser', board['browser'],
             '--url', f'http://127.0.0.1:{http_server.server_port}/projects/webrtc',
             '--mac', camera_id, '--password-stdin'],
            stage='Remote WebRTC checks', input=camera_password + '\n', text=True)
        # Release USB before the persistence test resets the board and reads
        # fresh settings through a new viewer connection after each restart.
        stop.set()
        reader.join(timeout=2)
        assert not reader.is_alive(), 'USB diagnostic reader did not stop'
        console.close()
        print('Testing HTTPS assets and camera reconnects across restarts…', flush=True)
        run([sys.executable, 'tests/webrtc/manual/check_https_reconnect.py', '--port', port, '--url', local_url,
             '--browser', board['browser'], '--cycles', '3', '--password-stdin'],
            stage='Local HTTPS, camera password and reconnect checks', input=camera_password + '\n', text=True)
        print('Testing settings saves, Reset to Default and reboots in every settings panel…', flush=True)
        settings_check_started = True
        run([sys.executable, 'tests/webrtc/manual/check_camera_settings.py', '--url', local_url,
             '--port', port, '--browser', board['browser'], '--password-stdin'],
            stage='Settings persistence and defaults', input=camera_password + '\n', text=True)
        settings_check_started = False
        if board_bot_token:
            print('Saving Telegram provisioning on the board…', flush=True)
            provision_telegram(port, board_bot_token)
            print('Telegram is ready and will remain enabled on the board.', flush=True)
        print('PASS: fresh flash, USB-only provisioning, password-protected local and remote streaming, '
              'settings saved across reboots, Reset to Default live only, defaults saved', flush=True)
    except Exception:
        print('USB diagnostics:', flush=True)
        redact = credential_redactor((*board_credentials, board_bot_token))
        for line in diagnostics:
            print(' ', redact(line), flush=True)
        if settings_check_started:
            # A failed run must not leave its test settings saved on the board.
            stop.set()
            if reader:
                reader.join(timeout=2)
            if console:
                console.close()
            print('Restoring default camera and motion settings after the failure…', flush=True)
            try:
                subprocess.run([sys.executable, 'tests/webrtc/manual/check_camera_settings.py', '--url', local_url,
                                '--browser', board['browser'], '--reset-defaults', '--password-stdin'],
                               cwd=ROOT, input=camera_password + '\n', text=True, timeout=120, check=True)
            except (subprocess.SubprocessError, OSError) as error:
                print(f'WARNING: could not restore default camera and motion settings: {error}', flush=True)
        raise
    finally:
        stop.set()
        if reader:
            reader.join(timeout=1)
        if console:
            console.close()
        if http_server:
            http_server.shutdown()
            http_server.server_close()
