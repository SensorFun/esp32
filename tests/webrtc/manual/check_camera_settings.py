"""Capture settings, or verify saving, Reset to Default and factory defaults.

The persistence check, on a freshly provisioned USB camera, uses each panel's
own buttons (Camera settings, Motion detection, SD card recording):
1. changes every setting, saves it, and checks it after a reboot;
2. selects Reset to Default, checks the defaults apply live, and checks that
   a reboot without Save brings the saved settings back;
3. selects Reset to Default and Save, and checks the defaults after a reboot.
--reset-defaults only resets and saves all three panels (cleanup).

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
                    help='Only select Reset to Default and Save in every panel (cleanup after a failed run)')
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
    # At least 320 wide, so motion analysis (1/8 scale) still offers several grids.
    resolutions = sorted(metadata['resolutions'], key=lambda size: (size['width'] < 320, size['width'] * size['height']))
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


# Motion settings live in two panels, each in its own tab.
MOTION_PANELS = {'detection': ('#motion-panel', 'Motion detection'), 'recording': ('#recording-panel', 'SD card recording')}


def motion_values(reply, group=None):
    names = [field['name'] for field in reply['fields'] if group is None or field['group'] == group]
    return {name: reply['values'][name] for name in names}


def group_of(values, reply, group):
    names = {field['name'] for field in reply['fields'] if field['group'] == group}
    return {name: value for name, value in values.items() if name in names}


def editable(values, reply):
    """The values a panel's form sends: it leaves out fields the camera disables."""
    disabled = {field['name'] for field in reply['fields'] if field.get('disabled')}
    return {name: value for name, value in values.items() if name not in disabled}


def changed_motion(reply):
    """A different valid value for every motion setting the camera lets us edit."""
    changed, fixed = {}, []
    for field in reply['fields']:
        name, current = field['name'], reply['values'][field['name']]
        if field.get('disabled'):  # Such as Telegram alerts without a bot token.
            changed[name] = current
            print(f'Motion setting disabled by the camera, kept: {name}', flush=True)
        elif field['type'] == 'boolean':
            changed[name] = not current
        elif field['type'] == 'select':
            others = [option['value'] for option in field['options'] if option['value'] != current]
            changed[name] = others[0] if others else current
            if not others:
                fixed.append(name)
        else:
            digits = len(str(field['step']).partition('.')[2])
            up = round(current + field['step'], digits)
            changed[name] = up if up <= field['max'] else round(current - field['step'], digits)
    if fixed:
        print(f'Motion settings with a single choice at this resolution, kept: {", ".join(fixed)}', flush=True)
    return changed


def fill_and_save_motion(panel, settings):
    # Set the panel's controls without input events (which apply live), then
    # select its Save button in the same step, before any camera message can
    # redraw the form. Returns collect(), which is what Save sends.
    return panel.evaluate("""(panel, settings) => {
        const form = panel.shadowRoot.querySelector('form');
        for (const [name, value] of Object.entries(settings)) {
            const control = form.elements[name], field = panel.description.fields.find(item => item.name === name);
            if (!control || !field || control.disabled) throw Error(`Missing editable motion setting ${name}`);
            if (field.type === 'boolean') control.checked = value;
            else if (field.type === 'select') control.value = String(field.options.findIndex(option => option.value === value));
            else control.value = String(value);
            if (field.type !== 'boolean' && (control.value === '' || control.value === '-1' || !control.checkValidity()))
                throw Error(`Invalid form value for ${name}`);
        }
        const sent = panel.collect();
        window.motionAck = null;
        panel.shadowRoot.querySelector('button[type=submit]').click();
        return sent;
    }""", settings)


def assert_settings(actual, expected, stage):
    differences = {
        name: {'expected': expected.get(name), 'reported': actual.get(name)}
        for name in expected.keys() | actual.keys()
        if name not in expected or name not in actual or expected[name] != actual[name]
    }
    assert not differences, f'{stage}: {differences}'


