"""A test browser on a remote VM, so the live website sees another public IP.

The board tests run on this computer, because they need the USB ports, but
Chromium runs on a VM with its own public IP. The launcher starts a Playwright
browser server on the VM over SSH and forwards it to a loopback port here;
nothing is opened on the VM besides SSH. The website, the signaling server and
the cameras' WebRTC traffic all see the VM's IP, as for a remote viewer.

The VM is set in the ignored tests/.secrets/e2e.yaml:

    viewer_vm:
      host: "VM external IP or DNS name"
      user: "SSH user name"

and reached with the dedicated key ~/.ssh/esp32_e2e_vm. Prepare a new VM once
with `tests/webrtc/web_test.sh --setup-vm` (runs remote_vm_setup.sh there).
"""
from pathlib import Path
import random
import re
import socket
import subprocess
import time
import urllib.request
from threading import Thread

ROOT = Path(__file__).resolve().parents[2]
SITE = 'https://esp32.sensorfun.net/'
TRACE_URL = 'https://1.1.1.1/cdn-cgi/trace'
SSH_KEY = Path.home() / '.ssh/esp32_e2e_vm'
REMOTE_PLAYWRIGHT = '~/esp32-e2e-browser/bin/playwright'


def parse_trace(text):
    return dict(line.split('=', 1) for line in text.splitlines() if '=' in line)


def host_public_ip():
    direct = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    with direct.open(TRACE_URL, timeout=15) as response:
        ip = parse_trace(response.read().decode()).get('ip')
    if not ip:
        raise RuntimeError("Could not read this computer's public IP")
    return ip


def vm_settings(values):
    vm = values.get('viewer_vm')
    if not isinstance(vm, dict):
        raise RuntimeError('Add viewer_vm with host and user to tests/.secrets/e2e.yaml')
    host, user = vm.get('host'), vm.get('user')
    if not isinstance(host, str) or not re.fullmatch(r'[A-Za-z0-9.:-]{1,253}', host):
        raise RuntimeError('viewer_vm.host must be the VM IP address or DNS name')
    if not isinstance(user, str) or not re.fullmatch(r'[a-z_][a-z0-9_.-]{0,31}', user):
        raise RuntimeError('viewer_vm.user must be a Linux user name')
    if not SSH_KEY.is_file():
        raise RuntimeError(f'Missing the test VM SSH key {SSH_KEY}')
    return {'host': host, 'user': user}


def _ssh(vm, *options):
    return ['ssh', '-i', str(SSH_KEY), '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes',
            '-o', 'StrictHostKeyChecking=accept-new', '-o', 'ServerAliveInterval=15',
            '-o', 'ConnectTimeout=15', *options, f"{vm['user']}@{vm['host']}"]


def setup(vm):
    """Install Playwright's Chromium on the VM (idempotent)."""
    script = (ROOT / 'tests/webrtc/remote_vm_setup.sh').read_bytes()
    subprocess.run(_ssh(vm) + ['bash', '-s'], input=script, check=True)


def vm_public_ip(vm):
    result = subprocess.run(_ssh(vm) + ['curl', '-fsS', '--max-time', '15', TRACE_URL],
                            check=True, capture_output=True, text=True)
    ip = parse_trace(result.stdout).get('ip')
    if not ip:
        raise RuntimeError("Could not read the test VM's public IP")
    return ip


def start(vm):
    """Start the browser server on the VM; return (endpoint, ssh process)."""
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', 0))
        local_port = probe.getsockname()[1]
    # A port per run, so a concurrent run or a server left behind cannot collide.
    remote_port = random.randint(20000, 59999)
    command = _ssh(vm, '-o', 'ExitOnForwardFailure=yes',
                   '-L', f'127.0.0.1:{local_port}:127.0.0.1:{remote_port}')
    # sshd does not signal the remote command when the connection drops, so the
    # VM side watches its stdin instead. When this ssh process ends, stdin closes
    # and the server's session (Python wrapper, Node driver, Chromium) is stopped:
    # politely, then forcibly, since Node can hang while closing Chromium. The
    # session is found from the Node process; "cli[.]js" keeps the pattern from
    # matching this shell's own command line.
    command += [f'setsid {REMOTE_PLAYWRIGHT} run-server --host 127.0.0.1 --port {remote_port} & '
                'cat >/dev/null; '
                f'node=$(pgrep -o -f -- "cli[.]js run-server --host 127[.]0[.]0[.]1 --port {remote_port}$"); '
                '[ -n "${node}" ] || exit 0; session=$(ps -o sid= -p "${node}" | tr -d " "); '
                '[ "${session}" != "$(ps -o sid= -p $$ | tr -d " ")" ] || exit 0; '
                'pkill -TERM -s "${session}"; sleep 5; pkill -KILL -s "${session}"; exit 0']
    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, text=True)
    output = []
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        line = process.stdout.readline()
        if not line:
            break
        output.append(line)
        if 'Listening on' in line:
            # Keep reading so the server never blocks on a full pipe.
            Thread(target=lambda: [None for _ in process.stdout], daemon=True).start()
            return f'ws://127.0.0.1:{local_port}/', process
    stop(process)
    raise RuntimeError('The browser server on the test VM did not start:\n' + ''.join(output[-15:])
                       + 'Run tests/webrtc/web_test.sh --setup-vm once for a new VM.')


def stop(process):
    process.stdin.close()  # The VM side stops its browser server on end of input.
    try:
        process.wait(timeout=15)
    except subprocess.TimeoutExpired:
        process.terminate()
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
