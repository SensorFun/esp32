# Firmware configuration

Hydra configuration shared by `tools/build.py` and `tools/flash.py`.

- `firmware.yaml`: common defaults (project `webrtc`, device `esp32_cam`).
- `build.yaml`, `flash.yaml`: tool-specific settings (`port`, `baud`, `clear_nvs`).
- `device/`: device profiles; each selects a `board`, a `frame_grabber` and a
  `lens`, plus the USB identity used to detect its programming port.
- `boards/<manufacturer>.yaml`: board catalogs.
- `frame_grabber/`: camera sensor profiles (`ov.yaml` for OV2640/OV3660,
  `gc.yaml` for GC0308); per-sensor controls are in `frame_grabber/sensors/`.
- `lens/general.yaml`: currently an empty lens profile.

Use `--cfg job` with either tool to print the resolved configuration.

## Devices

| Device | Board ID | Frame grabber |
| --- | --- | --- |
| `esp32_cam` | `esp32_ai-thinker_cam` | `ov` |
| `esp32s3_wroom` | `esp32s3n16r8_espressif_cam` | `gc` |
| `esp32s3_goouuu` | `esp32s3n16r8_goouuu_cam` | `ov` (or `frame_grabber=gc`) |

Firmware detects the physical sensor and offers that sensor's controls; there is
no default camera selection. Each build records its selection in
`firmware_selection.json`, and the host flasher rejects mismatched frame grabber
profiles. Board entries list allowed profiles in `supported_frame_grabber`.

**GC0308** captures RGB565 and uses software JPEG encoding, limited to VGA
(640 × 480). `gc.yaml` contains only implemented controls; sharpness ranges from
−2 to +2. Resolution changes reconfigure raw DMA buffers.

**GOOUUU ESP32-S3-CAM N16R8** shares the Espressif S3 header (same camera and
microSD pins), with 16 MB flash and octal PSRAM. See the
[GOOUUU V1.5 supplier guide](https://www.phippselectronics.com/support/esp32-s3-cam-ov2640-2mp-wifi-camera-development-board-users-guide/)
for its pin mapping. Its USB identity is not verified, so pass `port=` when
several boards are connected. OV5640 is not supported.

## Adding a board

Add an entry to `config/boards/<manufacturer>.yaml`, keyed by its unique board ID:

```yaml
esp32_ai-thinker_cam:
  name: AI Thinker ESP32-CAM
  header: esp32_ai-thinker_cam.h
  image: images/esp32_ai-thinker_cam.png
  target: esp32
  flash_freq: 80m
  psram_freq: 40m
  wifi_tx_buffers: {type: static, count: 16}
  lwip_iram: true
  camera_dma_buffer: 32768
  supported_frame_grabber: [ov]
```

- `header`: pin header relative to `boards/`; several entries may share one.
  Headers contain pin assignments and `common_board_config` (reset wiring, Wi-Fi
  capability). Display names come from YAML, not headers.
- `image`: a file in `config/boards/images/`.
- `flash_freq` (required): SPI flash clock (ESP32: `80m`, `40m`, `26m`, `20m`;
  ESP32-S3: `120m`, `80m`, `40m`, `20m`). Code runs from flash through a cache,
  so a slow clock slows everything.
- `psram_freq` (boards with PSRAM): ESP32 `80m` or `40m` (80 MHz needs
  `flash_freq: 80m`); ESP32-S3 `120m`, `80m` or `40m`. On the ESP32-CAM, 80 MHz
  PSRAM disrupted Wi-Fi.
- `wifi_tx_buffers` (required): `{type: static, count: 1-64}` or
  `{type: dynamic, count: 1-128}`. Static is recommended with PSRAM.
- `lwip_iram` (required): place lwIP's send/receive path in IRAM (~10 KB).
- `camera_dma_buffer` (required): largest camera DMA buffer, 8192-32768 bytes,
  in one contiguous internal RAM block. S3 boards use 16384.
- `camera_psram_dma` (optional, ESP32-S2/S3, default false): DMA straight into
  PSRAM frame buffers, needing no internal DMA buffer (used by the S3 WROOM).
- `sdkconfig_defaults` (optional): extra defaults files under `boards/`.

Add new manufacturer files to the `boards@board_catalog` list in
`firmware.yaml`, and add a `config/device/` profile to select the board by name.
`board=<id>` overrides work across manufacturers. Duplicate IDs, missing
headers and invalid metadata fail before compilation.

## sdkconfig

Defaults load in order: the project's `sdkconfig.defaults`, any board
`sdkconfig_defaults`, then the generated `build/<project>/<board>/board.defaults`.
Defaults only affect newly generated values; use `menuconfig` or remove the
board's build directory to reset. Board YAML values are the exception: before
each build, disagreeing values in an existing sdkconfig are replaced. The host
flasher and browser-flasher packager refuse a build whose flash clock no longer
matches `flash_freq`.