def fill_and_save_settings(panel, settings):
    # Set the form's values without emitting input events, then select its
    # Save button in the same step: the viewer refreshes settings
    # periodically, and a refresh in between would redraw the form.
    panel.evaluate("""(panel, settings) => {
        for (const [name, value] of Object.entries(settings)) {
            const input = panel.shadowRoot.querySelector(`[name="${name}"]`);
            if (!input || input.disabled) throw Error(`Missing editable setting ${name}`);
            if (input.type === 'checkbox') input.checked = value === 1;
            else input.value = String(value);
            if (input.type !== 'checkbox' && (input.value !== String(value) || !input.checkValidity()))
                throw Error(`Invalid form value for ${name}`);
        }
        window.snapshot = null;
        panel.shadowRoot.querySelector('button[type=submit]').click();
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
            window.motion = window.motionAck = null;
            channel.addEventListener('message', ({data}) => {
                if (typeof data !== 'string') return;
                const reply = JSON.parse(data);
                if (reply.type === 'settings' || reply.type === 'error') window.snapshot = reply;
                if (reply.type === 'motion') window.motion = reply;
                // Kept apart: a panel's own motion_get (sent when the
                // analysis size changes) can answer right after a Save
                // and would replace the acknowledgement in window.motion.
                if (reply.type === 'motion' && (reply.saved || reply.live || reply.error)) window.motionAck = reply;
            });
            command({op: 'get'});
        }""")
        wait_js(page, "window.snapshot?.type === 'settings'")
        return page

    def close(page):
        page.locator('#disconnect').click()
        wait_js(page, "!document.querySelector('#connect').disabled")
        page.close()

    consoles = []

    def reboot(page):
        # One reader per port: close the previous reboot's console first.
        while consoles:
            consoles.pop().close()
        url, _, console = reboot_from_diagnostics(page, args.port)
        consoles.append(console)
        serial_handles.callback(console.close)
        page.close()
        assert url == args.url, f'After reboot the board serves {url}, not the advertised link {args.url}'
        return connect()

    def open_tab(page, name):
        page.get_by_role('tab', name=name, exact=True).click()

    def click_settings(page, button, acknowledgement):
        open_tab(page, 'Camera settings')
        page.evaluate('window.snapshot = null')
        page.locator('#settings-panel').get_by_role('button', name=button, exact=True).click()
        return settings_reply(page, button, acknowledgement)


    def settings_reply(page, button, acknowledgement):
        wait_js(page, "ack => window.snapshot?.[ack] === true || window.snapshot?.type === 'error'",
                arg=acknowledgement, timeout=20000)
        reply = page.evaluate('window.snapshot')
        assert reply.get(acknowledgement) is True, f'{button} failed: {reply.get("error")}'
        return values(reply)

    def camera_values(page):
        page.evaluate("window.snapshot = null; command({op: 'get'})")
        wait_js(page, "window.snapshot?.type === 'settings'")
        return values(page.evaluate('window.snapshot'))

    def motion_get(page):
        # Also refreshes both panels' choices, which follow the resolution.
        page.evaluate("window.motion = null; command({op: 'motion_get'})")
        wait_js(page, "window.motion?.type === 'motion' && !window.motion.saved && !window.motion.live")
        return page.evaluate('window.motion')

    def click_motion(page, group, button, acknowledgement):
        selector, tab = MOTION_PANELS[group]
        open_tab(page, tab)
        page.evaluate('window.motionAck = null')
        page.locator(selector).get_by_role('button', name=button, exact=True).click()
        return motion_reply(page, tab, button, acknowledgement)


    def motion_reply(page, tab, button, acknowledgement):
        wait_js(page, "ack => window.motionAck?.[ack] === true || Boolean(window.motionAck?.error)", arg=acknowledgement, timeout=20000)
        reply = page.evaluate('window.motionAck')
        assert reply.get(acknowledgement) is True and not reply.get('error'), f'{tab} {button} failed: {reply.get("error")}'
        return reply

    def reset_all(page, save, camera_defaults=None, motion_defaults=None):
        """Reset to Default in every panel, then Save each when asked.

        Checks the results against the given defaults; cleanup after a failed
        run passes none, since the board may still hold the test's settings.
        Returns the camera and motion defaults the panels applied."""
        camera_reset = click_settings(page, 'Reset to Default', 'reset')
        if camera_defaults is not None:
            assert_settings(camera_reset, camera_defaults, 'Camera reset acknowledgement')
        # The camera is back at its default resolution; refresh the motion choices for it.
        motion_reset = motion_get(page)['defaults']
        if motion_defaults is not None:
            assert_settings(motion_reset, motion_defaults, 'Motion defaults at the default resolution')
        for group, (selector, tab) in MOTION_PANELS.items():
            reply = click_motion(page, group, 'Reset to Default', 'live')
            expected = group_of(motion_reset, reply, group)
            assert_settings(motion_values(reply, group), expected, f'{tab} reset acknowledgement')
            assert_settings(page.locator(selector).evaluate('panel => panel.collect()'), editable(expected, reply),
                            f'{tab} form after reset')
        assert_settings(motion_values(motion_get(page)), motion_reset, 'Motion settings after reset')
        if save:
            assert_settings(click_settings(page, 'Save', 'saved'), camera_reset, 'Saved camera defaults')
            for group, (_, tab) in MOTION_PANELS.items():
                reply = click_motion(page, group, 'Save', 'saved')
                assert_settings(motion_values(reply, group), group_of(motion_reset, reply, group), f'{tab} saved defaults')
        return camera_reset, motion_reset

    page = connect()
    metadata = page.evaluate('window.snapshot')
    defaults = values(metadata)
    if args.reset_defaults:
        reset_all(page, save=True)
        close(page)
        print('Camera and motion settings reset to defaults and saved', flush=True)
    elif args.capture:
        args.snapshot.parent.mkdir(parents=True, exist_ok=True)
        args.snapshot.write_text(json.dumps(defaults))
        args.snapshot.chmod(0o600)
        close(page)
        print('Captured existing camera settings without credentials or images.')
    else:
        # A freshly provisioned board starts with the defaults.
        start = motion_get(page)
        motion_defaults = start['defaults']
        assert_settings(motion_values(start), motion_defaults, 'Motion settings before the test')
        # 1. Change every setting in every panel, save with its Save button, reboot.
        expected = changed_settings(metadata)
        open_tab(page, 'Camera settings')
        fill_and_save_settings(page.locator('#settings-panel'), expected)
        assert_settings(settings_reply(page, 'Save', 'saved'), expected, 'Save acknowledgement')
        described = motion_get(page)
        expected_motion = changed_motion(described)
        for group, (selector, tab) in MOTION_PANELS.items():
            open_tab(page, tab)
            wanted = group_of(expected_motion, described, group)
            sent = editable(wanted, described)
            assert_settings(fill_and_save_motion(page.locator(selector), sent), sent, f'{tab} values sent by Save')
            reply = motion_reply(page, tab, 'Save', 'saved')
            assert_settings(motion_values(reply, group), wanted, f'{tab} save acknowledgement')
        page = reboot(page)
        assert_settings(camera_values(page), expected, 'Camera settings after reboot')
        assert_settings(motion_values(motion_get(page)), expected_motion, 'Motion settings after reboot')
        moved = sum(expected_motion[name] != start['values'][name] for name in expected_motion)
        print(f'PASS: all {len(expected)} camera and {moved} motion settings changed '
              'and persisted through one reboot', flush=True)

        # 2. Reset to Default applies live only: a reboot brings the saved settings back.
        reset_all(page, save=False, camera_defaults=defaults, motion_defaults=motion_defaults)
        page = reboot(page)
        assert_settings(camera_values(page), expected, 'Camera settings after Reset and reboot without Save')
        assert_settings(motion_values(motion_get(page)), expected_motion, 'Motion settings after Reset and reboot without Save')
        print('PASS: Reset to Default applied the defaults live without saving them', flush=True)

        # 3. Reset to Default and Save keeps the defaults through a reboot.
        reset_all(page, save=True, camera_defaults=defaults, motion_defaults=motion_defaults)
        page = reboot(page)
        assert_settings(camera_values(page), defaults, 'Camera defaults after reboot')
        assert_settings(motion_values(motion_get(page)), motion_defaults, 'Motion defaults after reboot')
        close(page)
        print('PASS: Reset to Default and Save kept the defaults through a reboot', flush=True)
    browser.close()
