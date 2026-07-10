// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// Tier 2 passthrough mechanism: a client dmabuf is bridged to a parent
// wl_buffer and attached straight to the toplevel, skipping the GL composite.
// Verified with a synthetic GBM dmabuf -- frames are served by passthrough and
// presented to light. (No stock client both maps on Westeros and produces a
// dmabuf, so the mechanism is exercised directly here.) Skips without a host.
#include "harness.hpp"

#include <chrono>
#include <thread>

int main() {
  WstGLCtx* c = WstGLInit();
  if (!c) {
    std::fprintf(stderr, "SKIP: no host compositor\n");
    return WSTGL_TEST_SKIP;
  }
  EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  eglInitialize(dpy, nullptr, nullptr);
  void* nw = WstGLCreateNativeWindow(c, 0, 0, 640, 480);
  CHECK(nw != nullptr, "native window mapped");

  harness::Dmabuf red;
  if (!harness::DmabufAlloc(red, 640, 480, 0x00FF0000)) {
    std::fprintf(stderr, "SKIP: no render node / dmabuf\n");
    WstGLTerm(c);
    return WSTGL_TEST_SKIP;
  }

  const int kFrames = 30;
  for (int i = 0; i < kFrames; ++i) {
    CHECK(WstGLPassthroughDmabuf(c, red.bo, red.format, red.modifier, 640, 480, 1,
                                 &red.fd, &red.offset, &red.stride),
          "WstGLPassthroughDmabuf bridged + queued");
    eglSwapBuffers(dpy, EGL_NO_SURFACE);  // interposer does the direct attach
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  const long presented = harness::StatPresented(c);
  std::printf("tier2: %d passthrough frames, %ld presented\n", kFrames,
              presented);
  CHECK(presented > 0, "passed-through frames turned to light on the parent");

  WstGLReleaseBridgedBuffer(c, red.bo);
  harness::DmabufFree(red);
  eglTerminate(dpy);
  WstGLDestroyNativeWindow(c, nw);
  WstGLTerm(c);
  return 0;
}
