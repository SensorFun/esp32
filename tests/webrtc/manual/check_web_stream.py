#!/usr/bin/env python3
"""Stream one camera for a few seconds through the live website, then disconnect.

Run by tests/webrtc/web_test.sh with the browser on the test VM (E2E_BROWSER_WS),
so the website, signaling server and camera see a remote viewer's public IP.
The camera password is read from stdin; neither it nor the camera ID is printed.
"""
import argparse
import re
import sys

from playwright.sync_api import expect, sync_playwright
from browser_launch import open_browser

FRAME_HOOK = """const NativePeer=window.RTCPeerConnection;window.__frames=0;
window.RTCPeerConnection=class extends NativePeer{
  constructor(config){super(config);window.__testPeer=this;}
  createDataChannel(...args){const channel=super.createDataChannel(...args);
    channel.addEventListener('message',event=>{
      if(event.data instanceof ArrayBuffer&&event.data.byteLength>=16){const v=new DataView(event.data);
        if(v.getUint32(12,true)+event.data.byteLength-16===v.getUint32(8,true))window.__frames++;}});
    return channel;}};"""

ICE_PATH = """async()=>{const stats=await window.__testPeer.getStats();let pair;
  stats.forEach(r=>{if(r.type==='transport'&&r.selectedCandidatePairId)pair=stats.get(r.selectedCandidatePairId);});
  if(!pair)return null;const local=stats.get(pair.localCandidateId),remote=stats.get(pair.remoteCandidateId);
  return {local:local.candidateType,remote:remote.candidateType,protocol:local.protocol,address:remote.address||''};}"""

PRIVATE = re.compile(r'^(10\.|192\.168\.|172\.(1[6-9]|2\d|3[01])\.|169\.254\.|f[cd]|fe80)', re.I)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--url', required=True, help='Live remote viewer page')
parser.add_argument('--mac', required=True, help='Camera ID (Wi-Fi MAC)')
parser.add_argument('--seconds', type=float, default=5)
args = parser.parse_args()
password = sys.stdin.readline().rstrip('\r\n')

with sync_playwright() as playwright:
    browser = open_browser(playwright)
    page = browser.new_page(viewport={'width': 390, 'height': 900})
    page.add_init_script(FRAME_HOOK)
    try:
        page.goto(args.url)
        page.get_by_label('Camera MAC address', exact=True).fill(args.mac)
        page.get_by_label('Camera password', exact=True).fill(password)
        page.get_by_role('button', name='Connect camera', exact=True).click()
        image = page.get_by_test_id('remote-image')
        for _ in range(300):
            if image.evaluate('(img)=>img.naturalWidth > 0'):
                break
            if page.locator('.remote-camera').get_attribute('data-state') == 'idle':
                raise RuntimeError(page.get_by_test_id('remote-status').inner_text())
            page.wait_for_timeout(200)
        else:
            raise TimeoutError('No camera image within 60 seconds')
        path = page.evaluate(ICE_PATH)
        if not path:
            raise RuntimeError('No selected ICE candidate pair')
        if path['local'] == 'relay' or path['remote'] == 'relay':
            raise RuntimeError('The stream uses a relay, not a direct path')
        if PRIVATE.match(path['address']):
            raise RuntimeError('The browser reached the camera over a private address, not as a remote viewer')
        start = page.evaluate('window.__frames')
        page.wait_for_timeout(args.seconds * 1000)
        frames = page.evaluate('window.__frames') - start
        fps = page.get_by_test_id('remote-fps').inner_text()
        size = image.evaluate('(img)=>img.naturalWidth + "×" + img.naturalHeight')
        if frames < 3:
            raise RuntimeError(f'Only {frames} frames in {args.seconds:g} s')
        page.get_by_role('button', name='Disconnect', exact=True).click()
        expect(page.get_by_test_id('remote-status')).to_have_text('Disconnected')
        print(f"PASS: streamed {frames} frames ({size}, {fps}) in {args.seconds:g} s over "
              f"browser {path['local']}/{path['protocol']} <-> camera {path['remote']}, then disconnected")
    except Exception as error:
        try:
            print('STATUS:', page.get_by_test_id('remote-status').inner_text())
        except Exception:
            pass
        # Playwright errors can include input values: never print the password or camera ID.
        message = str(error)
        pairs = [args.mac[i:i + 2] for i in range(0, len(args.mac), 2)]
        for secret in (password, args.mac, ':'.join(pairs), '-'.join(pairs)):
            if secret:
                message = re.sub(re.escape(secret), '<redacted>', message, flags=re.I)
        print('FAIL:', message)
        sys.exit(1)
    finally:
        browser.close()
