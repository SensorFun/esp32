#!/usr/bin/env bash
# Prepare a Debian or Ubuntu VM to host the web test's browser.
# Run from this computer with: tests/webrtc/web_test.sh --setup-vm
# Installs uv, Python and Playwright's Chromium in the user's home without root;
# safe to run again. Chromium's system libraries need root once: they are
# installed here when sudo works without a password, otherwise the script prints
# the one command to run on the VM.
set -euo pipefail
venv="${HOME}/esp32-e2e-browser"
export PATH="${HOME}/.local/bin:${PATH}"
if ! command -v uv >/dev/null; then
  curl -LsSf https://astral.sh/uv/install.sh | env UV_NO_MODIFY_PATH=1 sh
fi
uv venv --quiet --allow-existing --python 3.12 "${venv}"
uv pip install --quiet --python "${venv}/bin/python" playwright==1.65.2
"${venv}/bin/playwright" install chromium chromium-headless-shell
missing="$(find "${HOME}/.cache/ms-playwright" -type f \( -name chrome -o -name chrome-headless-shell \) \
  -exec ldd {} + 2>/dev/null | grep 'not found' | sort -u || true)"
if [ -n "${missing}" ]; then
  if sudo -n true 2>/dev/null; then
    sudo "${venv}/bin/playwright" install-deps chromium
  else
    echo "Chromium needs system libraries that require root. Run this once on the VM:" >&2
    echo "  sudo ${venv}/bin/playwright install-deps chromium" >&2
    echo "then run tests/webrtc/web_test.sh --setup-vm again." >&2
    exit 1
  fi
fi
echo "Test browser ready: $("${venv}/bin/playwright" --version)"
