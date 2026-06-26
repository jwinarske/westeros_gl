#!/usr/bin/env bash
# Start Westeros as DRM master on a KMS card, using the westeros-gl backend.
# Run from a FREE VT (logged in) where no other compositor holds the card.
# Ctrl-C stops it. Output is shown and tee'd to westeros.log.
#
#   ./run-westeros.sh                       # card1, 1280x1440, WESTEROS_GL_DEBUG=1
#   WAYLAND_DEBUG=1 ./run-westeros.sh        # also log the wayland protocol
#   ./run-westeros.sh /dev/dri/card0 1920x1080
#
# The window size MUST match the panel's mode (card1/DP-1 here reports
# 1280x1440); a smaller scanout makes drmModeSetCrtc fail with ENOSPC.
set -u
GL=/mnt/raid10/workspace-automation/app/westeros_gl
WST=/mnt/raid10/workspace-automation/app/westeros-2.1.1
DRMCXX=/mnt/raid10/workspace-automation/app/drm-cxx/builddir/src
CARD="${1:-/dev/dri/card1}"
SIZE="${2:-1280x1440}"
LOG="$GL/westeros.log"

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
export WESTEROS_DRM_CARD="$CARD"
export WESTEROS_GL_DEBUG="${WESTEROS_GL_DEBUG:-1}"
export LD_PRELOAD="$GL/build/libwesteros_gl.so.0.0.0"
export LD_LIBRARY_PATH="$WST/.libs:$GL/build:$DRMCXX:$WST/external/install/lib:${LD_LIBRARY_PATH:-}"
# WAYLAND_DEBUG is passed through from the environment if the caller set it.

if [ ! -x "$WST/.libs/westeros" ]; then
  echo "westeros binary not found at $WST/.libs/westeros" >&2
  exit 1
fi
if [ ! -e "$GL/build/libwesteros_gl.so.0.0.0" ]; then
  echo "backend not built: $GL/build/libwesteros_gl.so.0.0.0 (run meson compile -C $GL/build)" >&2
  exit 1
fi

rm -f "$XDG_RUNTIME_DIR/westeros-0" "$XDG_RUNTIME_DIR/westeros-0.lock" 2>/dev/null
echo "starting westeros: card=$CARD size=$SIZE display=westeros-0"
echo "  WESTEROS_GL_DEBUG=$WESTEROS_GL_DEBUG  WAYLAND_DEBUG=${WAYLAND_DEBUG:-0}  log=$LOG"
echo "  clients connect with: XDG_RUNTIME_DIR=$XDG_RUNTIME_DIR WAYLAND_DISPLAY=westeros-0"
echo "  (Ctrl-C to stop)"

"$WST/.libs/westeros" \
  --renderer libwesteros_render_gl.so.0.0.0 \
  --display westeros-0 \
  --window-size "$SIZE" 2>&1 | tee "$LOG"
