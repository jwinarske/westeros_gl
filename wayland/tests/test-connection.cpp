// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// Connection core + xdg lifecycle: connect to the host, map a toplevel, tear it
// down cleanly. Skips without a host compositor.
#include "harness.hpp"

#include <thread>
#include <chrono>

int main() {
  WstGLCtx* c = WstGLInit();
  if (!c) {
    std::fprintf(stderr, "SKIP: no host compositor\n");
    return WSTGL_TEST_SKIP;
  }
  void* nw = WstGLCreateNativeWindow(c, 0, 0, 640, 480);
  CHECK(nw != nullptr, "WstGLCreateNativeWindow mapped a toplevel");
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  WstGLDestroyNativeWindow(c, nw);
  WstGLTerm(c);
  std::printf("connection: mapped and tore down an xdg_toplevel\n");
  return 0;
}
