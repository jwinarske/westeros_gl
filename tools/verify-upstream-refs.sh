#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# verify-upstream-refs.sh -- guard the upstream code locations (R1..R12) that the
# Wayland-nested WstGL provider is built against.
#
# Each reference is a FACT (a symbol / call site) that must exist in a specific
# upstream Westeros source file. We match the fact by pattern, not by exact line,
# so cosmetic churn upstream does not break the build. A missing fact is a hard
# failure (exit 1): the code that depends on it must be revisited. A fact that
# has MOVED from its recorded baseline line is reported as drift -- a warning by
# default, or a failure under --strict (use on an upstream SHA/version bump to
# force the baseline to be re-pinned deliberately).
#
# Usage:
#   verify-upstream-refs.sh [--strict] [WESTEROS_SRC]
#   WESTEROS_SRC=/path/to/westeros verify-upstream-refs.sh
#
# WESTEROS_SRC defaults to ../westeros-2.1.1 relative to this repo, which is the
# tree the baseline lines below were pinned against.

set -u

strict=0
src_arg=""
for a in "$@"; do
  case "$a" in
    --strict) strict=1 ;;
    -h|--help) sed -n '2,26p' "$0"; exit 0 ;;
    *) src_arg="$a" ;;
  esac
done

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$script_dir/.." && pwd)"
WESTEROS_SRC="${src_arg:-${WESTEROS_SRC:-$repo_root/../westeros-2.1.1}}"

if [ ! -d "$WESTEROS_SRC" ]; then
  printf 'error: Westeros source tree not found: %s\n' "$WESTEROS_SRC" >&2
  printf '       set WESTEROS_SRC or pass the path as an argument\n' >&2
  exit 2
fi

pass=0 fail=0 drift=0

# check <id> <file> <baseline> <desc> <pat1> [pat2 ...]
#   baseline is "N" or "LO-HI"; every pattern must be present in <file>; the
#   first pattern's first match line is compared against baseline for drift.
check() {
  local id="$1" file="$2" base="$3" desc="$4"; shift 4
  local path="$WESTEROS_SRC/$file"
  if [ ! -f "$path" ]; then
    printf 'FAIL %-4s %s :: file not found: %s\n' "$id" "$desc" "$file"
    fail=$((fail + 1)); return
  fi
  local pat line
  for pat in "$@"; do
    if ! grep -qE "$pat" "$path"; then
      printf 'FAIL %-4s %s :: missing /%s/ in %s\n' "$id" "$desc" "$pat" "$file"
      fail=$((fail + 1)); return
    fi
  done
  line="$(grep -nE "$1" "$path" | head -1 | cut -d: -f1)"
  local lo="${base%-*}" hi="${base#*-}"
  if [ "$line" -ge "$lo" ] && [ "$line" -le "$hi" ]; then
    printf 'PASS %-4s %s:%s  %s\n' "$id" "$file" "$line" "$desc"
    pass=$((pass + 1))
  else
    printf 'DRIFT %-3s %s:%s  (baseline %s)  %s\n' "$id" "$file" "$line" "$base" "$desc"
    drift=$((drift + 1))
  fi
}

# check_absent <id> <file> <baseline> <desc> <present-pat> <forbidden-pat>
#   present-pat must exist (anchors the region); forbidden-pat must NOT.
check_absent() {
  local id="$1" file="$2" base="$3" desc="$4" present="$5" forbidden="$6"
  local path="$WESTEROS_SRC/$file"
  if [ ! -f "$path" ]; then
    printf 'FAIL %-4s %s :: file not found: %s\n' "$id" "$desc" "$file"
    fail=$((fail + 1)); return
  fi
  if ! grep -qE "$present" "$path"; then
    printf 'FAIL %-4s %s :: anchor /%s/ absent in %s\n' "$id" "$desc" "$present" "$file"
    fail=$((fail + 1)); return
  fi
  if grep -qE "$forbidden" "$path"; then
    printf 'FAIL %-4s %s :: unexpected /%s/ present in %s\n' "$id" "$desc" "$forbidden" "$file"
    fail=$((fail + 1)); return
  fi
  local line; line="$(grep -nE "$present" "$path" | head -1 | cut -d: -f1)"
  local lo="${base%-*}" hi="${base#*-}"
  if [ "$line" -ge "$lo" ] && [ "$line" -le "$hi" ]; then
    printf 'PASS %-4s %s:%s  %s\n' "$id" "$file" "$line" "$desc"
    pass=$((pass + 1))
  else
    printf 'DRIFT %-3s %s:%s  (baseline %s)  %s\n' "$id" "$file" "$line" "$base" "$desc"
    drift=$((drift + 1))
  fi
}

