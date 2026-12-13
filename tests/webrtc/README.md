# WebRTC tests

Run the firmware and protocol checks without hardware:

```sh
PYTHONPATH=python python -m pytest tests/webrtc --ignore=tests/webrtc/e2e
npm test --prefix site
```

Browser unit tests are included in the site test command. The signaling
integration suite uses Docker and is documented in the
[signaling service README](../../tools/signal_server/README.md#validation).
The `manual/` folder contains standalone checks for connected cameras.

## Board end-to-end tests

Run from any directory:

```sh
/path/to/esp32/tests/webrtc/boards_test.sh
```

The launcher uses `uv` to provide Python, pytest, browser automation,
esptool and Node dependencies. Docker must be running, and Chromium must already
be installed at `browser` in `tests/webrtc/config/e2e.yaml`.
The built-in SensorFun signaling service must be reachable.

The Telegram end-to-end test uses a real Telegram topic and runs without a
board. Set `bot_token` and `thread_id` in `tests/.secrets/e2e.yaml`. The test
discovers the group from recent bot updates, sends a silent message through
the C++ client, and deletes it by its returned message ID, even if a routing
assertion fails. Run it on its own with
`python -m pytest -s tests/webrtc/e2e/test_telegram_delivery.py`.

The launcher builds the firmware once for each device and runs both hardware
tests before building firmware for the next device. It uses the order in
`tests/webrtc/config/e2e.yaml` or the order of repeated `--device` arguments.
The fresh USB-only provisioning check verifies that the board
waits for USB setup without opening an access point, even after a failed join.
Next the test exercises public-signaling streaming and controls. Starting 10 s into the stream,
it checks that five fresh readings from the viewer's FPS badge average above 4
at the camera's default resolution (640 × 480 for OV sensors, 320 × 240 for the
GC0308). Motion detection and SD recording are switched off live (not saved)
for those readings and switched back afterwards. It also runs local camera password checks (plain
HTTP closed; no frames or settings without authentication; wrong password
rejected), three HTTPS reboot/reconnect cycles, and a settings persistence check with
three reboots. Each board leaves with default camera and motion settings:
a passing run ends with Reset to Default and Save, a run that fails during the
settings check attempts to restore them before it reports, and every run starts with `wifi-reset`, which
also erases saved camera and motion settings. A failure on one board does not cancel
the other board; the launcher exits unsuccessfully if any board fails.
If the secrets file contains `bot_token`, the last hardware test saves it
on each board and waits until its Telegram topic is ready. The camera
discovers the group from recent bot updates. If the group is missing from
the updates, send a group message the bot can receive before running the suite.
The initial board reset clears the previous topic ID, so the board can
create a new topic for its MAC address.
Each run prints the path to its full log and JUnit report under ignored
`build/board-tests/`. Failure summaries name the failed stage; the log retains
the detailed browser and USB diagnostics. Report directories are private.
The suite also writes a private `*.failure.log` as soon as a stage fails.
The remote streaming check leaves camera settings alone. The
persistence check covers the Camera settings, Motion detection and SD card recording
panels, using each panel's own buttons. It changes every available setting to a
different supported value, saves, and verifies the changes after a reboot. It then
selects Reset to Default, checks that the defaults apply live, and reboots without
Save to verify the saved settings come back. Finally it selects Reset to Default
and Save, and verifies the defaults after a reboot.
The board suite uses public signaling, and its video can take a direct LAN path.
Local browser tests allow the board's self-signed certificate in Chromium's
browser and context settings, preventing certificate-warning retries during
repeated reboots while exercising HTTPS asset loading and encrypted WebRTC.

Edit `tests/webrtc/config/e2e.yaml` to select devices. Devices must use distinct board
build directories and USB ports. Board ports are detected automatically. If several adapters match, pass
`--port DEVICE=/dev/serial/by-id/...` for each ambiguous device. The launcher locks each board against another launcher run. Close serial monitors
and other flashing tools before running.

Configure signaling in each `build/webrtc/<board>/sdkconfig` beforehand, matching
the built-in SensorFun signaling service. Builds run in separate Docker containers,
mount source read-only, and keep managed components, dependency locks and outputs
in each board's build directory. Containers publish no ports. Each streaming test builds
the website into a private temporary directory and serves it on its own host
loopback port; tests do not modify the development website's `site/dist` output.

The launcher joins this computer to the cameras' Wi-Fi (`wifi_ssid`) for the
run, so the local viewer checks can reach the boards' LAN addresses. It adds a
temporary NetworkManager connection that never becomes the default route and
ignores the Wi-Fi's DNS: only the Wi-Fi subnet is routed over Wi-Fi, and other
services keep using the wired connection. The password is not saved, and the
connection is deleted afterwards. If no Wi-Fi adapter is up, the launcher loads
`wifi_module` from `tests/webrtc/config/e2e.yaml` and unloads it again at the end.
It runs as root (or a user allowed to use `nmcli` and `modprobe`).

