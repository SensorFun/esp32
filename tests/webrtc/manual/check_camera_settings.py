"""Capture settings or verify one save and a return to factory defaults.

Run the persistence check on a freshly provisioned USB camera.

Settings snapshots contain no Wi-Fi credentials, passwords, or camera images.
"""
import argparse
import json

from contextlib import ExitStack
from pathlib import Path

from playwright.sync_api import sync_playwright
from camera_panel import allowed_values
from check_local_webrtc import (
    add_password_argument, camera_password, connect_local, load_local_viewer, reboot_from_diagnostics, wait_js,
)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--url', required=True)
parser.add_argument('--port')
parser.add_argument('--browser', help='Chromium executable; otherwise use Playwright Chromium')
parser.add_argument('--snapshot', type=Path)
parser.add_argument('--capture', action='store_true')
parser.add_argument('--reset-defaults', action='store_true',
                    help='Only select Reset to Default and Save (cleanup after a failed run)')
add_password_argument(parser)
args = parser.parse_args()
if args.capture and args.snapshot is None:
    parser.error('--capture requires --snapshot')
if args.capture and args.reset_defaults:
    parser.error('--capture and --reset-defaults are exclusive')
if not args.capture and not args.reset_defaults and not args.port:
    parser.error('The persistence check requires --port')
if args.snapshot and not args.capture:
    parser.error('--snapshot is only used with --capture')
password = camera_password(args)


def values(data):
    settings = {'resolution': data['resolution']}
    if 'stream_images' in data:
        settings['stream_images'] = data['stream_images']
    if data['timing_profiles']:
        settings['timing_profile'] = data['timing_profile']
    settings.update({c['name']: c['value'] for c in data['controls'] if c['supported']})
    return settings


def different(values, current, name):
    for value in values:
        if value != current:
            return value
    raise AssertionError(f'{name} has no supported alternative to {current!r}')


def changed_settings(metadata):
    current = values(metadata)
    changed = dict(current)
    # Prefer modest resolutions and nearby numeric values to keep the test
    # independent of extreme sensor modes and exposure limits.
    resolutions = sorted(metadata['resolutions'], key=lambda size: size['width'] * size['height'])
    changed['resolution'] = different((size['value'] for size in resolutions), current['resolution'], 'resolution')
    if 'stream_images' in current:
        changed['stream_images'] = 1 - current['stream_images']
    if 'timing_profile' in current:
        changed['timing_profile'] = different(metadata['timing_profiles'], current['timing_profile'], 'timing_profile')
    for control in metadata['controls']:
        if control['supported']:
            name = control['name']
            choices = sorted(allowed_values(control), key=lambda value: (abs(value - current[name]), value))
            changed[name] = different(choices, current[name], name)
    return changed


def assert_settings(actual, expected, stage):
    differences = {
        name: {'expected': expected.get(name), 'reported': actual.get(name)}
        for name in expected.keys() | actual.keys()
        if name not in expected or name not in actual or expected[name] != actual[name]
    }
    assert not differences, f'{stage}: {differences}'


def fill_settings(panel, settings):
    # Set the form's values without emitting input events. Its actual Save
    # button then submits all settings together through the viewer.
    panel.evaluate("""(panel, settings) => {
        for (const [name, value] of Object.entries(settings)) {
            const input = panel.shadowRoot.querySelector(`[name="${name}"]`);
            if (!input || input.disabled) throw Error(`Missing editable setting ${name}`);
            if (input.type === 'checkbox') input.checked = value === 1;
            else input.value = String(value);
            if (input.type !== 'checkbox' && (input.value !== String(value) || !input.checkValidity()))
                throw Error(`Invalid form value for ${name}`);
        }
    }""", settings)


with sync_playwright() as p, ExitStack() as serial_handles:
    browser = p.chromium.launch(executable_path=args.browser, headless=True, args=['--no-sandbox', '--ignore-certificate-errors'])

    def connect():
        page = browser.new_page(ignore_https_errors=True, viewport={'width': 375, 'height': 844})
        load_local_viewer(page, args.url)
        wait_js(page, "document.querySelector('#connect')?.disabled === false", timeout=15000)
        connect_local(page, password)
        page.evaluate("""() => {
            window.snapshot = null;
            channel.addEventListener('message', ({data}) => {
                if (typeof data !== 'string') return;
                const reply = JSON.parse(data);
                if (reply.type === 'settings' || reply.type === 'error') window.snapshot = reply;
            });
            command({op: 'get'});
        }""")
        wait_js(page, "window.snapshot?.type === 'settings'")
        return page

    def close(page):
        page.locator('#disconnect').click()
        wait_js(page, "!document.querySelector('#connect').disabled")
        page.close()

    def click_settings(page, button, acknowledgement):
        page.evaluate('window.snapshot = null')
        page.locator('#settings-panel').get_by_role('button', name=button, exact=True).click()
        wait_js(page, "ack => window.snapshot?.[ack] === true || window.snapshot?.type === 'error'",
                arg=acknowledgement, timeout=20000)
        reply = page.evaluate('window.snapshot')
        assert reply.get(acknowledgement) is True, f'{button} failed: {reply.get("error")}'
        return values(reply)

    page = connect()
    metadata = page.evaluate('window.snapshot')
    defaults = values(metadata)
    if args.reset_defaults:
        click_settings(page, 'Reset to Default', 'reset')
        click_settings(page, 'Save', 'saved')
        close(page)
        print('Camera settings reset to defaults and saved', flush=True)
    elif args.capture:
        args.snapshot.parent.mkdir(parents=True, exist_ok=True)
        args.snapshot.write_text(json.dumps(defaults))
        args.snapshot.chmod(0o600)
        close(page)
        print('Captured existing camera settings without credentials or images.')
    else:
        expected = changed_settings(metadata)
        fill_settings(page.locator('#settings-panel'), expected)
        assert_settings(click_settings(page, 'Save', 'saved'), expected, 'Save acknowledgement')
        url, _, console = reboot_from_diagnostics(page, args.port)
        serial_handles.callback(console.close)
        page.close()
        assert url == args.url, f'After reboot the board serves {url}, not the advertised link {args.url}'
        page = connect()
        assert_settings(values(page.evaluate('window.snapshot')), expected, 'Settings after reboot')
        print(f'PASS: all {len(expected)} camera settings changed and persisted through one reboot', flush=True)

        assert_settings(click_settings(page, 'Reset to Default', 'reset'), defaults, 'Reset acknowledgement')
        assert_settings(click_settings(page, 'Save', 'saved'), defaults, 'Saved defaults')
        close(page)
        print('PASS: Reset to Default restored the initial values and Save confirmed them', flush=True)
    browser.close()
