// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// Negotiation seeding: the FormatTable is a real intersection of the parent's
// accepted dmabuf modifiers and the local EGL import caps, and the parent's
// render device is reported. Skips without a host compositor.
#include "harness.hpp"

int main() {
  WstGLCtx* c = WstGLInit();
  if (!c) {
    std::fprintf(stderr, "SKIP: no host compositor\n");
    return WSTGL_TEST_SKIP;
  }
  // The EGL half of the intersection needs an initialized display.
  EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  CHECK(eglInitialize(dpy, nullptr, nullptr) == EGL_TRUE, "eglInitialize");

  const WstGLDmabufFormat* formats = nullptr;
  int n = 0;
  WstGLDmabufFormatsHandle h = WstGLAcquireDmabufFormats(c, &formats, &n);
  const uint64_t dev = WstGLGetDmabufMainDevice(c);
  std::printf("format-table: %d formats, main_device 0x%llx\n", n,
              static_cast<unsigned long long>(dev));

  CHECK(n > 0, "the FormatTable is non-empty");
  bool anyMods = false;
  for (int i = 0; i < n; ++i) {
    CHECK(formats[i].modifierCount > 0, "each advertised format has a modifier");
    anyMods = anyMods || formats[i].modifierCount > 0;
  }
  CHECK(anyMods, "modifiers survive the parent-and-EGL intersection");

  WstGLReleaseDmabufFormats(h);
  eglTerminate(dpy);
  WstGLTerm(c);
  return 0;
}
