// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// Shared helpers for the Wayland-backend tests. Tests that need a running host
// compositor return 77 (which meson reports as "skipped") when WstGLInit cannot
// connect, so the suite is green in a headless CI and exercised on a desktop.
#ifndef WSTGL_TEST_HARNESS_HPP_
#define WSTGL_TEST_HARNESS_HPP_

#include "wstgl-wayland.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <gbm.h>

#include <fcntl.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// meson interprets exit code 77 as SKIP.
#define WSTGL_TEST_SKIP 77

#define CHECK(cond, msg)                            \
  do {                                              \
    if (!(cond)) {                                  \
      std::fprintf(stderr, "FAIL: %s\n", (msg));    \
      return 1;                                     \
    }                                               \
  } while (0)

namespace harness {

// A LINEAR dmabuf on the render node, filled with a solid ARGB color, plus its
// single-plane import parameters.
struct Dmabuf {
  int drmFd = -1;
  gbm_device* dev = nullptr;
  gbm_bo* bo = nullptr;
  int fd = -1;
  uint32_t offset = 0;
  uint32_t stride = 0;
  uint64_t modifier = 0;
  uint32_t format = GBM_FORMAT_XRGB8888;
};

inline bool DmabufAlloc(Dmabuf& d, int w, int h, uint32_t color) {
  d.drmFd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
  if (d.drmFd < 0)
    return false;
  d.dev = gbm_create_device(d.drmFd);
  if (!d.dev)
    return false;
  d.bo = gbm_bo_create(d.dev, w, h, d.format,
                       GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING);
  if (!d.bo)
    return false;
  void* map = nullptr;
  uint32_t mstride = 0;
  auto* px = static_cast<uint8_t*>(
      gbm_bo_map(d.bo, 0, 0, w, h, GBM_BO_TRANSFER_WRITE, &mstride, &map));
  if (!px)
    return false;
  for (int y = 0; y < h; ++y) {
    auto* row = reinterpret_cast<uint32_t*>(px + y * mstride);
    for (int x = 0; x < w; ++x)
      row[x] = color;
  }
  gbm_bo_unmap(d.bo, map);
  d.fd = gbm_bo_get_fd(d.bo);
  d.offset = gbm_bo_get_offset(d.bo, 0);
  d.stride = gbm_bo_get_stride(d.bo);
  d.modifier = gbm_bo_get_modifier(d.bo);
  return d.fd >= 0;
}

inline void DmabufFree(Dmabuf& d) {
  if (d.fd >= 0)
    close(d.fd);
  if (d.bo)
    gbm_bo_destroy(d.bo);
  if (d.dev)
    gbm_device_destroy(d.dev);
  if (d.drmFd >= 0)
    close(d.drmFd);
}

// A GLES2 context on the provider's interposed (parent) EGLDisplay, bound to the
// native window from WstGLCreateNativeWindow.
struct Egl {
  EGLDisplay dpy = EGL_NO_DISPLAY;
  EGLConfig cfg = nullptr;
  EGLSurface surf = EGL_NO_SURFACE;
  EGLContext ctx = EGL_NO_CONTEXT;
};

inline bool EglSetup(void* nativeWindow, Egl& e) {
  e.dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (e.dpy == EGL_NO_DISPLAY || !eglInitialize(e.dpy, nullptr, nullptr))
    return false;
  eglBindAPI(EGL_OPENGL_ES_API);
  const EGLint attr[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8,
                         EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                         EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
  EGLint n = 0;
  if (!eglChooseConfig(e.dpy, attr, &e.cfg, 1, &n) || n < 1)
    return false;
  e.surf = eglCreateWindowSurface(
      e.dpy, e.cfg, reinterpret_cast<EGLNativeWindowType>(nativeWindow), nullptr);
  if (e.surf == EGL_NO_SURFACE)
    return false;
  const EGLint ca[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
  e.ctx = eglCreateContext(e.dpy, e.cfg, EGL_NO_CONTEXT, ca);
  if (e.ctx == EGL_NO_CONTEXT)
    return false;
  return eglMakeCurrent(e.dpy, e.surf, e.surf, e.ctx);
}

inline void EglTeardown(Egl& e) {
  if (e.dpy == EGL_NO_DISPLAY)
    return;
  eglMakeCurrent(e.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  if (e.surf != EGL_NO_SURFACE)
    eglDestroySurface(e.dpy, e.surf);
  if (e.ctx != EGL_NO_CONTEXT)
    eglDestroyContext(e.dpy, e.ctx);
  eglTerminate(e.dpy);
}

// Read "presented" out of the stats JSON (small, fixed shape from the provider).
inline long StatPresented(WstGLCtx* c) {
  char buf[512];
  WstGLGetStatsJson(c, buf, sizeof buf);
  const char* p = std::strstr(buf, "\"presented\":");
  return p ? std::atol(p + 12) : -1;
}

}  // namespace harness

#endif  // WSTGL_TEST_HARNESS_HPP_
