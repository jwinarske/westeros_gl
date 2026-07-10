#!/usr/bin/env bash
# westeros-gl DRM-master validation.
#
# Run from a FREE VT (e.g. Ctrl-Alt-F3, then log in) so logind grants this
# user DRM access and no compositor (mutter) holds the card.
#
# Target is card1 (physical DP-1 / HDMI-A-1). card0 is Virtual-1.
#   ./validate-drm.sh                 # selftest on /dev/dri/card1, 240 frames
#   ./validate-drm.sh /dev/dri/card0  # override the card
#   ./validate-drm.sh /dev/dri/card1 600
#
# Env override: DRMCXX_ROOT (drm-cxx build src dir); defaults to a sibling of
# this repo.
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

DRMCXX="${DRMCXX_ROOT:-$GL/../drm-cxx/builddir/src}"
[ -d "$DRMCXX" ] && DRMCXX="$(cd "$DRMCXX" && pwd)"

CARD="${1:-/dev/dri/card1}"
FRAMES="${2:-240}"
LOG="$GL/validate-$(basename "$CARD").log"

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
export WESTEROS_DRM_CARD="$CARD"
export WESTEROS_GL_DEBUG=2
export LD_PRELOAD="$GL/build/libwesteros_gl.so.0.0.0"
export LD_LIBRARY_PATH="$GL/build:$DRMCXX:${LD_LIBRARY_PATH:-}"

echo "== westeros-gl DRM-master validation =="
echo "card=$CARD frames=$FRAMES"
echo "user=$(id -un) groups=$(id -Gn)"
echo "connected outputs:"
for d in /sys/class/drm/card*-*; do
  [ "$(cat "$d/status" 2>/dev/null)" = connected ] && echo "  $(basename "$d")"
done
echo "--- wstgl-selftest (expect a green->red color sweep on the panel) ---"
"$GL/build/wstgl-selftest" "$FRAMES" 2>&1 | tee "$LOG"
rc=${PIPESTATUS[0]}
echo "--- exit=$rc ; full log: $LOG ---"
if [ "$rc" -eq 0 ]; then
  echo "PASS (also confirm you actually SAW the color sweep)"
else
  echo "FAIL — paste $LOG back for diagnosis"
fi
exit "$rc"