printf 'Verifying upstream refs against: %s\n\n' "$WESTEROS_SRC"

check R1  westeros-render-gl.cpp 1813 \
  'embedded path calls eglGetDisplay(EGL_DEFAULT_DISPLAY) - must be interposed' \
  'eglGetDisplay[[:space:]]*\([[:space:]]*EGL_DEFAULT_DISPLAY'

check R2  westeros-render-gl.cpp 1907-1911 \
  'embedded path creates native window via WstGLCreateNativeWindow' \
  'nativeWindow=[[:space:]]*WstGLCreateNativeWindow' \
  'WESTEROS_PLATFORM_EMBEDDED'

check R3  westeros-render-gl.cpp 468-630 \
  'renderer owns WstGLInit / WstGLDestroyNativeWindow / WstGLTerm lifecycle' \
  'WstGLInit[[:space:]]*\([[:space:]]*\)' \
  'WstGLDestroyNativeWindow' \
  'WstGLTerm[[:space:]]*\('

check R4  westeros-render-gl.cpp 497-518 \
  'eglBindWaylandDisplayWL binds the server display (legacy wl_drm path)' \
  'eglBindWaylandDisplayWL[[:space:]]*\([[:space:]]*rendererGL->eglDisplay'

check R5  westeros-render-gl.cpp 1373-1533 \
  'LDB commit path extracts per-plane fd/offset/stride/modifier' \
  'WstLDBBufferGetPlaneFd' \
  'WstLDBBufferGetPlaneOffsetAndStride' \
  'WstLDBBufferGetPlaneModifier'

check R6  linux-dmabuf/westeros-linux-dmabuf.cpp 450 \
  'LDB global created at version 3 (modifier events, no feedback v4)' \
  'wl_global_create[[:space:]]*\(.*zwp_linux_dmabuf_v1_interface,[[:space:]]*3'

check R7  linux-dmabuf/westeros-linux-dmabuf.cpp 387-403 \
  'format/modifier advertisement sourced from WstRendererQueryDmabufModifiers' \
  'WstRendererQueryDmabufModifiers'

check R8  westeros-compositor.h 215-222 \
  'WstCompositorSetRendererModule -- out-of-tree renderer seam' \
  'WstCompositorSetRendererModule[[:space:]]*\('

check R9  westeros-compositor.h 605-650 \
  'input injection API (KeyEvent, PointerEnter, PointerButtonEvent, ...)' \
  'WstCompositorKeyEvent[[:space:]]*\(' \
  'WstCompositorPointerEnter[[:space:]]*\(' \
  'WstCompositorPointerButtonEvent[[:space:]]*\('

check R10 westeros-compositor.h 337-348 \
  'WstCompositorResolutionChangeBegin/End -- resize seam' \
  'WstCompositorResolutionChangeBegin[[:space:]]*\(' \
  'WstCompositorResolutionChangeEnd[[:space:]]*\('

check_absent R11 westeros-nested.cpp 580-605 \
  'nested registry binds simple_shell but no xdg/wl_shell (Option B gap)' \
  'wl_registry_bind\(registry, id, &wl_simple_shell_interface' \
  'wl_registry_bind\(registry, id, &(xdg_wm_base|wl_shell)_interface'

check R12 westeros-compositor.cpp 4030-4040 \
  'WstLDBInit gated on ENABLE_LDBPROTOCOL -- build requirement' \
  'WstLDBInit[[:space:]]*\([[:space:]]*ctx->display' \
  'ENABLE_LDBPROTOCOL'

printf '\n%d passed, %d drifted, %d failed\n' "$pass" "$drift" "$fail"

if [ "$fail" -gt 0 ]; then exit 1; fi
if [ "$drift" -gt 0 ] && [ "$strict" -eq 1 ]; then
  printf 'strict: drift treated as failure\n' >&2
  exit 1
fi
exit 0
