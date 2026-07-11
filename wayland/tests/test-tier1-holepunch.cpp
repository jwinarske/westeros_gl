// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// Tier 1 hole punch: a video dmabuf is routed to a wl_subsurface below the
// composite toplevel, with the GL pass punching an alpha-0 hole. Also exercises
// explicit sync on the video surface when the host offers the syncobj manager.
// Verified synthetically -- frames present with no protocol error. Skips without
// a host compositor.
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

  harness::Egl e;
  CHECK(harness::EglSetup(nw, e), "EGL context for the composite");

  harness::Dmabuf video;
  if (!harness::DmabufAlloc(video, 320, 240, 0x00FF0000)) {
    std::fprintf(stderr, "SKIP: no render node / dmabuf\n");
    WstGLTerm(c);
    return WSTGL_TEST_SKIP;
  }

  const int kFrames = 60;
  for (int i = 0; i < kFrames; ++i) {
    CHECK(WstGLSetVideoSurface(c, video.bo, 160, 120, 320, 240, video.format,
                               video.modifier, 1, &video.fd, &video.offset,
                               &video.stride),
          "WstGLSetVideoSurface bridged + placed the video below");
    // Composite: opaque blue with an alpha-0 hole over the video rect.
    glViewport(0, 0, 640, 480);
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    glScissor(160, 120, 320, 240);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    eglSwapBuffers(e.dpy, e.surf);
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  const long presented = harness::StatPresented(c);
  std::printf("tier1: %d frames with a video subsurface, %ld presented\n",
              kFrames, presented);
  CHECK(presented > 0, "composite-with-hole + video subsurface presented");

  WstGLHideVideoSurface(c);
  WstGLReleaseBridgedBuffer(c, video.bo);
  harness::DmabufFree(video);
  harness::EglTeardown(e);
  WstGLDestroyNativeWindow(c, nw);
  WstGLTerm(c);
  return 0;
}
