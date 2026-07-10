// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// T-U04 -- WstGL API-surface contract for the Wayland provider.
//
// Two guarantees, verified without a compositor:
//
//  1. Symbol completeness. Westeros's render-gl links against -lwesteros_gl and
//     references a fixed set of WstGL entry points (verified against the pinned
//     upstream: WstGLInit/Term, WstGLCreate/DestroyNativeWindow, and the four
//     pixmap calls). Taking the address of each below forces the linker to
//     resolve them, so a dropped export fails this test's link (the provider is
//     also built with -Wl,--no-undefined).
//
//  2. Pixmap not-supported tolerance (N3). The Wayland backend has no SoC video
//     pixmap path. render-gl gates its whole native-pixmap texture path on
//     WstGLGetNativePixmap returning true; a false return makes it fall back,
//     and surface->nativePixmap stays null so the other pixmap entry points are
//     never invoked on real data. This replays that contract and confirms the
//     stubs report "unsupported" without crashing.
#include "westeros-gl.h"

#include <cstdio>

namespace {

// Referencing every symbol render-gl needs makes their absence a link error.
void* const kRequiredSymbols[] = {
    reinterpret_cast<void*>(&WstGLInit),
    reinterpret_cast<void*>(&WstGLTerm),
    reinterpret_cast<void*>(&WstGLCreateNativeWindow),
    reinterpret_cast<void*>(&WstGLDestroyNativeWindow),
    reinterpret_cast<void*>(&WstGLGetNativePixmap),
    reinterpret_cast<void*>(&WstGLGetNativePixmapDimensions),
    reinterpret_cast<void*>(&WstGLGetEGLNativePixmap),
    reinterpret_cast<void*>(&WstGLReleaseNativePixmap),
};

}  // namespace

int main() {
  int failures = 0;
  auto expect = [&](bool cond, const char* what) {
    if (!cond) {
      std::fprintf(stderr, "FAIL: %s\n", what);
      ++failures;
    }
  };

  // All eight required entry points must be present. Reading each address at
  // runtime ODR-uses the symbols, so a missing export fails the link.
  int present = 0;
  for (void* p : kRequiredSymbols)
    if (p != nullptr)
      ++present;
  expect(present == 8,
         "provider exports the eight WstGL entry points render-gl references");

  // render-gl: WstGLGetNativePixmap(glCtx, deviceBuffer, &surface->nativePixmap)
  // is the gate; the Wayland backend never supports it, so it must return false
  // and must not fabricate a pixmap into the out-param.
  void* nativePixmap = nullptr;
  const bool got =
      WstGLGetNativePixmap(nullptr, reinterpret_cast<void*>(0x1234), &nativePixmap);
  expect(!got, "WstGLGetNativePixmap returns false (unsupported)");

  // The remaining entry points are guarded behind a non-null nativePixmap in
  // render-gl, but must be safe to call regardless. Reaching each line proves no
  // crash; the EGL pixmap must be null.
  int w = -1, h = -1;
  WstGLGetNativePixmapDimensions(nullptr, nullptr, &w, &h);
  const void* egl = WstGLGetEGLNativePixmap(nullptr, nullptr);
  expect(egl == nullptr, "WstGLGetEGLNativePixmap returns null (unsupported)");
  WstGLReleaseNativePixmap(nullptr, nullptr);

  if (failures == 0)
    std::printf(
        "api-surface: 8 WstGL symbols exported; pixmap path reports unsupported, "
        "R3 callers tolerated\n");
  return failures ? 1 : 0;
}