Create the ignored `tests/.secrets/e2e.yaml` file with the board credentials:

```yaml
wifi_ssid: "your Wi-Fi network"
wifi_password: "your Wi-Fi password"
camera_password: "your camera password"
# Optional Telegram credential.
bot_token: ""
```

The launcher reads this file once and passes the credentials to the workers
without including them in command-line arguments. Use a camera password of
12–96 UTF-8 bytes. The tests replace board provisioning and leave the configured
camera password on each board. Camera settings are restored at the end of
persistence tests.

Useful commands:

```sh
tests/webrtc/boards_test.sh --collect-only
tests/webrtc/boards_test.sh --device <configured-device>
tests/webrtc/boards_test.sh --help
```

`--collect-only` does not access USB, Docker, Wi-Fi or credentials.

## Live website stream test

`tests/webrtc/web_test.sh` checks the real website as a remote viewer would. For
each camera, one at a time, it opens https://esp32.sensorfun.net/projects/webrtc,
connects with the camera password, streams for 5 seconds and disconnects. It
fails unless frames keep arriving and the video path is direct (STUN only, no
relay) between public addresses. Run it after `boards_test.sh` has provisioned
the boards; it does not flash or change them.

The browser must not share this computer's public IP, so by default it runs on a
Debian or Ubuntu test VM over SSH with the dedicated key `~/.ssh/esp32_e2e_vm`;
only SSH is opened on the VM. Camera IDs are read from the boards over USB, and
the launcher first checks that the browser's public IP is the VM's, not this
computer's. Add the key's public half to the VM user's `~/.ssh/authorized_keys`
and the VM to `tests/.secrets/e2e.yaml`:

```yaml
viewer_vm:
  host: "VM external IP"
  user: "VM user name"
```

`--setup-vm` installs uv, Python and Playwright's Chromium in that user's home
without root. Chromium's system libraries need root once; without passwordless
sudo, the setup prints the single `sudo … install-deps chromium` command to run
on the VM.

```sh
tests/webrtc/web_test.sh --setup-vm   # once per VM
tests/webrtc/web_test.sh
tests/webrtc/web_test.sh --device <configured-device>
```

### In CI

`--browser local --camera ID` runs Chromium on the current machine and skips USB,
for a machine that is itself a remote viewer, such as a GitHub-hosted runner. The
password then comes from the `E2E_CAMERA_PASSWORD` environment variable when set.
The manual workflow `.github/workflows/web-stream.yml` does this; set the
repository variable `E2E_CAMERA_IDS` (camera IDs separated by spaces) and the
secret `E2E_CAMERA_PASSWORD`. The cameras must be online while it runs.

A VPN such as Cloudflare WARP cannot replace the VM or CI runner: its symmetric
NAT breaks the STUN-only direct WebRTC path.

## Offline motion replay

Run from the repository root:

```sh
python tests/webrtc/replay_motion.py --jobs 6
python tests/webrtc/replay_motion.py --matrix tests/webrtc/config/motion-replay.json --jobs 6
```

The default input is `camera-2026-11-23_14-59-34.avi` in `tests/data/motion/`.
The detector analyzes each clip at one eighth of its width and height.
Pass clip paths to select other fixtures. The runner compiles the firmware's
C++ detector and its JPEG decoder (`projects/webrtc/main/tjpgd/`) with the
host C and C++ compilers; no firmware build is needed.

The default profiles use firmware motion thresholds with detection enabled.
For a board-specific profile, use its `motion_get` JSON response or the
response's `values` object in the matrix's `profiles` map. Missing thresholds
use firmware defaults. The matrix runs every clip × profile × scenario in a
separate process, up to `--jobs` concurrent cases. Scenarios can repeat the
first frame (`freeze`), keep every Nth frame (`frame_stride`), and simulate
analysis taking a fixed number of microseconds (`work_us`). Set
`expect_motion` to assert detection or its absence. Omit it for exploratory
scenarios that should report results without requiring a detection.

The report defaults to `build/motion-replay/report.json`. It includes admission,
timestamps, analysis dimensions, decode failures, motion area and speed,
and the first sampled point that reaches the recording confirmation threshold.
This checks the detector and confirmation logic rather than writing recordings
or simulating SD card I/O. AVI supplies a constant average frame interval, so
replay cannot reconstruct exact capture jitter or busy periods from the
original run. The host's actual execution time never feeds the detector.

To export annotated MP4s, add `--video-output`:

```sh
uv run --no-project --with 'pillow>=10.1' --with imageio-ffmpeg python \
  tests/webrtc/replay_motion.py --video-output output/motion --jobs 6
```

The runner writes one MP4 per clip, profile, and scenario. Green boxes enclose
connected groups of cells marked as moving when the detector reports motion.
Between analyzed frames, the overlay holds the previous result and labels it
`(held)`. Rendering and encoding happen after detection and do not affect
the results. The export needs Pillow and an FFmpeg build with H.264 encoding.
