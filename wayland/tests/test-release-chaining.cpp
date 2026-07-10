// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// Tier 2 buffer release chaining (plan 3.5): a passed-through buffer's client
// key is not released until the parent releases the bridged buffer and it is no
// longer the attached frame. Attach A then B; the parent releases A, so A drains
// as released while B (still attached) is held. Skips without a host.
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
  void* nw = WstGLCreateNativeWindow(c, 0, 0, 320, 240);
  CHECK(nw != nullptr, "native window mapped");

  harness::Dmabuf a, b;
  if (!harness::DmabufAlloc(a, 320, 240, 0x00FF0000) ||
      !harness::DmabufAlloc(b, 320, 240, 0x0000FF00)) {
    std::fprintf(stderr, "SKIP: no render node / dmabuf\n");
    WstGLTerm(c);
    return WSTGL_TEST_SKIP;
  }

  // Attach A, then B -- committing B makes the parent release A.
  CHECK(WstGLPassthroughDmabuf(c, a.bo, a.format, a.modifier, 320, 240, 1, &a.fd,
                               &a.offset, &a.stride),
        "passthrough A");
  eglSwapBuffers(dpy, EGL_NO_SURFACE);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(WstGLPassthroughDmabuf(c, b.bo, b.format, b.modifier, 320, 240, 1, &b.fd,
                               &b.offset, &b.stride),
        "passthrough B");
  eglSwapBuffers(dpy, EGL_NO_SURFACE);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));  // A's release

  void* keys[8];
  const int n = WstGLDrainReleasedBuffers(c, keys, 8);
  bool sawA = false, sawB = false;
  for (int i = 0; i < n; ++i) {
    sawA = sawA || keys[i] == a.bo;
    sawB = sawB || keys[i] == b.bo;
  }
  std::printf("release-chaining: drained %d; A released=%d, B held=%d\n", n, sawA,
              !sawB);
  CHECK(sawA, "the parent-released buffer A drains for client release");
  CHECK(!sawB, "the attached buffer B is held, not released");

  WstGLReleaseBridgedBuffer(c, a.bo);
  WstGLReleaseBridgedBuffer(c, b.bo);
  harness::DmabufFree(a);
  harness::DmabufFree(b);
  eglTerminate(dpy);
  WstGLDestroyNativeWindow(c, nw);
  WstGLTerm(c);
  return 0;
}
