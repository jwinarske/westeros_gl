// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// wstgl-wayland.h -- small C extension to the WstGL contract for the
// Wayland-nested backend. Adds seat-callback wiring for input injection, tier
// control, tiered passthrough, resize, and a stats query on top of
// westeros-gl.h.
#ifndef WSTGL_WAYLAND_H_
#define WSTGL_WAYLAND_H_

#include "westeros-gl.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// --- Tier control (WSTGL_TIER_MAX) -----------------------------------------
// 0 = composite only, 1 = +hole punch, 2 = +fullscreen bypass.
void WstGLSetTierMax(WstGLCtx* ctx, int tierMax);

// --- Shutdown notification -------------------------------------------------
// The callback fires once when the nested session should end: the parent closed
// the toplevel, the parent connection dropped, or the parent raised a protocol
// error. It runs on the provider's dispatch thread and MUST NOT call WstGLTerm
// (which joins that thread); it should only signal the runner's main loop.
typedef void (*WstGLShutdownCallback)(void* userData);
void WstGLSetShutdownCallback(WstGLCtx* ctx,
                              WstGLShutdownCallback cb,
                              void* userData);

// Why the session ended, for the supervisor exit-code contract. Process-scoped
// and readable after the compositor is torn down; the runner maps it to
// an exit code (xdg close / signal -> 0, EOF -> 69, protocol error -> 75).
typedef enum {
  WSTGL_SHUTDOWN_NONE = 0,           // still running, or ended by a signal
  WSTGL_SHUTDOWN_XDG_CLOSE = 1,      // parent closed the toplevel
  WSTGL_SHUTDOWN_PARENT_EOF = 2,     // parent connection closed
  WSTGL_SHUTDOWN_PROTOCOL_ERROR = 3  // parent raised a protocol error
} WstGLShutdownReason;
WstGLShutdownReason WstGLGetShutdownReason(WstGLCtx* ctx);

// --- Stats (SIGUSR2 JSON dump) ---------------------------------------------
// Fills a caller-owned buffer with a JSON stats snapshot (tier residency,
// bridge table, fd counters, frame times); returns the number of bytes needed.
int WstGLGetStatsJson(WstGLCtx* ctx, char* buf, int bufLen);

// --- dmabuf negotiation seeding --------------------------------------------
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

// A borrowed view of the FormatTable, valid until released. The table is
// computed on first use (requires the renderer's EGLDisplay to be initialized)
// and recomputed when the parent's feedback changes; it may be rebuilt on
// another thread, so a caller must hold a handle for as long as it reads
// *formats -- the handle pins that snapshot so a concurrent rebuild cannot free
// it.
typedef struct WstGLDmabufFormatsImpl* WstGLDmabufFormatsHandle;

// Acquire the current FormatTable. Sets *formats/*count to the snapshot and
// returns an opaque handle that keeps it alive; the pointers stay valid until
// WstGLReleaseDmabufFormats(handle). Returns NULL (with *count 0) if the backend
// has no dmabuf support or the table is not ready yet.
WstGLDmabufFormatsHandle WstGLAcquireDmabufFormats(
    WstGLCtx* ctx, const WstGLDmabufFormat** formats, int* count);

// Release a handle from WstGLAcquireDmabufFormats. Safe to call with NULL.
void WstGLReleaseDmabufFormats(WstGLDmabufFormatsHandle handle);

// The parent's main render device (a dev_t) from dmabuf feedback, or 0 if the
// parent reported none (e.g. no linux-dmabuf v4 feedback).
uint64_t WstGLGetDmabufMainDevice(WstGLCtx* ctx);

// --- Tier 2 passthrough ----------------------------------------------------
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

// Release chaining: fills `keys` (up to `maxKeys`) with the client
// buffer keys whose bridged parent buffer the parent has released and that are
// no longer the attached frame, and returns the count. The renderer module polls
// this on its own thread and sends wl_buffer.release to those clients -- so a
// passed-through buffer is not reused until the parent is done reading it.
int WstGLDrainReleasedBuffers(WstGLCtx* ctx, void** keys, int maxKeys);

// --- Tier 1 hole punch -----------------------------------------------------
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

// --- Input forwarding ------------------------------------------------------
// The provider mirrors the parent wl_seat (keyboard + pointer) and queues the
// events; the runner drains them on its own thread and injects them into the
// compositor (WstCompositorKeyEvent / WstCompositorPointer*). Draining rather
// than a callback keeps injection off the provider's dispatch thread, where a
// WstCompositor* call could deadlock a concurrent reconfigure.
typedef enum {
  WSTGL_INPUT_KEY = 1,         // a = keyCode (evdev), b = keyState, c = modifiers
  WSTGL_INPUT_POINTER_ENTER,   // a, b = x, y (output pixels)
  WSTGL_INPUT_POINTER_LEAVE,
  WSTGL_INPUT_POINTER_MOTION,  // a, b = x, y
  WSTGL_INPUT_POINTER_BUTTON   // a = button (evdev), b = buttonState
} WstGLInputType;

// One queued input event. Field meanings depend on `type` (see above). The
// keyState, buttonState, and modifiers values already use the Westeros enums
// (WstKeyboard_keyState, WstPointer_buttonState, WstKeyboard_modifiers), so the
// runner forwards them to WstCompositor{Key,Pointer*}Event verbatim.
typedef struct {
  int type;  // WstGLInputType
  int a;
  int b;
  int c;
} WstGLInputEvent;

// Drain up to maxEvents queued parent-seat input events (oldest first) into
// events[], and return the count. Poll it from the runner's main loop alongside
// WstGLGetPendingResize.
int WstGLDrainInput(WstGLCtx* ctx, WstGLInputEvent* events, int maxEvents);

// A touch point in a drained frame. `flags` is a bitmask of WSTGL_TOUCH_*; the
// coordinates are output pixels.
enum {
  WSTGL_TOUCH_STARTING = 1,  // touch-down this frame
  WSTGL_TOUCH_MOVED = 2,     // moved this frame
  WSTGL_TOUCH_STOPPING = 4   // touch-up this frame
};
typedef struct {
  int id;
  int x;
  int y;
  int flags;
} WstGLTouchPoint;

// Drain the next queued touch frame into points[] (up to maxPoints) and return
// the number of points in it, or -1 when no frame is pending. Each queued frame
// is one wl_touch frame's delta (each point tagged starting/moved/stopping); the
// runner turns it into a WstTouchSet and calls WstCompositorTouchEvent. Poll it
// in a loop alongside WstGLDrainInput until it returns -1.
int WstGLDrainTouchFrame(WstGLCtx* ctx, WstGLTouchPoint* points, int maxPoints);

// --- Resize ----------------------------------------------------------------
// When the toplevel is resizable (WSTGL_RESIZABLE=1) the parent may request a
// new size via xdg_toplevel.configure. If one is pending, fills *width/*height
// with it, clears the pending flag, and returns true; the runner then drives
// WstCompositorResolutionChange. Returns false when no resize is pending. Poll
// it from the runner's main loop (the configure arrives on the dispatch thread).
bool WstGLGetPendingResize(WstGLCtx* ctx, int* width, int* height);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif /* WSTGL_WAYLAND_H_ */
