"""Join the cameras' Wi-Fi for the local board tests, without moving other traffic.

The local viewer checks open https://<camera LAN IP>/, so this computer must be
on the same Wi-Fi as the boards (wifi_ssid in tests/.secrets/e2e.yaml). The
launcher adds a temporary NetworkManager connection that:

- never becomes the default route (ipv4.never-default) and ignores the Wi-Fi's
  DNS, so other services on this computer keep using the wired connection;
  only the Wi-Fi subnet itself is routed over Wi-Fi;
- is not saved with its password (the key is passed for this connection only)
  and never auto-connects;
- is deleted after the run, and the Wi-Fi driver is unloaded again if the
  launcher loaded it (set wifi_module in tests/webrtc/config/e2e.yaml).
"""
import fcntl
import ipaddress
import json
import os
import subprocess
import tempfile
import time

CONNECTION = 'esp32-board-tests'


def _nmcli(*args, check=True):
    result = subprocess.run(['nmcli', *args], capture_output=True, text=True)
    if check and result.returncode:
        # Not CalledProcessError: its message repeats the arguments, including the SSID.
        raise RuntimeError(f'nmcli {args[0]} failed: {(result.stderr or result.stdout).strip()}')
    return result


def _wifi_device():
    for line in _nmcli('-t', '-f', 'DEVICE,TYPE', 'device').stdout.splitlines():
        device, _, kind = line.rpartition(':')
        if kind == 'wifi':
            return device
    return None


def _addresses(device):
    out = subprocess.run(['ip', '-j', '-4', 'addr', 'show', 'dev', device],
                         check=True, capture_output=True, text=True).stdout
    return [ipaddress.IPv4Interface(f"{a['local']}/{a['prefixlen']}")
            for link in json.loads(out) for a in link.get('addr_info', [])]


def _default_routes(device):
    out = subprocess.run(['ip', '-j', '-4', 'route', 'show', 'default', 'dev', device],
                         check=True, capture_output=True, text=True).stdout
    return json.loads(out)


def connect(ssid, password, module, lock_path):
    """Join the Wi-Fi; return the state disconnect() needs."""
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    lock = lock_path.open('a')
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        lock.close()
        raise RuntimeError('Another board test is using the Wi-Fi connection') from None
    state = {'lock': lock, 'module': None, 'connection': False}
    try:
        device = _wifi_device()
        if device is None and module:
            # An explicit modprobe loads a driver blacklisted only from autoloading.
            subprocess.run(['modprobe', module], check=True)
            state['module'] = module
            deadline = time.monotonic() + 30
            while device is None and time.monotonic() < deadline:
                time.sleep(1)
                device = _wifi_device()
        if device is None:
            raise RuntimeError('No Wi-Fi adapter; set wifi_module in tests/webrtc/config/e2e.yaml '
                               'to the driver to load')
        _nmcli('radio', 'wifi', 'on')
        _nmcli('connection', 'delete', CONNECTION, check=False)  # Left over from an interrupted run.
        _nmcli('connection', 'add', 'type', 'wifi', 'con-name', CONNECTION, 'ifname', device,
               'ssid', ssid, 'connection.autoconnect', 'no',
               'wifi-sec.key-mgmt', 'wpa-psk', 'wifi-sec.psk-flags', '2',
               'ipv4.method', 'auto', 'ipv4.never-default', 'yes', 'ipv4.ignore-auto-dns', 'yes',
               'ipv4.route-metric', '900', 'ipv6.method', 'disabled')
        state['connection'] = True
        print(f'Joining the camera Wi-Fi on {device} (no default route)…', flush=True)
        descriptor, secret = tempfile.mkstemp(prefix='wifi-')
        try:
            with os.fdopen(descriptor, 'w') as file:
                file.write(f'802-11-wireless-security.psk:{password}\n')
            deadline = time.monotonic() + 90
            while True:
                # Scans right after loading the driver can miss the network; retry.
                result = _nmcli('--wait', '45', 'connection', 'up', CONNECTION,
                                'passwd-file', secret, check=False)
                if result.returncode == 0:
                    break
                if time.monotonic() > deadline:
                    raise RuntimeError('Could not join the camera Wi-Fi: '
                                       + (result.stderr or result.stdout).strip().replace(password, '<redacted>'))
                _nmcli('device', 'wifi', 'rescan', 'ifname', device, check=False)
                time.sleep(5)
        finally:
            os.unlink(secret)
        if _default_routes(device):
            raise RuntimeError('The camera Wi-Fi added a default route; refusing to continue')
        addresses = _addresses(device)
        if not addresses:
            raise RuntimeError('The camera Wi-Fi gave this computer no IPv4 address')
        print('Camera Wi-Fi joined: ' + ', '.join(str(a.network) for a in addresses)
              + ' routed over Wi-Fi; all other traffic stays on the wired connection', flush=True)
        return state
    except BaseException:
        disconnect(state)
        raise


def disconnect(state):
    if state['connection']:
        _nmcli('connection', 'delete', CONNECTION, check=False)
    if state['module']:
        subprocess.run(['modprobe', '-r', state['module']], check=False)
    state['lock'].close()
