"""Open the Chromium used by the website checks.

The web test launcher (tests/webrtc/web_test.sh) sets E2E_BROWSER_WS to a
browser server on the test VM, so the checks act as a remote user. Without it,
a local Chromium starts.
"""
import os


def open_browser(playwright, executable=None, args=()):
    endpoint = os.environ.get('E2E_BROWSER_WS')
    if endpoint:
        return playwright.chromium.connect(endpoint, timeout=60000)
    return playwright.chromium.launch(executable_path=executable, args=['--no-sandbox', *args])
