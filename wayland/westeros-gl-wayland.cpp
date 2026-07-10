// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// Wayland-nested WstGL provider (D1) -- Phase 0/1 scaffolding.
//
// Implements the westeros-gl.h C ABI against a *parent* Wayland session instead
// of DRM/KMS: WstGLCreateNativeWindow maps an xdg_toplevel and returns a
// wl_egl_window; the EGL shadow symbols redirect eglGetDisplay onto the parent
// wl_display (plan.md sections 3.1-3.4). These bodies are stubs; real behavior
// lands in Phase 1 (gate G-P1).
#include "westeros-gl.h"

extern "C" {

WstGLCtx* WstGLInit(void) { return nullptr; }
void WstGLTerm(WstGLCtx*) {}

void* WstGLCreateNativeWindow(WstGLCtx*, int, int, int, int) { return nullptr; }
void WstGLDestroyNativeWindow(WstGLCtx*, void*) {}

// Pixmap path is not supported on the Wayland backend (N3); render-gl callers
// tolerate false/0 and fall back (verified by T-U04).
bool WstGLGetNativePixmap(WstGLCtx*, void*, void**) { return false; }
void WstGLGetNativePixmapDimensions(WstGLCtx*, void*, int*, int*) {}
void* WstGLGetEGLNativePixmap(WstGLCtx*, void*) { return nullptr; }
void WstGLReleaseNativePixmap(WstGLCtx*, void*) {}

}  // extern "C"
