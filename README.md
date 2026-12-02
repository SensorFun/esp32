# ESP32 workspace

ESP-IDF camera firmware (C/C++) with Python host tooling and a React
[project site](site/README.md) that provides the browser flasher and the remote
WebRTC viewer.

## Layout

- `projects/webrtc/`: [encrypted WebRTC camera firmware](projects/webrtc/README.md)
  with sensor controls, motion detection and SD recording.
- `projects/common/`: shared components ([application lifecycle](projects/common/application/README.md),
  [Wi-Fi provisioning](projects/common/provisioning/README.md)).
- `boards/`: board pin headers.
- `config/`: Hydra build/flash configuration, board catalogs and device profiles
  ([details](config/README.md)).
- `tools/`: `build.py`, `flash.py`, `provision.py` and the browser-flasher packager.
- `python/esp32_workspace/`: lower-level `esp32` CLI.
- `docker/`: ESP-IDF v6.1 build images.
- `site/`: React site, deployed to GitHub Pages.

## Supported devices

| `device=` | Hardware |
| --- | --- |
| `esp32_cam` (default) | AI Thinker ESP32-CAM (OV2640/OV3660) |
| `esp32s3_wroom` | Espressif ESP32-S3 N16R8 WROOM camera (GC0308) |
| `esp32s3_goouuu` | GOOUUU ESP32-S3-CAM N16R8 (OV2640/OV3660) |

## Build and flash

Requirements: Python 3 and Docker Compose v2. The build runs ESP-IDF in Docker;
flashing runs on the host and needs only the Python package.

```sh
python3 -m venv .venv
source .venv/bin/activate
python -m pip install -e '.[flash]'
```

**1. Build** the firmware for a device. Output goes to `build/<project>/<board>/`.

```sh
python tools/build.py device=esp32_cam
```

**2. Flash** it over USB. The port is detected automatically; pass `port=` if
several boards are connected.

```sh
python tools/flash.py device=esp32_cam
python tools/flash.py device=esp32_cam port=/dev/ttyUSB0
```

**3. Provision** Wi-Fi and the camera password over the same USB port (or use
**Provision** in the browser flasher):

```sh
python tools/provision.py --port /dev/ttyUSB0 --camera-password
```

Useful options:

- `dry_run=true`: print the command without building or flashing.
- `clear_nvs=true` (flash): erase saved Wi-Fi and camera settings.
- `baud=460800` (flash): serial speed.
- `--multirun device=esp32_cam,esp32s3_wroom` (build): build several devices.
- `--cfg job`: show the resolved configuration.

If flashing an ESP32-CAM fails with `wrong boot mode 0xb`, remove its SD card
and retry.

### Browser flasher

`python3 tools/firmware_artifacts.py` builds and packages every
project/board pair listed in `projects/<project>/config/<project>.yaml` into
`build/firmware/` for the [site flasher](site/README.md#flasher). CI runs the
same script.

### Native ESP-IDF

With ESP-IDF v6.1 installed and its `export.sh` sourced, the `esp32` CLI builds
and flashes without Docker:

```sh
python -m pip install -e .
esp32 build   --project webrtc --board esp32_ai-thinker_cam
esp32 flash   --project webrtc --board esp32_ai-thinker_cam --port /dev/ttyACM0
esp32 monitor --project webrtc --board esp32_ai-thinker_cam --port /dev/ttyACM0
```

`esp32 list` shows projects and boards; `menuconfig` and `clean` are also
available. Exit the monitor with Ctrl+]. After upgrading ESP-IDF, remove the
affected `build/<project>/<board>/` directory before rebuilding.

## Setup reset

A setup reset erases Wi-Fi and all saved settings, then waits for USB
provisioning. The board never opens a setup access point.

- **ESP32-CAM:** connect **IO12 to GND** for two seconds, then disconnect.
- **ESP32-S3:** hold **BOOT** for two seconds while running.
- Serial command `wifi-reset`.

## Remote viewing

Open the WebRTC project on the GitHub Pages site and enter the camera MAC and
camera password. See the [end-to-end test guide](site/scripts/README.md) to run
the viewer locally.

## Development

```sh
python -m pip install -e '.[dev]'
pre-commit install                     # whitespace, syntax and Gitleaks checks
PYTHONPATH=python python3 -m pytest tests --ignore=tests/webrtc/e2e
./docker/docker.sh --build esp32 build # run any command in the dev image
```

To add a board or device profile, see [config/README.md](config/README.md#adding-a-board).
