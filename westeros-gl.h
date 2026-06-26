// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
// clang-format off
/*
 * westeros-gl.h
 *
 * Reconstructed public contract for the Westeros graphics/KMS backend
 * (libwesteros_gl.so).
 *
 * This header is NOT shipped with the rdkcentral/westeros sources -- it is the
 * boundary between the Westeros GL renderer / sample compositor and the
 * SoC-specific "westeros-gl" backend (a.k.a. westeros-soc-drm). It has been
 * reconstructed from every WstGL* call site in:
 *
 *     westeros-render-gl.cpp     WstGLInit, WstGLTerm,
 *                                WstGLCreateNativeWindow, WstGLDestroyNativeWindow,
 *                                WstGLGetNativePixmap, WstGLGetNativePixmapDimensions,
 *                                WstGLGetEGLNativePixmap, WstGLReleaseNativePixmap
 *     westeros-render-embedded.cpp   (same set)
 *     westeros-main.cpp          WstGLInit, WstGLTerm,
 *                                WstGLCreateNativeWindow, WstGLDestroyNativeWindow
 *     test/test-render.cpp       (same set)
 *
 * Observed usage that fixes the signatures:
 *   - glCtx is declared `WstGLCtx *`                          (opaque handle)
 *   - nativeWindow is `void *`, later cast to EGLNativeWindowType and handed to
 *     eglCreateWindowSurface  -> for a GBM/KMS backend this MUST be a
 *     `struct gbm_surface *`.
 *   - nativePixmap is `void *` (surface->nativePixmap), filled by
 *     WstGLGetNativePixmap(ctx, deviceBuffer, &nativePixmap).
 *   - WstGLGetEGLNativePixmap returns a value cast to EGLNativePixmapType.
 *   - dimensions come back through `int *` out-params.
 *   - CreateNativeWindow's x,y,width,height are all `int`.
 *
 * The API is declared extern "C": libwesteros_gl is consumed both by direct
 * link (-lwesteros_gl) and as an LD_PRELOAD shim, so the symbols must be
 * unmangled C.
 */
// clang-format on
#ifndef WESTEROS_GL_H_
#define WESTEROS_GL_H_

#ifndef __cplusplus
#include <stdbool.h>  // C consumers need bool; built-in under C++
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque backend context (one per display device). */
typedef struct WstGLCtxImpl WstGLCtx;

/*
 * Lifecycle. WstGLInit opens the DRM device, sets up the GBM/EGL platform, and
 * picks a connector/CRTC/mode; it honors WESTEROS_DRM_CARD (default
 * /dev/dri/card0, must be a /dev/dri/<node>) and WESTEROS_GL_MODE (optional,
 * e.g. "1920x1080" or "1080p"). WstGLTerm releases everything WstGLInit
 * acquired.
 *
 * Ordering contract:
 *   - Call WstGLInit BEFORE the renderer's eglGetDisplay(EGL_DEFAULT_DISPLAY):
 *     the interposer only redirects to our gbm device once a context exists.
 *   - Call WstGLTerm AFTER EGL teardown (eglDestroySurface/Context/Terminate):
 *     it destroys the gbm surfaces that the renderer's EGLSurfaces wrap.
 *   - WstGLInit/WstGLTerm are not safe to run concurrently with rendering or
 *     WstGL*NativeWindow calls on the same context.
 */
WstGLCtx* WstGLInit(void);
void WstGLTerm(WstGLCtx* ctx);

/*
 * Native window = the scanout surface the GL renderer draws into.
 *   Returns an opaque handle that Westeros casts to EGLNativeWindowType and
 *   passes to eglCreateWindowSurface. For the DRM/GBM backend this is a
 *   `struct gbm_surface *` sized to (width x height); the very first
 *   eglSwapBuffers on it triggers the KMS modeset, subsequent swaps page-flip.
 *   x/y are accepted for API compatibility (full-screen scanout ignores them).
 */
void* WstGLCreateNativeWindow(WstGLCtx* ctx,
                              int x,
                              int y,
                              int width,
                              int height);
void WstGLDestroyNativeWindow(WstGLCtx* ctx, void* nativeWindow);

/*
 * Native pixmap path -- zero-copy import of a SoC device buffer (decoded video
 * frame, simplebuffer) as an EGLImage/texture source. Only exercised by the
 * wl_vpc / simplebuffer video path. A graphics-only backend may return
 * false / 0 (no hardware video); the renderer then falls back.
 *
 * WstGLGetNativePixmap wraps `nativeBuffer` as a pixmap (out via *nativePixmap;
 * true on success). WstGLGetNativePixmapDimensions queries its size.
 * WstGLGetEGLNativePixmap returns the EGLNativePixmapType for eglCreateImage.
 * WstGLReleaseNativePixmap releases a pixmap from WstGLGetNativePixmap.
 */
bool WstGLGetNativePixmap(WstGLCtx* ctx,
                          void* nativeBuffer,
                          void** nativePixmap);
void WstGLGetNativePixmapDimensions(WstGLCtx* ctx,
                                    void* nativePixmap,
                                    int* width,
                                    int* height);
void* WstGLGetEGLNativePixmap(WstGLCtx* ctx, void* nativePixmap);
void WstGLReleaseNativePixmap(WstGLCtx* ctx, void* nativePixmap);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif /* WESTEROS_GL_H_ */
