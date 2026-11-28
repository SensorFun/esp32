#!/usr/bin/env bash
# Stream each provisioned camera for 5 s through the live website, using a
# browser on the test VM so the site sees another public IP (see web_launcher.py).
set -euo pipefail
root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "${root}"
exec uv run --no-project \
  --with hydra-core --with pyyaml --with pyserial --with 'playwright==1.65.2' \
  python tests/webrtc/web_launcher.py "$@"
