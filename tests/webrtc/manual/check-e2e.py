"""Exercise a real camera through the website's remote viewer and public signaling.

With E2E_BROWSER_WS set the browser runs on a test VM with its own
public IP (see browser_launch.py); --remote-user then also requires
the video path to use public addresses, as for a viewer on another network.
"""
import argparse
from contextlib import suppress
import getpass
import ipaddress
import re
import sys
import time
from playwright.sync_api import Error, sync_playwright, expect
from browser_launch import open_browser
from camera_panel import check_settings_panel  # noqa: E402
# The viewer must report more than four FPS at the camera's default
# resolution: 640x480 for the OV sensors' hardware JPEG, 320x240 for the GC0308,
# whose software JPEGs at 640x480 (43-59 KB) cap the S3 near 4 FPS. The
# ESP32-CAM sends about 180 KiB/s, so its FPS follows the JPEG size, which
# varies with the scene and light (about 4.5 FPS at 42 KiB frames).
DEFAULT_FPS_THRESHOLD = 4.0
DEFAULT_SIZES = {'ov2640': (640, 480), 'ov3660': (640, 480), 'gc0308': (320, 240)}
# The first seconds of a stream read low (auto exposure settling, motion
# analysis starting). Sample the GUI once per second after settling, and
# require a new firmware report and delivered frame for each sample.
# Motion analysis and SD recording compete with streaming for CPU and Wi-Fi
# (on the ESP32-CAM they cost about 1 FPS), so the stream is measured with
# both switched off live (not saved) and switched back afterwards.
PREVIEW_SETTLE_MS = 10000
FPS_READINGS = 5
FPS_READING_INTERVAL_MS = 1000
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--browser', help='Chromium executable when no remote browser server is set')
parser.add_argument('--url', required=True)
parser.add_argument('--mac', help='Camera Wi-Fi MAC; connect without USB dropdown discovery')
parser.add_argument('--camera', help='Camera label from the launcher')
parser.add_argument('--password-stdin', action='store_true', help='Read password from stdin instead of an interactive prompt')
parser.add_argument('--reject', action='store_true', help='Expect authentication rejection and no frames/settings')
parser.add_argument('--unauthenticated', action='store_true', help='Attempt camera commands without authenticating')
parser.add_argument('--replay', action='store_true', help='Replay a previous session proof when reconnecting')
parser.add_argument('--remote-user', action='store_true', help='Require a public (non-LAN) path between browser and camera')
args = parser.parse_args()
password = sys.stdin.readline().rstrip('\r\n') if args.password_stdin else getpass.getpass('Camera password: ')
with sync_playwright() as p:
    browser = open_browser(p, args.browser)
    page = browser.new_page()
    requests = []
    page.on('request', lambda request: requests.append(request.url))
    page.on('pageerror', lambda error: print('PAGE ERROR', error))
    page.add_init_script("""const NativePeer=window.RTCPeerConnection;
window.__exposed=0;window.__sessions=0;window.__commands=[];window.__fpsReports=0;window.__frameStats={messages:0,bytes:0,frameStarts:0,frameEnds:0};
window.RTCPeerConnection=class extends NativePeer{
  constructor(config){super(config);window.__testPeer=this;window.__sessions++;}
  createDataChannel(...args){const channel=super.createDataChannel(...args),send=channel.send.bind(channel);
    channel.addEventListener('message',event=>{if(typeof event.data!=='string'){
      window.__exposed++;window.__frameStats.messages++;window.__frameStats.bytes+=event.data.byteLength||event.data.size||0;
      if(event.data instanceof ArrayBuffer&&event.data.byteLength>=16){const v=new DataView(event.data),offset=v.getUint32(12,true),total=v.getUint32(8,true);if(!offset)window.__frameStats.frameStarts++;if(offset+event.data.byteLength-16===total)window.__frameStats.frameEnds++;window.__frameStats.last={offset,total};}
    }else{const message=JSON.parse(event.data);
      if(message.type==='settings')window.__exposed++;
      if(message.type==='motion_status'){window.__motionStatus=message;window.__fpsReports++;}
      if(message.type==='motion')window.__motion=message;
    }});
    channel.send=data=>{const msg=JSON.parse(data);if(['apply','set','reset_defaults'].includes(msg.op)){
      window.__commands.push({op:msg.op,bytes:new TextEncoder().encode(data).length});window.__commands=window.__commands.slice(-10);
    }if(msg.op==='authenticate'){
      if(window.__unauthenticated){send(JSON.stringify({op:'set',name:'contrast',value:2}));send(JSON.stringify({op:'get'}));return;}
      if(window.__replay && window.__sessions>1){msg.proof=window.__savedProof;data=JSON.stringify(msg);}
      else window.__savedProof=msg.proof;
    }send(data);};return channel;}
};""")
    page.add_init_script('window.__unauthenticated=' + str(args.unauthenticated).lower() + ';window.__replay=' + str(args.replay).lower())
    page.goto(args.url)
    if args.mac:
        page.get_by_label('Camera MAC address', exact=True).fill(args.mac)
    else:
        page.get_by_role('button', name='Load cameras', exact=True).click()
        expect(page.get_by_role('combobox', name='Camera').locator('option')).not_to_have_count(1, timeout=15000)
        if args.camera: page.get_by_role('combobox', name='Camera').select_option(label=args.camera)
    try:
        page.get_by_label('Camera password', exact=True).fill(password)
        page.get_by_role('button', name='Connect camera', exact=True).click()
        # The camera checks the proof; the page drops the typed password at once.
        assert page.get_by_label('Camera password', exact=True).input_value() == '', 'The password stayed in the form'
        assert password not in page.content(), 'The password appears in the page HTML'
        if args.reject or args.unauthenticated:
            expect(page.get_by_test_id('remote-status')).to_contain_text('authentication required' if args.unauthenticated else 'Camera not found', timeout=60000)
            assert not page.get_by_test_id('remote-image').evaluate('(img)=>img.naturalWidth > 0')
            assert page.locator('.remote-settings').count() == 0
            if args.reject: assert page.evaluate('window.__sessions') == 0, 'Wrong password reached camera negotiation'
            assert page.evaluate('window.__exposed') == 0, 'Camera sent protected data before authentication'
            print('PASS: unauthenticated commands rejected; no camera data exposed' if args.unauthenticated else 'PASS: wrong password found no camera room; no negotiation or camera data exposed')
            sys.exit(0)
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            if page.get_by_test_id('remote-image').evaluate('(img)=>img.naturalWidth > 0'): break
            if page.locator('.remote-camera').get_attribute('data-state') == 'idle':
                raise RuntimeError(page.get_by_test_id('remote-status').inner_text())
            page.wait_for_timeout(200)
        else: raise TimeoutError('No camera image within 60 seconds')
        # host/srflx/prflx = direct peer-to-peer path; relay = through a TURN server.
        path = page.evaluate("""async()=>{const stats=await window.__testPeer.getStats();let pair;
          stats.forEach(r=>{if(r.type==='transport'&&r.selectedCandidatePairId)pair=stats.get(r.selectedCandidatePairId);});
          if(!pair)stats.forEach(r=>{if(r.type==='candidate-pair'&&r.nominated&&r.state==='succeeded')pair=r;});
          if(!pair)return null;const local=stats.get(pair.localCandidateId),remote=stats.get(pair.remoteCandidateId);
          return {local:local.candidateType,remote:remote.candidateType,protocol:local.protocol,address:remote.address||''};}""")
        camera_scope = 'unknown'
        if path:
            try:
                camera_scope = 'public' if ipaddress.ip_address(path['address']).is_global else 'local'
            except ValueError:
                pass  # Chromium can hide the candidate address.
        print('ICE path:', f"browser {path['local']}/{path['protocol']} <-> camera {path['remote']} ({camera_scope})" if path else 'unknown')
        if args.remote_user:
            assert camera_scope == 'public', 'Could not verify a public camera ICE address'
        assert not any('localhost:8787' in url or '/cameras' in url or '/session/' in url for url in requests), 'Unexpected signaling bridge request'
        panel = page.locator('.remote-settings')
        expect(panel.get_by_role('combobox', name='contrast', exact=True)).to_be_visible(timeout=10000)
        original_settings = panel.evaluate('(panel)=>panel.value')
        controls = {control['name']: control for control in original_settings['controls']}
        size = next(size for size in original_settings['resolutions']
                    if size['value'] == original_settings['resolution'])
        width, height = DEFAULT_SIZES[original_settings['sensor']]
        assert (size['width'], size['height']) == (width, height), f'Start the streaming check at the default {width}x{height} resolution'
        assert page.evaluate('window.__commands.length === 0'), 'Camera settings changed before the baseline'
        page.wait_for_function("""([width, height]) => {
            const img = document.querySelector('[data-testid=remote-image]');
            return img.naturalWidth === width && img.naturalHeight === height;
        }""", arg=[width, height], timeout=60000)
        page.wait_for_function('window.__motion?.values', timeout=15000)
        motion_saved = page.evaluate('({enabled: window.__motion.values.enabled, record: window.__motion.values.record})')

        def motion_live(settings):
            # The page's own command path, as the Motion tab uses it.
            page.evaluate("""settings => { window.__motion = null;
                document.querySelector('.remote-settings').dispatchEvent(new CustomEvent('camera-command',
                    { detail: { op: 'motion_set', settings }, bubbles: true, composed: true })); }""", settings)
            page.wait_for_function("""settings => window.__motion?.live &&
                Object.entries(settings).every(([name, value]) => window.__motion.values[name] === value)""",
                arg=settings, timeout=15000)

        motion_live({'enabled': False, 'record': False})
        print(f'Motion detection and SD recording off live for the FPS check (were {motion_saved})')
        try:
            page.wait_for_timeout(PREVIEW_SETTLE_MS)
            readings = []
            for _ in range(FPS_READINGS):
                reports, frames = page.evaluate('[window.__fpsReports, window.__frameStats.frameEnds]')
                page.wait_for_timeout(FPS_READING_INTERVAL_MS)
                page.wait_for_function(
                    "([reports, frames]) => window.__fpsReports > reports && window.__frameStats.frameEnds > frames",
                    arg=[reports, frames], timeout=6000)
                badge = page.get_by_test_id('remote-fps').inner_text().strip()
                reading = re.fullmatch(r'([0-9]+(?:\.[0-9]+)?) FPS', badge)
                assert reading, f'Unexpected viewer FPS badge: {badge!r}'
                readings.append(float(reading[1]))
        finally:
            motion_live(motion_saved)
        print(f'Motion detection and SD recording restored: {motion_saved}')
        default_fps = sum(readings) / len(readings)
        assert page.evaluate('window.__commands.length === 0'), 'Camera settings changed during the baseline'
        print(f'GUI reported {width}x{height}: average {default_fps:.1f} FPS of {readings}; requirement: > {DEFAULT_FPS_THRESHOLD:.1f} FPS')
        jpeg_quality = controls.get('jpeg_quality', {}).get('value')
        print('Default settings:', page.evaluate("""quality => {
            const settings = document.querySelector('.remote-settings')?.value;
            return { sensor: settings?.sensor ?? null, timing: settings?.timing_profile ?? null,
                jpeg_quality: quality };
        }""", jpeg_quality))
        if default_fps <= DEFAULT_FPS_THRESHOLD:
            raise AssertionError(f'Viewer reported an average of {default_fps:.1f} FPS at {width}x{height}; must exceed {DEFAULT_FPS_THRESHOLD:.1f} FPS')
        print(f'PASS: viewer-reported FPS at the default {width}x{height}')

        counts = check_settings_panel(panel, original_settings)
        print(f"PASS: {original_settings['sensor']} panel: {counts['switch']} On/Off switches, {counts['list']} lists, {counts['range']} number fields")
        page.set_viewport_size({'width': 320, 'height': 844})
        assert page.evaluate('document.documentElement.scrollWidth<=innerWidth'), 'Connected settings overflow phone viewport'

        frame_count = page.evaluate('window.__frameStats.frameEnds')
        page.wait_for_function('window.__frameStats.frameEnds >= ' + str(frame_count + 3), timeout=20000)
        expect(page.locator('.monitor-top')).to_contain_text('Direct · DTLS', timeout=15000)
        relay = page.evaluate("Array.from(__testPeer.getConfiguration().iceServers).some(s=>(Array.isArray(s.urls)?s.urls:[s.urls]).some(u=>/^turns?:/.test(u)))")
        assert relay is False, 'TURN server present in browser ICE configuration'
        stats = page.evaluate("async()=>Array.from((await __testPeer.getStats()).values()).filter(s=>s.type==='local-candidate' || s.type==='remote-candidate').map(s=>s.candidateType)")
        assert 'relay' not in stats, stats
        assert not any('192.168.' in url or '/api/session' in url for url in requests), requests
        print('PASS: direct public WebSocket signaling, live JPEG, supported camera controls, no board HTTP requests; STUN only, no relay candidates')
        page.get_by_role('button', name='Disconnect', exact=True).click()
        expect(page.get_by_test_id('remote-status')).to_have_text('Disconnected')
        expect(page.get_by_test_id('remote-fps')).to_have_text('0.0 FPS')
        page.wait_for_timeout(2000)  # Allow the hosted service to release membership.
        before_replay = page.evaluate('window.__exposed')
        page.get_by_role('button', name='Connect camera', exact=True).click()
        if args.replay:
            expect(page.get_by_test_id('remote-status')).to_contain_text('authentication failed', timeout=60000)
            assert not page.get_by_test_id('remote-image').evaluate('(img)=>img.naturalWidth > 0')
            assert page.evaluate('window.__exposed') == before_replay, 'Camera sent data to replaying peer'
            print('PASS: proof from a previous WebRTC connection rejected')
        else:
            # Allows for the site's retries while the camera still holds the
            # previous session (its disconnect can be lost on Wi-Fi).
            page.wait_for_function("document.querySelector('[data-testid=remote-image]').naturalWidth > 0", timeout=60000)
            # Judge the stream by whole frames arriving, then the FPS figure.
            frame_count = page.evaluate('window.__frameStats.frameEnds')
            page.wait_for_function('window.__frameStats.frameEnds >= ' + str(frame_count + 3), timeout=20000)
            page.wait_for_function("parseFloat(document.querySelector('[data-testid=remote-fps]').textContent) > 0", timeout=20000)
            assert password not in page.content(), 'The password appears in the page HTML'
            print('PASS: reconnect with the derived key; the password is not kept in the page')
            page.get_by_role('button', name='Disconnect', exact=True).click()
    except Exception as error:
        with suppress(Error):
            print('STATUS:', page.get_by_test_id('remote-status').inner_text(timeout=3000))
            print('ICE:', page.evaluate("window.__testPeer && ({state:__testPeer.iceConnectionState,relay:__testPeer.localDescription?.sdp.includes('typ relay'),signaling:__testPeer.signalingState})"))
            print('STREAM:', page.evaluate('({frames:window.__frameStats,fpsReports:window.__fpsReports,settings:document.querySelectorAll(".remote-settings").length})'))
            print('COMMANDS:', page.evaluate('window.__commands'))
        # Playwright includes input values in assertion snapshots, even for
        # password fields. Never emit the raw exception or its traceback.
        print('FAIL:', str(error).replace(password, '<redacted>') if password else str(error))
        sys.exit(1)
    finally:
        # Keep the page alive until the camera receives the viewer's
        # disconnect or the viewer's bounded close finishes.
        with suppress(Error):
            disconnect = page.get_by_role('button', name='Disconnect', exact=True)
            if disconnect.is_visible():
                disconnect.click(timeout=3000)
            page.wait_for_function("!window.__testPeer || window.__testPeer.connectionState === 'closed'", timeout=3000)
        browser.close()
