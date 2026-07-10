// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// Soak: churn the full lifecycle -- connect, EGL, map, dmabuf passthrough, video
// subsurface, teardown -- and assert the descriptor count stays flat (no
// per-cycle leak). Skips without a host compositor.
#include "harness.hpp"

#include <dirent.h>

namespace {
int FdCount() {
  int n = 0;
  DIR* d = opendir("/proc/self/fd");
  if (!d)
    return -1;
  while (readdir(d))
    ++n;
  closedir(d);
  return n;
}
}  // namespace

int main() {
  WstGLCtx* probe = WstGLInit();
  if (!probe) {
    std::fprintf(stderr, "SKIP: no host compositor\n");
    return WSTGL_TEST_SKIP;
  }
  WstGLTerm(probe);

  const int kCycles = 40;
  int baseline = -1;
  for (int i = 0; i < kCycles; ++i) {
    WstGLCtx* c = WstGLInit();
    CHECK(c != nullptr, "init");
    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    eglInitialize(dpy, nullptr, nullptr);
    void* nw = WstGLCreateNativeWindow(c, 0, 0, 320, 240);
    CHECK(nw != nullptr, "window");
    harness::Dmabuf d;
    if (harness::DmabufAlloc(d, 320, 240, 0x00204080)) {
      WstGLPassthroughDmabuf(c, d.bo, d.format, d.modifier, 320, 240, 1, &d.fd,
                             &d.offset, &d.stride);
      WstGLSetVideoSurface(c, reinterpret_cast<void*>(0x1), 40, 30, 160, 120,
                           d.format, d.modifier, 1, &d.fd, &d.offset, &d.stride);
      WstGLHideVideoSurface(c);
      WstGLReleaseBridgedBuffer(c, d.bo);
      harness::DmabufFree(d);
    }
    eglTerminate(dpy);
    WstGLDestroyNativeWindow(c, nw);
    WstGLTerm(c);
    if (i == 5)
      baseline = FdCount();  // after warmup
  }
  const int end = FdCount();
  std::printf("soak: %d cycles, fd baseline %d -> end %d\n", kCycles, baseline,
              end);
  CHECK(end - baseline <= 1, "descriptor count stays flat across cycles");
  return 0;
}
