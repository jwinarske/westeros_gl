// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// End-to-end GL: obtain the display through the eglGetDisplay interposer, create
// a window surface on the wl_egl_window, and render frames into the nested
// toplevel. Also checks frame pacing -- rendering flat out is capped near the
// host refresh, not unbounded. Skips without a host compositor.
#include "harness.hpp"

#include <chrono>

int main() {
  WstGLCtx* c = WstGLInit();
  if (!c) {
    std::fprintf(stderr, "SKIP: no host compositor\n");
    return WSTGL_TEST_SKIP;
  }
  void* nw = WstGLCreateNativeWindow(c, 0, 0, 640, 480);
  CHECK(nw != nullptr, "native window mapped");

  harness::Egl e;
  CHECK(harness::EglSetup(nw, e), "EGL context on the interposed display");
  CHECK(e.dpy != EGL_NO_DISPLAY, "eglGetDisplay was interposed");

  eglSwapInterval(e.dpy, 1);  // interposer forces 0; pacing is the provider's

  const auto t0 = std::chrono::steady_clock::now();
  int frames = 0;
  while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
             .count() < 1.0) {
    const float t = (frames % 60) / 60.0f;
    glClearColor(t, 0.3f, 1.0f - t, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    CHECK(eglSwapBuffers(e.dpy, e.surf) == EGL_TRUE, "eglSwapBuffers");
    ++frames;
  }
  const double secs =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count();
  const double fps = frames / secs;
  std::printf("egl-render: %d frames in %.2fs = %.0f fps (paced)\n", frames,
              secs, fps);
  // Frame-callback pacing caps output near the display refresh; without it a
  // flat-out loop would exceed any real panel by a wide margin.
  CHECK(fps < 1000.0, "frame pacing caps the render rate");

  harness::EglTeardown(e);
  WstGLDestroyNativeWindow(c, nw);
  WstGLTerm(c);
  return 0;
}
