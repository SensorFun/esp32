#!/usr/bin/env python3
"""Confirm the test browser reaches the internet from a different public IP.

The browser is the remote browser server from tests/webrtc/web_test.sh (see
browser_launch.py). Chromium itself loads Cloudflare's trace page, so the check
covers exactly what the website sees. HOST_PUBLIC_IP is this computer's own
public IP; E2E_BROWSER_PUBLIC_IP, when set, is the test VM's IP the browser
must use. Both are set by the launcher.
"""
import ipaddress
import os

from playwright.sync_api import sync_playwright
from browser_launch import open_browser


def browser_trace(browser):
    page = browser.new_page()
    try:
        response = page.goto('https://1.1.1.1/cdn-cgi/trace', timeout=20000)
        if not response or not response.ok or page.url != 'https://1.1.1.1/cdn-cgi/trace':
            raise RuntimeError('The browser could not load the IPv4 egress check')
        return dict(line.split('=', 1) for line in page.inner_text('body').splitlines() if '=' in line)
    finally:
        page.close()


def check(browser, host_ip, expected_ip=None):
    trace = browser_trace(browser)
    try:
        browser_ip = ipaddress.IPv4Address(trace.get('ip', ''))
        runner_ip = ipaddress.IPv4Address(host_ip)
    except ValueError:
        raise RuntimeError('Could not verify the browser and runner public IPv4 addresses') from None
    if not browser_ip.is_global or not runner_ip.is_global:
        raise RuntimeError('The egress check did not return public IPv4 addresses')
    if browser_ip == runner_ip:
        raise RuntimeError('Browser and hardware runner share a public IPv4 address')
    if expected_ip and str(browser_ip) != expected_ip:
        raise RuntimeError('The browser is not using the test VM\'s public IPv4 address')
    return trace


if __name__ == '__main__':
    with sync_playwright() as playwright:
        browser = open_browser(playwright)
        try:
            check(browser, os.environ['HOST_PUBLIC_IP'], os.environ.get('E2E_BROWSER_PUBLIC_IP'))
        finally:
            browser.close()
    print('PASS: browser has a different public IPv4 address from the hardware runner')
