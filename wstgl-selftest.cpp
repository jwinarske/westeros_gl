// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
// clang-format off
/*
 * wstgl-selftest.cpp
 *
 * Standalone KMS smoke test for the westeros-gl backend -- NO Westeros, NO GL
 * rendering beyond a full-surface glClear. It exercises exactly the path
 * Westeros's GL renderer drives, so a pass here means the backend can modeset
 * and page-flip on the target card:
 *
 *   WstGLInit()                       -> open WESTEROS_DRM_CARD, pick conn/crtc/mode
 *   WstGLCreateNativeWindow()         -> gbm_surface at mode size
 *   eglGetDisplay(EGL_DEFAULT_DISPLAY)-> (interposed) gbm platform display
 *   eglInitialize / ChooseConfig
 *   eglCreateWindowSurface(gbm_surface)-> (interposed) record EGLSurface->gbm
 *   per frame: glClear(color); eglSwapBuffers -> (interposed) modeset / flip
 *
 * The screen fades green -> red over `frames`. Seeing that on the panel proves
 * the whole KMS scanout path works in isolation.
 *
 * Run from a FREE VT (holds DRM master), with the backend LD_PRELOAD'ed so its
 * EGL interposers win over libEGL:
 *
 *   export WESTEROS_DRM_CARD=/dev/dri/card1
 *   export WESTEROS_GL_DEBUG=1
 *   export LD_PRELOAD=$PWD/build/libwesteros_gl.so.0.0.0
 *   ./build/wstgl-selftest [frames]
 */
// clang-format on

#include "westeros-gl.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <gbm.h>

#include <cstdio>
#include <cstdlib>

#define CHECK(cond, msg)                                              \
  do {                                                                \
    if (!(cond)) {                                                    \
      fprintf(stderr, "FAIL: %s (egl 0x%x)\n", (msg), eglGetError()); \
      return 1;                                                       \
    }                                                                 \
  } while (0)

int main(int argc, char** argv) {
  const int frames =
      (argc > 1) ? static_cast<int>(strtol(argv[1], nullptr, 10)) : 120;

  // --- Phase 1: backend init ------------------------------------------------
  WstGLCtx* ctx = WstGLInit();
  if (!ctx) {
    fprintf(stderr,
            "FAIL: WstGLInit (set WESTEROS_DRM_CARD, run on a free VT)\n");
    return 1;
  }
  printf("OK: WstGLInit\n");

  // --- Phase 2: native (scanout) window ------------------------------------
  // 0x0 -> backend uses the full mode size.
  void* nw = WstGLCreateNativeWindow(ctx, 0, 0, 0, 0);
  if (!nw) {
    fprintf(stderr, "FAIL: WstGLCreateNativeWindow\n");
    WstGLTerm(ctx);
    return 1;
  }
  printf("OK: WstGLCreateNativeWindow -> %p\n", nw);

  // --- Phase 3: EGL/GLES on the gbm display --------------------------------
  EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);  // interposed -> gbm
  CHECK(dpy != EGL_NO_DISPLAY, "eglGetDisplay");
  EGLint major = 0, minor = 0;
  CHECK(eglInitialize(dpy, &major, &minor), "eglInitialize");
  printf("OK: eglInitialize %d.%d\n", major, minor);

  CHECK(eglBindAPI(EGL_OPENGL_ES_API), "eglBindAPI");
  const EGLint cfgAttr[] = {EGL_SURFACE_TYPE,
                            EGL_WINDOW_BIT,
                            EGL_RENDERABLE_TYPE,
                            EGL_OPENGL_ES2_BIT,
                            EGL_RED_SIZE,
                            8,
                            EGL_GREEN_SIZE,
                            8,
                            EGL_BLUE_SIZE,
                            8,
                            EGL_ALPHA_SIZE,
                            0,
                            EGL_NONE};
  // On the gbm platform the chosen config's EGL_NATIVE_VISUAL_ID must equal the
  // gbm surface's format (XRGB8888, what the backend creates), or
  // eglCreateWindowSurface returns EGL_BAD_MATCH. eglChooseConfig alone may
  // return a differently-formatted (e.g. 10-bit) config first, so match it.
  EGLConfig configs[64];
  EGLint nCfg = 0;
  CHECK(eglChooseConfig(dpy, cfgAttr, configs, 64, &nCfg) && nCfg > 0,
        "eglChooseConfig");
  EGLConfig cfg = nullptr;
  for (EGLint i = 0; i < nCfg; ++i) {
    EGLint vid = 0;
    if (eglGetConfigAttrib(dpy, configs[i], EGL_NATIVE_VISUAL_ID, &vid) &&
        vid == static_cast<EGLint>(GBM_FORMAT_XRGB8888)) {
      cfg = configs[i];
      break;
    }
  }
  if (!cfg) {
    fprintf(stderr,
            "FAIL: no EGLConfig with XRGB8888 native visual (%d cfgs)\n", nCfg);
    return 1;
  }

  EGLSurface surf =
      eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)nw, nullptr);
  CHECK(surf != EGL_NO_SURFACE, "eglCreateWindowSurface");
  const EGLint ctxAttr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
  EGLContext gl = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctxAttr);
  CHECK(gl != EGL_NO_CONTEXT, "eglCreateContext");
  CHECK(eglMakeCurrent(dpy, surf, surf, gl), "eglMakeCurrent");
  printf(
      "OK: EGL context current; presenting %d frames (modeset on first swap)\n",
      frames);

  // --- Phase 4: clear + swap (drives modeset, then page flips) -------------
  for (int i = 0; i < frames; ++i) {
    const float t = (frames > 1)
                        ? static_cast<float>(i) / static_cast<float>(frames - 1)
                        : 1.0f;
    glClearColor(t, 1.0f - t, 0.25f, 1.0f);  // green -> red sweep
    glClear(GL_COLOR_BUFFER_BIT);
    if (!eglSwapBuffers(dpy, surf)) {
      fprintf(stderr, "FAIL: eglSwapBuffers at frame %d (egl 0x%x)\n", i,
              eglGetError());
      break;
    }
  }
  printf("OK: presented %d frames\n", frames);

  // --- teardown ------------------------------------------------------------
  // EGL teardown (incl. eglTerminate) is the display owner's job and must
  // happen BEFORE WstGLTerm, which destroys the gbm surfaces the EGLSurface
  // wraps. WstGLTerm itself does not terminate the display it handed out.
  eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  eglDestroyContext(dpy, gl);
  eglDestroySurface(dpy, surf);
  eglTerminate(dpy);
  WstGLDestroyNativeWindow(ctx, nw);
  WstGLTerm(ctx);
  printf("DONE\n");
  return 0;
}
