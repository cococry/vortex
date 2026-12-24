#!/usr/bin/env bash
# Copyright (c) 2026 Luca Machiedo
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

# tty testing helper.

set -euo pipefail

# Alt+E spawns $TERMINAL through vortex's child shell, so it must be exported
export TERMINAL="${TERMINAL:-foot}"
# watchdog: a hung vortex keeps DRM + keyboard, killing it hands the VT back
# to logind. SIGABRT leaves a core for `coredumpctl gdb vortex-server`. 0 disables.
TIMEOUT="${TIMEOUT:-20}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BACKEND="$ROOT/build/src/backends/drm/libdrm-backend.so"
LOG="$ROOT/build/vortex-tty.log"

if [[ "$(tty)" != /dev/tty[0-9]* ]]; then
  echo "Not on a VT ($(tty)). Switch with Ctrl+Alt+F3, log in, rerun." >&2
  exit 1
fi

if [[ ! -x "$ROOT/build/vortex-server" || ! -f "$BACKEND" ]]; then
  echo "No build found. Run: meson compile -C build" >&2
  exit 1
fi

# vortex picks the wl backend whenever this is set
unset WAYLAND_DISPLAY

# DRM owns the screen while running, so the log is the only readable output
echo "Logging to $LOG (killed after ${TIMEOUT}s)"
status=0
# line-buffered so the last lines before a hang/kill reach the log
timeout -s ABRT -k 5 "$TIMEOUT" stdbuf -oL -eL \
  "$ROOT/build/vortex-server" --verbose --backend-path "$BACKEND" "$@" \
  >"$LOG" 2>&1 || status=$?

echo "vortex exited with status $status. Log: $LOG"
exit "$status"
