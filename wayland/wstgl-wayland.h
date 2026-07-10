// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// wstgl-wayland.h -- small C extension to the WstGL contract for the
// Wayland-nested backend (D3). Adds seat-callback wiring for input injection,
// tier control, and a stats query on top of westeros-gl.h (plan.md sections
// 3.8-3.10). The signatures below are a Phase 0 skeleton and WILL change.
#ifndef WSTGL_WAYLAND_H_
#define WSTGL_WAYLAND_H_

#include "westeros-gl.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// --- Tier control (WSTGL_TIER_MAX, plan.md 3.6/3.10) -------------------------
// 0 = composite only, 1 = +hole punch, 2 = +fullscreen bypass.
void WstGLSetTierMax(WstGLCtx* ctx, int tierMax);

// --- Shutdown notification (xdg_toplevel.close, plan.md 3.3) -----------------
typedef void (*WstGLShutdownCallback)(void* userData);
void WstGLSetShutdownCallback(WstGLCtx* ctx,
                              WstGLShutdownCallback cb,
                              void* userData);

// --- Stats (SIGUSR2 JSON dump, plan.md 3.10) --------------------------------
// Fills a caller-owned buffer with a JSON stats snapshot (tier residency,
// bridge table, fd counters, frame times); returns the number of bytes needed.
int WstGLGetStatsJson(WstGLCtx* ctx, char* buf, int bufLen);

// --- dmabuf negotiation seeding (plan.md 3.7) -------------------------------
// A dmabuf format and the modifiers a nested client should allocate with so its
// buffers are EGL-importable here and, where possible, scanout-eligible on the
// parent. Seeded from intersection(parent dmabuf scanout tranche, local EGL
// import caps); scanout-eligible modifiers are ordered first.
typedef struct {
  uint32_t format;            // DRM fourcc
  const uint64_t* modifiers;  // scanout-first; owned by the context
  int modifierCount;
  int scanout;                // 1 if any modifier is scanout-eligible upstream
} WstGLDmabufFormat;

// Fills *formats with the context-owned FormatTable and returns its length.
// Computed on first call (requires the renderer's EGLDisplay to be initialized)
// and cached until WstGLTerm. Returns 0 if the backend has no dmabuf support.
int WstGLGetDmabufFormats(WstGLCtx* ctx, const WstGLDmabufFormat** formats);

// The parent's main render device (a dev_t) from dmabuf feedback, or 0 if the
// parent reported none (e.g. no linux-dmabuf v4 feedback).
uint64_t WstGLGetDmabufMainDevice(WstGLCtx* ctx);

// --- Tier 2 passthrough (plan.md 3.5/3.6) -----------------------------------
// Bridge a client dmabuf to a parent wl_buffer (BufferBridge, cached by `key`)
// and make it the pending passthrough frame: the next eglSwapBuffers attaches it
// straight to the toplevel and skips the GL composite. The plane fds are dup'd,
// so the caller keeps ownership of its own fds. Returns true if the buffer was
// bridged and queued. Call once per frame the classifier promotes to Tier 2.
bool WstGLPassthroughDmabuf(WstGLCtx* ctx, void* key, uint32_t format,
                            uint64_t modifier, int width, int height,
                            int planeCount, const int* fds,
                            const uint32_t* offsets, const uint32_t* strides);

// Drop a bridged buffer and destroy its parent wl_buffer (client buffer
// destroyed). Safe to call for an unknown key.
void WstGLReleaseBridgedBuffer(WstGLCtx* ctx, void* key);

// --- Tier 1 hole punch (plan.md 3.6) ----------------------------------------
// Route a wl_vpc-style video dmabuf to a wl_subsurface placed below the
// composite toplevel, positioned and scaled to the (x, y, width, height) rect.
// The composite GL pass must render an alpha-0 hole at the same rect so the
// video shows through. The subsurface placement takes effect on the toplevel's
// next commit (the next eglSwapBuffers). Plane fds are dup'd. Returns true if
// the video buffer was bridged and attached.
bool WstGLSetVideoSurface(WstGLCtx* ctx, void* key, int x, int y, int width,
                          int height, uint32_t format, uint64_t modifier,
                          int planeCount, const int* fds,
                          const uint32_t* offsets, const uint32_t* strides);

// Hide the video subsurface (detach its buffer). The hole may be filled by the
// composite again. Takes effect on the toplevel's next commit.
void WstGLHideVideoSurface(WstGLCtx* ctx);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif /* WSTGL_WAYLAND_H_ */
