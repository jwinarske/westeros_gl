#!/usr/bin/env bash
# Run Westeros as a nested Wayland client (an xdg_toplevel) inside the host
# session, using the Wayland westeros-gl provider. A window appears on the host
# compositor; Ctrl-C stops it.
#
#   ./run-westeros-desktop.sh                 # 1280x720 on $WAYLAND_DISPLAY
#   ./run-westeros-desktop.sh 960 540
#
# Build first with the Wayland provider:
#   meson setup build -Dprovider=wayland && meson compile -C build
# Env overrides: WSTGL_BUILD (build dir), WESTEROS_ROOT (westeros checkout,
# defaults to a sibling of this repo).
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

# The westeros checkout: WESTEROS_ROOT if set, else a sibling of this repo.
WST="${WESTEROS_ROOT:-$GL/../westeros-2.1.1}"
[ -d "$WST" ] || { echo "westeros checkout not found: $WST (set WESTEROS_ROOT)" >&2; exit 1; }
WST="$(cd "$WST" && pwd)"   # canonicalize

BUILD="${WSTGL_BUILD:-$GL/build}"
W="${1:-1280}"
H="${2:-720}"

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
: "${WAYLAND_DISPLAY:?set WAYLAND_DISPLAY to the host compositor socket}"

BACKEND="$BUILD/wayland/libwesteros_gl.so.0"
RUNNER="$BUILD/wayland/westeros-desktop"
[ -x "$RUNNER" ] || { echo "runner not built: $RUNNER (meson compile -C $BUILD)" >&2; exit 1; }
[ -e "$BACKEND" ] || { echo "backend not built: $BACKEND" >&2; exit 1; }

rm -f "$XDG_RUNTIME_DIR/westeros-0" "$XDG_RUNTIME_DIR/westeros-0.lock" 2>/dev/null
echo "starting nested westeros-desktop: ${W}x${H} on host $WAYLAND_DISPLAY (socket westeros-0)"
echo "  clients connect with: WAYLAND_DISPLAY=westeros-0 LD_PRELOAD= <client>"
echo "  (Ctrl-C to stop)"

# LD_PRELOAD the provider so render-gl's WstGL*/eglGetDisplay resolve to it;
# LD_LIBRARY_PATH lets Westeros dlopen its renderer module and helper libs.
exec env \
  WESTEROS_GL_DEBUG="${WESTEROS_GL_DEBUG:-1}" \
  WSTGL_OUTPUT_WIDTH="$W" WSTGL_OUTPUT_HEIGHT="$H" \
  LD_PRELOAD="$BACKEND" \
  LD_LIBRARY_PATH="$WST/.libs:$WST/external/install/lib:${LD_LIBRARY_PATH:-}" \
  "$RUNNER"
