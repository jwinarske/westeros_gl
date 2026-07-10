#!/usr/bin/env bash
# Run an EGL Wayland client on Westeros while Westeros is DRM master on card1.
# Run from a FREE VT (logged in). Westeros runs in the background; the client
# runs in the foreground. Ctrl-C stops the client and tears Westeros down.
#
#   ./run-client-on-westeros.sh                 # simple_shell_egl
#   ./run-client-on-westeros.sh /path/to/client [client args...]
#
# Env overrides: WESTEROS_ROOT (westeros checkout), DRMCXX_ROOT (drm-cxx build
# src dir), WCS_ROOT (wayland-cxx-scanner checkout, for the default client);
# all default to siblings of this repo.
set -u

# Resolve this script's real directory (following symlinks) -> repo root, so no
# absolute paths are baked in.
src="${BASH_SOURCE[0]}"
while [ -h "$src" ]; do
  dir="$(cd -P "$(dirname "$src")" >/dev/null 2>&1 && pwd)"
  src="$(readlink "$src")"
  case "$src" in /*) ;; *) src="$dir/$src" ;; esac
done
GL="$(cd -P "$(dirname "$src")" >/dev/null 2>&1 && pwd)"

WST="${WESTEROS_ROOT:-$GL/../westeros-2.1.1}"
[ -d "$WST" ] || { echo "westeros checkout not found: $WST (set WESTEROS_ROOT)" >&2; exit 1; }
WST="$(cd "$WST" && pwd)"
DRMCXX="${DRMCXX_ROOT:-$GL/../drm-cxx/builddir/src}"
[ -d "$DRMCXX" ] && DRMCXX="$(cd "$DRMCXX" && pwd)"
WCS="${WCS_ROOT:-$GL/../wayland-cxx-scanner}"

CLIENT="${1:-$WCS/build/examples/simple-shell-egl/simple_shell_egl}"
[ $# -gt 0 ] && shift

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
rm -f "$XDG_RUNTIME_DIR/westeros-0" 2>/dev/null

# 1) Westeros as DRM master on card1, in the background. --window-size must match
#    the panel mode (card1/DP-1 reports 1280x1440) or modeset fails with ENOSPC.
WESTEROS_DRM_CARD=/dev/dri/card1 WESTEROS_GL_DEBUG=1 \
LD_PRELOAD="$GL/build/libwesteros_gl.so.0.0.0" \
LD_LIBRARY_PATH="$WST/.libs:$GL/build:$DRMCXX:$WST/external/install/lib" \
  "$WST/.libs/westeros" --renderer libwesteros_render_gl.so.0.0.0 \
                        --display westeros-0 --window-size 1280x1440 \
  > "$GL/westeros.log" 2>&1 &
WPID=$!
trap 'kill -INT "$WPID" 2>/dev/null; wait "$WPID" 2>/dev/null' EXIT

# 2) wait for the compositor socket.
for _ in $(seq 1 50); do
  [ -S "$XDG_RUNTIME_DIR/westeros-0" ] && break
  kill -0 "$WPID" 2>/dev/null || { echo "westeros exited early; see $GL/westeros.log"; exit 1; }
  sleep 0.1
done
[ -S "$XDG_RUNTIME_DIR/westeros-0" ] || { echo "westeros-0 never appeared; see $GL/westeros.log"; exit 1; }
echo "compositor up on westeros-0 (DRM master on card1). Launching client; Ctrl-C to stop."

# 3) the EGL client in the foreground. It is a normal Wayland client, so the
#    backend must NOT be preloaded into it.
WAYLAND_DISPLAY=westeros-0 LD_PRELOAD= "$CLIENT" "$@"
