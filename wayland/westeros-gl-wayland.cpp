// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
// clang-format off
/*
 * westeros-gl-wayland.cpp
 *
 * A pure-Wayland implementation of the Westeros graphics backend
 * (libwesteros_gl.so). Instead of taking DRM master and scanning out through
 * KMS, this provider runs the Westeros compositor as an ordinary Wayland client
 * -- an xdg_toplevel -- inside a host session (Mutter / KWin / Sway).
 *
 * ============================================================================
 * CONNECTION OWNERSHIP
 * ============================================================================
 * The provider owns exactly one connection to the parent compositor, opened in
 * WstGLInit and closed in WstGLTerm. Everything the provider drives lives on a
 * PRIVATE wl_event_queue: the registry is created through a proxy wrapper whose
 * queue is the private queue, so the registry and every global bound from it
 * inherit that queue. Mesa's wayland-egl platform (used later by the EGL
 * interposers) runs on its own internal queue, so provider dispatch and
 * eglSwapBuffers never contend on the default queue.
 *
 * A dedicated thread ("wstgl-parent") services the private queue with the
 * multi-thread-safe prepare_read / read_events pattern, woken for shutdown by
 * an eventfd. It is joined before the display is disconnected.
 *
 * This translation unit implements the connection core (connect, registry,
 * private queue, global binding, dispatch thread) and the xdg_toplevel
 * lifecycle: WstGLCreateNativeWindow maps a fixed-size xdg_toplevel, blocks on
 * the first configure, and returns a wl_egl_window for the renderer to draw
 * into. The EGL shadow symbols and frame pacing arrive in later work; the
 * pixmap entry points are unsupported.
 *
 * Parent socket selection: WSTGL_PARENT_DISPLAY overrides WAYLAND_DISPLAY.
 *
 * Build: see meson.build (-Dprovider=wayland). Needs wayland-client,
 * wayland-egl, EGL, and the wcs-generated client protocol bindings.
 */
// clang-format on

#include "westeros-gl.h"
#include "wstgl-wayland.h"  // WstGLShutdownCallback + Wayland-backend extensions
#include "input_modifiers.hpp"  // wstgl::modifiersAfterKey
#include "touch_tracker.hpp"    // wstgl::TouchTracker

// wcs-generated client protocol bindings (interface traits + versions).
#include "wayland_client.hpp"
#include "xdg_shell_client.hpp"
#include "xdg_decoration_client.hpp"
#include "viewporter_client.hpp"
#include "fractional_scale_client.hpp"
#include "linux_dmabuf_client.hpp"
#include "presentation_time_client.hpp"
#include "linux_drm_syncobj_client.hpp"

#include <wl/display.hpp>
#include <wl/registry.hpp>

extern "C" {
#include <wayland-client-core.h>
#include <wayland-egl.h>
}

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <xf86drm.h>

extern "C" {
#include <linux/dma-buf.h>
}

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <poll.h>
#include <unistd.h>

#include <map>
#include <set>
#include <vector>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cinttypes>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

namespace {

// wcs emits each protocol's traits into its own <protocol>::client namespace;
// pull in the interface traits this provider binds. The *_INTERFACE_VERSION
// macros are plain #defines and need no using-declaration.
using wayland::client::wl_buffer_traits;
using wayland::client::wl_callback_traits;
using wayland::client::wl_compositor_traits;
using wayland::client::wl_seat_traits;
using wayland::client::wl_keyboard_traits;
using wayland::client::wl_pointer_traits;
using wayland::client::wl_touch_traits;
using wayland::client::wl_subcompositor_traits;
using wayland::client::wl_subsurface_traits;
using wayland::client::wl_surface_traits;
using linux_dmabuf_v1::client::zwp_linux_buffer_params_v1_traits;
using xdg_shell::client::xdg_surface_traits;
using xdg_shell::client::xdg_toplevel_traits;
using xdg_shell::client::xdg_wm_base_traits;
using linux_dmabuf_v1::client::zwp_linux_dmabuf_v1_traits;
using viewporter::client::wp_viewporter_traits;
using viewporter::client::wp_viewport_traits;
using fractional_scale_v1::client::wp_fractional_scale_manager_v1_traits;
using fractional_scale_v1::client::wp_fractional_scale_v1_traits;
using xdg_decoration_unstable_v1::client::zxdg_decoration_manager_v1_traits;
using xdg_decoration_unstable_v1::client::zxdg_toplevel_decoration_v1_traits;
using presentation_time::client::wp_presentation_traits;
using presentation_time::client::wp_presentation_feedback_traits;
using linux_dmabuf_v1::client::zwp_linux_dmabuf_feedback_v1_traits;
using linux_drm_syncobj_v1::client::wp_linux_drm_syncobj_manager_v1_traits;
using linux_drm_syncobj_v1::client::wp_linux_drm_syncobj_surface_v1_traits;
using linux_drm_syncobj_v1::client::wp_linux_drm_syncobj_timeline_v1_traits;

// Logging gated by WESTEROS_GL_DEBUG (integer level), matching the DRM
// provider's convention so both backends share one debug switch. Read once and
// cached -- this is expanded on hot paths and must not hit getenv per frame.
int logLevel() {
  static const int lvl = [] {
    const char* e = getenv("WESTEROS_GL_DEBUG");
    return e ? atoi(e) : 0;
  }();
  return lvl;
}

#define WGL_LOG(lvl, ...)                              \
  do {                                                 \
    if (logLevel() >= (lvl)) {                         \
      fprintf(stderr, "westeros-gl(wl): " __VA_ARGS__); \
      fprintf(stderr, "\n");                           \
    }                                                  \
  } while (0)

#define WGL_ERR(...)                                        \
  do {                                                      \
    fprintf(stderr, "westeros-gl(wl): ERROR: " __VA_ARGS__); \
    fprintf(stderr, "\n");                                  \
  } while (0)

// A global bound from the parent registry: the raw proxy (on the private
// queue), plus the registry name and negotiated version. Later work wraps the
// proxy in a typed wcs proxy; the core only needs binding + presence.
struct BoundGlobal {
  wl_proxy* proxy = nullptr;
  uint32_t name = 0;
  uint32_t version = 0;
  explicit operator bool() const noexcept { return proxy != nullptr; }
};

// Frame-pacing and presentation-timing counters. Accumulated across the context
// lifetime; all fields are atomic so the render thread (swap path) and the
// dispatch thread (frame-callback / presentation-feedback events) update them
// without a lock. Latency is commit -> turn-to-light on the presentation clock.
struct PaceStats {
  std::atomic<uint64_t> frames{0};        // eglSwapBuffers calls (composite frames)
  std::atomic<uint64_t> tier2{0};         // frames served by direct dmabuf attach
  std::atomic<uint64_t> paceWaits{0};     // swaps that had to wait for a callback
  std::atomic<uint64_t> paceTimeouts{0};  // waits that hit the occlusion timeout
  std::atomic<uint64_t> presented{0};     // frames the parent turned to light
  std::atomic<uint64_t> discarded{0};     // frames the parent never showed
  std::atomic<uint64_t> latencySumNs{0};  // sum of commit->present latencies
  std::atomic<uint64_t> latencyLastNs{0};
  std::atomic<uint64_t> latencyMaxNs{0};
  std::atomic<uint32_t> refreshNs{0};     // last reported refresh interval
};

// Parent dmabuf feedback (linux-dmabuf v4+): the format/modifier pairs the
// parent accepts, split by whether the tranche carried the scanout flag, plus
// the main render device. Written on the dispatch thread (or the init
// roundtrip); read under feedbackMutex.
struct DmabufFeedback {
  std::vector<std::pair<uint32_t, uint64_t>> table;  // from the format_table fd
  uint64_t mainDevice = 0;
  std::map<uint32_t, std::set<uint64_t>> all;      // any tranche
  std::map<uint32_t, std::set<uint64_t>> scanout;  // scanout-flagged tranches
  std::vector<std::pair<uint32_t, uint64_t>> curTranche;  // tranche being parsed
  uint32_t curFlags = 0;
  bool done = false;
};

// An immutable, self-contained snapshot of the seeded FormatTable. `formats`
// holds the public records; each record's `modifiers` pointer aims into the
// matching `mods` entry, which lives in the same snapshot -- so the whole thing
// travels by shared_ptr and a reader holding one keeps the modifier arrays alive.
struct FormatSnapshot {
  std::vector<WstGLDmabufFormat> formats;
  std::vector<std::vector<uint64_t>> mods;
};

// Per-toplevel state; defined fully below. Held by pointer on the context.
struct NativeWindow;

}  // namespace

// Defined at global scope to match the `struct WstGLCtxImpl` forward declaration
// in westeros-gl.h (WstGLCtx is a typedef of it).
struct WstGLCtxImpl {
  wl::DisplayHandle display;          // parent connection (disconnect is last)
  wl_event_queue* queue = nullptr;    // private queue for all provider proxies
  wl::CRegistry registry;

  // Globals the nested compositor needs. compositor + xdgWmBase are required;
  // the rest are optional and drive later tiers / decoration.
  BoundGlobal compositor;
  BoundGlobal xdgWmBase;
  BoundGlobal seat;
  BoundGlobal dmabuf;
  BoundGlobal viewporter;
  BoundGlobal subcompositor;  // wl_subcompositor (Tier 1 video subsurface)
  BoundGlobal decoration;
  BoundGlobal presentation;  // wp_presentation (optional)
  BoundGlobal drmSyncobj;    // wp_linux_drm_syncobj_manager_v1 (explicit sync, optional)
  BoundGlobal fractionalScaleMgr;  // wp_fractional_scale_manager_v1 (HiDPI, optional)

  // The parent's EGLDisplay, resolved lazily by the eglGetDisplay interposer.
  EGLDisplay eglDisplay = EGL_NO_DISPLAY;

  // Presentation clock reported by wp_presentation (CLOCK_MONOTONIC until the
  // clock_id event arrives). Read on the swap path when stamping commit time.
  std::atomic<int> presentationClock{CLOCK_MONOTONIC};

  // Frame timeout (occlusion heartbeat), from WSTGL_FRAME_TIMEOUT_MS.
  int frameTimeoutMs = 150;

  // Pending resize from an xdg_toplevel.configure (resizable toplevels) or a
  // fractional-scale change. Set on the dispatch thread, polled by the runner
  // via WstGLGetPendingResize.
  std::atomic<int> pendingResizeW{0};
  std::atomic<int> pendingResizeH{0};
  std::atomic<bool> resizePending{false};

  // Fractional scale (A5): the toplevel's logical size and the parent's
  // preferred scale (in 120ths). On a scale change the compositor is resized to
  // the physical size (logical * scale / 120) and a wp_viewport presents it back
  // at the logical size, so content is crisp on a HiDPI output. All on the
  // dispatch thread / runner poll; no window pointer needed.
  std::atomic<int> logicalW{0};
  std::atomic<int> logicalH{0};
  std::atomic<uint32_t> preferredScale120{120};

  PaceStats stats;

  // dmabuf negotiation seeding: the parent's default feedback and
  // the FormatTable derived from it (computed once, after the EGLDisplay is up).
  wl_proxy* dmabufFeedback = nullptr;
  DmabufFeedback feedback;
  std::mutex feedbackMutex;
  // The FormatTable is published as an immutable snapshot behind a shared_ptr:
  // queries (client thread) and scanout checks (render thread) both read it
  // while the dispatch thread may trigger a rebuild. A rebuild swaps in a new
  // snapshot under formatMutex; readers that hold a shared_ptr keep their
  // snapshot alive, so no reader ever observes a freed table.
  std::shared_ptr<const FormatSnapshot> formatSnapshot;
  std::mutex formatMutex;
  // Rebuilt on first query and whenever feedback changes (per-surface feedback,
  // hotplug re-issue). Set from the dispatch thread; consumed on the query path.
  std::atomic<bool> formatTableDirty{true};

  // BufferBridge: client dmabuf key -> cached parent wl_buffer, and
  // the reverse for the parent's wl_buffer.release event. Release chaining holds
  // the client buffer until the parent releases the bridged one and it is no
  // longer the attached frame; released keys queue for the renderer module to
  // drain and hand back to its clients. Guarded by bridgeMutex.
  std::map<void*, wl_proxy*> bridgeCache;
  std::map<wl_proxy*, void*> parentToKey;
  std::vector<void*> releasedKeys;
  void* lastAttachedKey = nullptr;
  // The parent's wl_buffer.release is one-shot, so a release that arrives while
  // its key is still the attached frame cannot be dropped -- it is remembered
  // here and moved to releasedKeys once the key stops being lastAttachedKey.
  std::set<void*> deferredReleaseKeys;
  std::mutex bridgeMutex;

  // Explicit sync: a render node and two drm syncobj timelines
  // (acquire = client writes done, release = parent read done), created lazily
  // when wp_linux_drm_syncobj_manager_v1 is present. Render-thread only.
  int drmFd = -1;
  uint32_t acquireSyncobj = 0;
  uint32_t releaseSyncobj = 0;
  // Reusable scratch binary syncobjs for sync_file <-> timeline-point marshalling
  // (import and export are sequential on the render thread), so the per-frame
  // path does not create/destroy a kernel object each time.
  uint32_t scratchImport = 0;
  uint32_t scratchExport = 0;
  uint64_t syncPoint = 0;

  // Input forwarding: the dispatch thread mirrors the parent seat's keyboard and
  // pointer into inputQueue; WstGLDrainInput hands the events to the runner,
  // which injects them into the compositor off the dispatch thread. seatKeyboard
  // / seatPointer are the parent seat's devices; seatModifiers is the running
  // WstKeyboard_modifiers bitmask, tracked from key events (dispatch-thread only).
  wl_proxy* seatKeyboard = nullptr;
  wl_proxy* seatPointer = nullptr;
  wl_proxy* seatTouch = nullptr;
  wstgl::ModifierTracker seatModifiers;  // dispatch-thread only
  std::vector<WstGLInputEvent> inputQueue;
  std::mutex inputMutex;

  // Touch: the tracker assembles wl_touch events into per-frame deltas on the
  // dispatch thread; each frame is queued for the runner, which builds a
  // WstTouchSet and injects it. touchTracker is dispatch-thread only; the queue
  // is guarded by touchMutex.
  wstgl::TouchTracker touchTracker;
  std::vector<std::vector<WstGLTouchPoint>> touchFrames;
  std::mutex touchMutex;

  // Dispatch thread servicing `queue`.
  std::thread dispatchThread;
  std::atomic<bool> running{false};
  int wakeFd = -1;                    // eventfd; write wakes the poll to stop

  // Serializes window-proxy teardown against the dispatch thread's event
  // dispatch. The dispatch thread holds it only around dispatch_queue_pending.
  std::mutex dispatchLock;

  // Single nested toplevel. The shared_ptr is (re)assigned only under g_ctxLock;
  // operations copy it under g_ctxLock so an in-flight call keeps the window
  // alive across a concurrent teardown (see NativeWindow::opMutex).
  std::shared_ptr<NativeWindow> window;
};

namespace {

// Single-instance model: the EGL interposers (added in later work) locate the
// context through g_ctx under g_ctxLock. One nested compositor == one context.
WstGLCtxImpl* g_ctx = nullptr;
std::mutex g_ctxLock;

// Process-global shutdown callback (xdg_toplevel.close). Process-scoped rather
// than per-context so the runner can register it before render-gl's WstGLInit
// creates the context. Its own lock keeps the dispatch thread off g_ctxLock,
// which WstGLTerm holds across the thread join.
std::mutex g_shutdownLock;
WstGLShutdownCallback g_shutdownCb = nullptr;
void* g_shutdownData = nullptr;
std::atomic<int> g_shutdownReason{WSTGL_SHUTDOWN_NONE};

// Record why the session is ending and notify the runner exactly once. Safe to
// call from the dispatch thread; the callback must not re-enter WstGLTerm.
void fireShutdown(WstGLShutdownReason reason) {
  int expected = WSTGL_SHUTDOWN_NONE;
  if (!g_shutdownReason.compare_exchange_strong(expected, reason))
    return;  // already firing for an earlier cause
  WstGLShutdownCallback cb = nullptr;
  void* cbData = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_shutdownLock);
    cb = g_shutdownCb;
    cbData = g_shutdownData;
  }
  if (cb)
    cb(cbData);
}

// SIGUSR2 stats dump (WSTGL_STATS_SIGUSR2). The handler only sets a flag and
// nudges the dispatch thread's eventfd (both async-signal-safe); the dispatch
// thread does the actual, non-async-safe formatting.
std::atomic<bool> g_statsRequested{false};
std::atomic<int> g_wakeFd{-1};
bool g_statsHandlerInstalled = false;  // g_ctxLock held on read/write

// ── Native window (xdg_toplevel lifecycle) ──────────────────────────────────
struct NativeWindow {
  WstGLCtxImpl* ctx = nullptr;

  // Serializes render-thread operations on this window (swap, passthrough,
  // video) against teardown. Teardown takes opMutex, sets torndown, then
  // destroys the proxies; an operation takes opMutex and bails if torndown, so
  // it never marshals on a destroyed proxy. Held together with the context's
  // shared_ptr to the window, this makes an in-flight operation safe even if the
  // window is destroyed concurrently. Order: opMutex is taken WITHOUT g_ctxLock
  // held (operations copy the window shared_ptr under g_ctxLock, release it, then
  // take opMutex), so g_ctxLock and opMutex never nest.
  std::mutex opMutex;
  bool torndown = false;

  wl_proxy* surface = nullptr;       // wl_surface
  wl_proxy* xdgSurface = nullptr;    // xdg_surface
  wl_proxy* xdgToplevel = nullptr;   // xdg_toplevel
  wl_proxy* decoration = nullptr;    // zxdg_toplevel_decoration_v1 (optional)
  wl_egl_window* eglWindow = nullptr;
  int width = 0;
  int height = 0;
  bool resizable = false;  // WSTGL_RESIZABLE: honor parent configure sizes
  wl_proxy* surfaceFeedback = nullptr;  // per-surface dmabuf feedback (scanout)
  wl_proxy* fractionalScale = nullptr;  // wp_fractional_scale_v1 (A5)
  wl_proxy* toplevelViewport = nullptr; // wp_viewport: physical buffer -> logical (A5)

  // First-configure handshake: WstGLCreateNativeWindow (render thread) waits;
  // the xdg_surface.configure listener (dispatch thread) acks and signals.
  std::mutex m;
  std::condition_variable cv;
  bool configured = false;
  bool closed = false;

  // ── Frame pacing ──────────────────────────────────────────────────────────
  // paceMutex guards frameReady, frameCb, and the feedback pool below. The
  // render thread waits on paceCv for the previous frame's wl_surface.frame
  // callback; the dispatch thread signals it.
  std::mutex paceMutex;
  std::condition_variable paceCv;
  bool frameReady = true;         // first frame proceeds immediately
  wl_proxy* frameCb = nullptr;    // pending wl_callback for the current frame

  // A bounded pool of in-flight wp_presentation_feedback objects, each holding
  // the commit time it was armed at. Bounded so a slow/absent parent cannot
  // grow it without limit and so teardown can reclaim every slot.
  struct FeedbackSlot {
    NativeWindow* win = nullptr;  // back-pointer for the dispatch-thread listener
    wl_proxy* fb = nullptr;
    uint64_t commitNs = 0;
    bool inUse = false;
  };
  static constexpr size_t kMaxFeedback = 8;
  std::array<FeedbackSlot, kMaxFeedback> feedback{};

  // Tier 2 passthrough: the parent wl_buffer to attach on the next swap (set by
  // WstGLPassthroughDmabuf, consumed by eglSwapBuffers -- both on the render
  // thread) and its on-screen size.
  wl_proxy* pendingPassthrough = nullptr;
  int passW = 0;
  int passH = 0;

  // Tier 1 hole punch: a wl_subsurface placed below the toplevel for video.
  // Free -> Reserved (subsurface created) -> Active (buffer shown) -> Draining
  // (detached) -> Free. Render-thread only.
  enum class VideoState { Free, Reserved, Active, Draining };
  VideoState videoState = VideoState::Free;
  wl_proxy* videoSurface = nullptr;     // wl_surface for the video plane
  wl_proxy* videoSubsurface = nullptr;  // wl_subsurface, child of `surface`
  wl_proxy* videoViewport = nullptr;    // wp_viewport (scales to the rect)

  // Explicit sync objects bound to the video surface.
  wl_proxy* syncobjSurface = nullptr;   // wp_linux_drm_syncobj_surface_v1
  wl_proxy* acquireTimeline = nullptr;  // wp_linux_drm_syncobj_timeline_v1
  wl_proxy* releaseTimeline = nullptr;
  uint64_t lastReleasePoint = 0;        // parent read fence of the previous frame
};

constexpr uint32_t kDecoModeServerSide = 2;  // zxdg_toplevel_decoration_v1.mode

// libwayland listener arrays are C function-pointer tables in event order.
using GenericFn = void (*)(void);

// xdg_wm_base.ping -> pong, answered unconditionally from the dispatch thread; a
// missed pong makes the parent consider us unresponsive and kill the window.
void onPing(void* /*data*/, wl_proxy* wmBase, uint32_t serial) {
  wl_proxy_marshal_flags(wmBase, xdg_wm_base_traits::Op::Pong, nullptr,
                         wl_proxy_get_version(wmBase), 0, serial);
}
const GenericFn kWmBaseListener[] = {reinterpret_cast<GenericFn>(onPing)};

// xdg_surface.configure -> ack immediately, then release CreateNativeWindow.
void onXdgSurfaceConfigure(void* data, wl_proxy* xdgSurface, uint32_t serial) {
  wl_proxy_marshal_flags(xdgSurface, xdg_surface_traits::Op::AckConfigure, nullptr,
                         wl_proxy_get_version(xdgSurface), 0, serial);
  auto* w = static_cast<NativeWindow*>(data);
  {
    std::lock_guard<std::mutex> lk(w->m);
    w->configured = true;
  }
  w->cv.notify_all();
}
const GenericFn kXdgSurfaceListener[] = {
    reinterpret_cast<GenericFn>(onXdgSurfaceConfigure)};

// xdg_toplevel events. v1 uses fixed geometry (min == max), so a configure size
// suggestion is advisory; close initiates shutdown via the runner callback.
void onToplevelConfigure(void* data, wl_proxy*, int32_t w, int32_t h,
                         wl_array* /*states*/) {
  auto* win = static_cast<NativeWindow*>(data);
  if (win->resizable && w > 0 && h > 0 && (w != win->width || h != win->height)) {
    win->ctx->pendingResizeW.store(w, std::memory_order_relaxed);
    win->ctx->pendingResizeH.store(h, std::memory_order_relaxed);
    win->ctx->resizePending.store(true, std::memory_order_release);
    WGL_LOG(1, "toplevel configure %dx%d -> resize pending", w, h);
  } else if (w && h) {
    WGL_LOG(2, "toplevel configure suggests %dx%d (ignored)", w, h);
  }
}
void onToplevelClose(void* data, wl_proxy*) {
  auto* win = static_cast<NativeWindow*>(data);
  {
    std::lock_guard<std::mutex> lk(win->m);
    win->closed = true;
  }
  win->cv.notify_all();
  WGL_LOG(1, "xdg_toplevel.close received");
  fireShutdown(WSTGL_SHUTDOWN_XDG_CLOSE);
}
void onToplevelConfigureBounds(void* /*data*/, wl_proxy*, int32_t /*w*/,
                               int32_t /*h*/) {}
void onToplevelWmCapabilities(void* /*data*/, wl_proxy*, wl_array* /*caps*/) {}
const GenericFn kXdgToplevelListener[] = {
    reinterpret_cast<GenericFn>(onToplevelConfigure),
    reinterpret_cast<GenericFn>(onToplevelClose),
    reinterpret_cast<GenericFn>(onToplevelConfigureBounds),
    reinterpret_cast<GenericFn>(onToplevelWmCapabilities)};

// zxdg_toplevel_decoration_v1.configure -> the mode the parent chose. We ask for
// server-side; a client_side reply is tolerated (proceed undecorated).
void onDecorationConfigure(void* /*data*/, wl_proxy*, uint32_t mode) {
  WGL_LOG(1, "decoration mode %u (%s)", mode,
          mode == kDecoModeServerSide ? "server-side" : "client-side");
}
const GenericFn kDecorationListener[] = {
    reinterpret_cast<GenericFn>(onDecorationConfigure)};

// Send the destructor request for each live window proxy and free it. Call with
// the dispatch thread quiesced: dispatchLock held, or the thread already joined.
void teardownWindowProxies(NativeWindow* w) {
  // Pacing objects first: the frame callback is a child of the surface and the
  // feedbacks are children of wp_presentation. They have no destructor request,
  // so wl_proxy_destroy is the right teardown.
  {
    std::lock_guard<std::mutex> lk(w->paceMutex);
    if (w->frameCb) {
      wl_proxy_destroy(w->frameCb);
      w->frameCb = nullptr;
    }
    for (auto& slot : w->feedback) {
      if (slot.fb) {
        wl_proxy_destroy(slot.fb);
        slot.fb = nullptr;
      }
      slot.inUse = false;
    }
  }

  auto destroy = [](wl_proxy*& p, uint32_t destroyOp) {
    if (p) {
      wl_proxy_marshal_flags(p, destroyOp, nullptr, wl_proxy_get_version(p),
                             WL_MARSHAL_FLAG_DESTROY);
      p = nullptr;
    }
  };
  // Video plane (Tier 1) first: the syncobj objects and viewport reference the
  // video surface, and the subsurface is a child of the toplevel, so all go
  // before their surfaces.
  if (w->syncobjSurface)
    wl_proxy_destroy(std::exchange(w->syncobjSurface, nullptr));
  if (w->acquireTimeline)
    wl_proxy_destroy(std::exchange(w->acquireTimeline, nullptr));
  if (w->releaseTimeline)
    wl_proxy_destroy(std::exchange(w->releaseTimeline, nullptr));
  if (w->videoViewport)
    wl_proxy_destroy(std::exchange(w->videoViewport, nullptr));
  destroy(w->videoSubsurface, wl_subsurface_traits::Op::Destroy);
  destroy(w->videoSurface, wl_surface_traits::Op::Destroy);
  w->videoState = NativeWindow::VideoState::Free;

  if (w->surfaceFeedback)
    wl_proxy_destroy(std::exchange(w->surfaceFeedback, nullptr));
  if (w->fractionalScale)
    wl_proxy_destroy(std::exchange(w->fractionalScale, nullptr));
  if (w->toplevelViewport)
    wl_proxy_destroy(std::exchange(w->toplevelViewport, nullptr));
  destroy(w->decoration, zxdg_toplevel_decoration_v1_traits::Op::Destroy);
  destroy(w->xdgToplevel, xdg_toplevel_traits::Op::Destroy);
  destroy(w->xdgSurface, xdg_surface_traits::Op::Destroy);
  destroy(w->surface, wl_surface_traits::Op::Destroy);
}

// ── Frame pacing + presentation timing ──────────────────────────────────────

uint64_t nowNs(clockid_t clk) {
  timespec ts{};
  clock_gettime(clk, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
         static_cast<uint64_t>(ts.tv_nsec);
}

// wl_callback.done for a wl_surface.frame callback: the parent is ready for the
// next frame. Marks the window paceable and wakes the swap path.
void onFrameDone(void* data, wl_proxy* cb, uint32_t /*time*/) {
  auto* w = static_cast<NativeWindow*>(data);
  {
    std::lock_guard<std::mutex> lk(w->paceMutex);
    w->frameReady = true;
    if (w->frameCb == cb)
      w->frameCb = nullptr;
  }
  w->paceCv.notify_all();
  wl_proxy_destroy(cb);  // one-shot callback
}
const GenericFn kFrameListener[] = {reinterpret_cast<GenericFn>(onFrameDone)};

// Request a wl_surface.frame callback for the commit about to happen. Render
// thread, paceMutex held; the request rides the renderer's next commit. A stale
// callback (previous frame never presented, e.g. occluded) is dropped first.
void armFrameCallbackLocked(NativeWindow* w) {
  if (w->frameCb) {
    wl_proxy_destroy(w->frameCb);
    w->frameCb = nullptr;
  }
  wl_proxy* cb = wl_proxy_marshal_flags(
      w->surface, wl_surface_traits::Op::Frame, &wl_callback_traits::wl_iface(),
      wl_proxy_get_version(w->surface), 0, nullptr);
  if (cb) {
    wl_proxy_add_listener(cb, (void (**)(void))kFrameListener, w);
    w->frameCb = cb;
  }
}

// wp_presentation_feedback terminal handling: free the slot and destroy the
// feedback proxy.
void feedbackDone(NativeWindow::FeedbackSlot* slot) {
  std::lock_guard<std::mutex> lk(slot->win->paceMutex);
  if (slot->fb) {
    wl_proxy_destroy(slot->fb);
    slot->fb = nullptr;
  }
  slot->inUse = false;
}
void onFbSyncOutput(void* /*data*/, wl_proxy*, wl_proxy* /*output*/) {}
void onFbPresented(void* data, wl_proxy*, uint32_t tvSecHi, uint32_t tvSecLo,
                   uint32_t tvNsec, uint32_t refresh, uint32_t /*seqHi*/,
                   uint32_t /*seqLo*/, uint32_t /*flags*/) {
  auto* slot = static_cast<NativeWindow::FeedbackSlot*>(data);
  PaceStats& s = slot->win->ctx->stats;
  const uint64_t presentNs =
      ((static_cast<uint64_t>(tvSecHi) << 32) | tvSecLo) * 1000000000ull + tvNsec;
  if (presentNs >= slot->commitNs) {
    const uint64_t lat = presentNs - slot->commitNs;
    s.latencyLastNs.store(lat, std::memory_order_relaxed);
    s.latencySumNs.fetch_add(lat, std::memory_order_relaxed);
    uint64_t prevMax = s.latencyMaxNs.load(std::memory_order_relaxed);
    while (lat > prevMax && !s.latencyMaxNs.compare_exchange_weak(
                                prevMax, lat, std::memory_order_relaxed)) {
    }
  }
  if (refresh)
    s.refreshNs.store(refresh, std::memory_order_relaxed);
  s.presented.fetch_add(1, std::memory_order_relaxed);
  feedbackDone(slot);
}
void onFbDiscarded(void* data, wl_proxy*) {
  auto* slot = static_cast<NativeWindow::FeedbackSlot*>(data);
  slot->win->ctx->stats.discarded.fetch_add(1, std::memory_order_relaxed);
  feedbackDone(slot);
}
const GenericFn kFeedbackListener[] = {
    reinterpret_cast<GenericFn>(onFbSyncOutput),
    reinterpret_cast<GenericFn>(onFbPresented),
    reinterpret_cast<GenericFn>(onFbDiscarded)};

// Arm one wp_presentation_feedback for the commit about to happen. No-op if the
// parent has no wp_presentation or the pool is full. Render thread, paceMutex
// held.
void armPresentationFeedbackLocked(NativeWindow* w, WstGLCtxImpl* c,
                                   uint64_t commitNs) {
  if (!c->presentation.proxy)
    return;
  for (auto& slot : w->feedback) {
    if (slot.inUse)
      continue;
    wl_proxy* fb = wl_proxy_marshal_flags(
        c->presentation.proxy, wp_presentation_traits::Op::Feedback,
        &wp_presentation_feedback_traits::wl_iface(),
        wl_proxy_get_version(c->presentation.proxy), 0, w->surface, nullptr);
    if (!fb)
      return;
    slot.win = w;
    slot.fb = fb;
    slot.commitNs = commitNs;
    slot.inUse = true;
    wl_proxy_add_listener(fb, (void (**)(void))kFeedbackListener, &slot);
    return;
  }
  // Pool full: skip feedback for this frame rather than block or allocate.
}

// wp_presentation.clock_id -> the clock the parent stamps presentation times in.
void onPresentationClockId(void* data, wl_proxy*, uint32_t clkId) {
  static_cast<WstGLCtxImpl*>(data)->presentationClock.store(
      static_cast<int>(clkId), std::memory_order_relaxed);
}
const GenericFn kPresentationListener[] = {
    reinterpret_cast<GenericFn>(onPresentationClockId)};

// Format stats as one-line JSON into buf; returns the byte length needed
// (including the NUL), so callers can size a buffer.
int formatStatsJson(WstGLCtxImpl* c, char* buf, int bufLen) {
  const PaceStats& s = c->stats;
  const uint64_t presented = s.presented.load(std::memory_order_relaxed);
  const uint64_t sumNs = s.latencySumNs.load(std::memory_order_relaxed);
  const double meanMs = presented ? static_cast<double>(sumNs) / presented / 1e6 : 0.0;
  const double lastMs = s.latencyLastNs.load(std::memory_order_relaxed) / 1e6;
  const double maxMs = s.latencyMaxNs.load(std::memory_order_relaxed) / 1e6;
  const uint32_t refreshNs = s.refreshNs.load(std::memory_order_relaxed);
  const double hz = refreshNs ? 1e9 / refreshNs : 0.0;
  char tmp[512];
  const int n = snprintf(
      tmp, sizeof tmp,
      "{\"frames\":%" PRIu64 ",\"tier2\":%" PRIu64 ",\"pace_waits\":%" PRIu64
      ",\"pace_timeouts\":%" PRIu64 ",\"presented\":%" PRIu64
      ",\"discarded\":%" PRIu64
      ",\"latency_ms\":{\"mean\":%.3f,\"last\":%.3f,\"max\":%.3f}"
      ",\"refresh_hz\":%.2f}",
      s.frames.load(std::memory_order_relaxed),
      s.tier2.load(std::memory_order_relaxed),
      s.paceWaits.load(std::memory_order_relaxed),
      s.paceTimeouts.load(std::memory_order_relaxed), presented,
      s.discarded.load(std::memory_order_relaxed), meanMs, lastMs, maxMs, hz);
  if (buf && bufLen > 0) {
    const int copy = (n + 1) < bufLen ? (n + 1) : bufLen;
    memcpy(buf, tmp, static_cast<size_t>(copy));
    buf[copy - 1] = '\0';
  }
  return n + 1;
}

// On a SIGUSR2-driven request, dump stats from the dispatch thread (safe: not in
// signal context).
void maybeDumpStats(WstGLCtxImpl* c) {
  if (g_statsRequested.exchange(false, std::memory_order_relaxed)) {
    char buf[512];
    formatStatsJson(c, buf, sizeof buf);
    fprintf(stderr, "westeros-gl(wl): stats %s\n", buf);
  }
}

// SIGUSR2 handler: async-signal-safe only. Flag the request and nudge the
// dispatch thread's eventfd so it wakes and formats the dump.
void onStatsSignal(int /*sig*/) {
  g_statsRequested.store(true, std::memory_order_relaxed);
  const int fd = g_wakeFd.load(std::memory_order_relaxed);
  if (fd >= 0) {
    const uint64_t one = 1;
    const ssize_t r = write(fd, &one, sizeof one);
    (void)r;
  }
}

// ── dmabuf negotiation seeding ─────────────────────────────────────────────

constexpr uint32_t kTrancheScanout = 1;  // ZWP..._FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT
constexpr size_t kFormatTableEntry = 16;  // format(4) + pad(4) + modifier(8)

// zwp_linux_dmabuf_feedback_v1 events (default feedback). The parent sends a
// format_table (an mmap'able fd of format/modifier pairs), then one or more
// tranches referencing indices into it, each with a target device and flags.
void onDmabufFormatTable(void* data, wl_proxy*, int32_t fd, uint32_t size) {
  auto* c = static_cast<WstGLCtxImpl*>(data);
  // The parent is the trust boundary here: clamp the advertised size to the
  // actual file length before mapping, so a bogus (too-large) size cannot make
  // the reads below fault past the end of the mapping (SIGBUS) or read out of
  // bounds. Require a non-empty, whole number of entries.
  struct stat stbuf;
  if (fstat(fd, &stbuf) != 0 || stbuf.st_size <= 0) {
    WGL_ERR("dmabuf format_table fstat failed: %s", strerror(errno));
    close(fd);
    return;
  }
  if (static_cast<uintmax_t>(size) > static_cast<uintmax_t>(stbuf.st_size))
    size = static_cast<uint32_t>(stbuf.st_size);
  size -= size % kFormatTableEntry;  // drop any partial trailing entry
  if (size == 0) {
    WGL_ERR("dmabuf format_table empty or malformed");
    close(fd);
    return;
  }
  void* m = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (m == MAP_FAILED) {
    WGL_ERR("dmabuf format_table mmap failed: %s", strerror(errno));
    return;
  }
  const size_t n = size / kFormatTableEntry;
  const auto* p = static_cast<const uint8_t*>(m);
  std::lock_guard<std::mutex> lk(c->feedbackMutex);
  c->feedback.table.clear();
  c->feedback.table.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    uint32_t fmt = 0;
    uint64_t mod = 0;
    memcpy(&fmt, p + i * kFormatTableEntry, sizeof fmt);
    memcpy(&mod, p + i * kFormatTableEntry + 8, sizeof mod);
    c->feedback.table.emplace_back(fmt, mod);
  }
  munmap(m, size);
}
void onDmabufMainDevice(void* data, wl_proxy*, wl_array* dev) {
  auto* c = static_cast<WstGLCtxImpl*>(data);
  std::lock_guard<std::mutex> lk(c->feedbackMutex);
  if (dev && dev->size >= sizeof(uint64_t))
    memcpy(&c->feedback.mainDevice, dev->data, sizeof(uint64_t));
}
void onDmabufTrancheTargetDevice(void* /*data*/, wl_proxy*, wl_array* /*dev*/) {
  // Default feedback: the main device is the target; per-tranche device is not
  // needed for seeding.
}
void onDmabufTrancheFormats(void* data, wl_proxy*, wl_array* indices) {
  auto* c = static_cast<WstGLCtxImpl*>(data);
  std::lock_guard<std::mutex> lk(c->feedbackMutex);
  const auto* idx = static_cast<const uint16_t*>(indices->data);
  const size_t n = indices->size / sizeof(uint16_t);
  for (size_t i = 0; i < n; ++i)
    if (idx[i] < c->feedback.table.size())
      c->feedback.curTranche.push_back(c->feedback.table[idx[i]]);
}
void onDmabufTrancheFlags(void* data, wl_proxy*, uint32_t flags) {
  auto* c = static_cast<WstGLCtxImpl*>(data);
  std::lock_guard<std::mutex> lk(c->feedbackMutex);
  c->feedback.curFlags = flags;
}
void onDmabufTrancheDone(void* data, wl_proxy*) {
  auto* c = static_cast<WstGLCtxImpl*>(data);
  std::lock_guard<std::mutex> lk(c->feedbackMutex);
  const bool scan = (c->feedback.curFlags & kTrancheScanout) != 0;
  WGL_LOG(2, "dmabuf tranche done: %zu pairs, flags %u%s",
          c->feedback.curTranche.size(), c->feedback.curFlags,
          scan ? " (SCANOUT)" : "");
  for (const auto& [fmt, mod] : c->feedback.curTranche) {
    c->feedback.all[fmt].insert(mod);
    if (scan)
      c->feedback.scanout[fmt].insert(mod);
  }
  c->feedback.curTranche.clear();
  c->feedback.curFlags = 0;
}
void onDmabufFeedbackDone(void* data, wl_proxy*) {
  auto* c = static_cast<WstGLCtxImpl*>(data);
  {
    std::lock_guard<std::mutex> lk(c->feedbackMutex);
    c->feedback.done = true;
  }
  // A new feedback set (default or per-surface) may change scanout eligibility;
  // rebuild the FormatTable on the next query.
  c->formatTableDirty.store(true, std::memory_order_release);
}
const GenericFn kDmabufFeedbackListener[] = {
    reinterpret_cast<GenericFn>(onDmabufFeedbackDone),        // done = 0
    reinterpret_cast<GenericFn>(onDmabufFormatTable),         // format_table = 1
    reinterpret_cast<GenericFn>(onDmabufMainDevice),          // main_device = 2
    reinterpret_cast<GenericFn>(onDmabufTrancheDone),         // tranche_done = 3
    reinterpret_cast<GenericFn>(onDmabufTrancheTargetDevice), // ..._target_device = 4
    reinterpret_cast<GenericFn>(onDmabufTrancheFormats),      // tranche_formats = 5
    reinterpret_cast<GenericFn>(onDmabufTrancheFlags)};       // tranche_flags = 6

// Request the parent's default dmabuf feedback (v4+). No-op without a v4 dmabuf.
void setupDmabufFeedback(WstGLCtxImpl* c) {
  if (!c->dmabuf.proxy || c->dmabuf.version < 4)
    return;
  c->dmabufFeedback = wl_proxy_marshal_flags(
      c->dmabuf.proxy, zwp_linux_dmabuf_v1_traits::Op::GetDefaultFeedback,
      &zwp_linux_dmabuf_feedback_v1_traits::wl_iface(),
      wl_proxy_get_version(c->dmabuf.proxy), 0, nullptr);
  if (c->dmabufFeedback)
    wl_proxy_add_listener(c->dmabufFeedback,
                          (void (**)(void))kDmabufFeedbackListener, c);
}

// ── Input forwarding ───────────────────────────────────────────────────────
// The parent seat's keyboard and pointer are mirrored into the context's input
// queue on the dispatch thread; the runner drains it (WstGLDrainInput) and
// injects into Westeros. Values carry the Westeros enum semantics so the runner
// forwards them verbatim: key/button state is released=0 / depressed=1 (the same
// values wl_keyboard/wl_pointer use for released/pressed), and modifiers is a
// WstKeyboard_modifiers mask.

void enqueueInput(WstGLCtxImpl* c, int type, int a, int b, int cc) {
  std::lock_guard<std::mutex> lk(c->inputMutex);
  c->inputQueue.push_back(WstGLInputEvent{type, a, b, cc});
}

// wl_keyboard listener. We forward evdev keycodes unchanged (Westeros re-emits
// them to its own clients' wl_keyboard.key) and track modifiers ourselves, so
// the parent keymap fd is not needed.
void onKbKeymap(void*, wl_proxy*, uint32_t, int32_t fd, uint32_t) {
  if (fd >= 0) close(fd);
}
void onKbEnter(void*, wl_proxy*, uint32_t, wl_proxy*, wl_array*) {}
void onKbLeave(void*, wl_proxy*, uint32_t, wl_proxy*) {}
void onKbKey(void* data, wl_proxy*, uint32_t, uint32_t, uint32_t key,
             uint32_t state) {
  auto* c = static_cast<WstGLCtxImpl*>(data);
  const bool pressed = state != 0;  // WL_KEYBOARD_KEY_STATE_PRESSED == 1
  c->seatModifiers.key(key, pressed);
  const uint32_t mods = c->seatModifiers.mask();
  WGL_LOG(2, "seat: key %u %s (mods 0x%x)", key, pressed ? "down" : "up", mods);
  enqueueInput(c, WSTGL_INPUT_KEY, static_cast<int>(key), pressed ? 1 : 0,
               static_cast<int>(mods));
}
void onKbModifiers(void*, wl_proxy*, uint32_t, uint32_t, uint32_t, uint32_t,
                   uint32_t) {}
void onKbRepeatInfo(void*, wl_proxy*, int32_t, int32_t) {}
const GenericFn kKeyboardListener[] = {
    reinterpret_cast<GenericFn>(onKbKeymap),       // keymap = 0
    reinterpret_cast<GenericFn>(onKbEnter),        // enter = 1
    reinterpret_cast<GenericFn>(onKbLeave),        // leave = 2
    reinterpret_cast<GenericFn>(onKbKey),          // key = 3
    reinterpret_cast<GenericFn>(onKbModifiers),    // modifiers = 4
    reinterpret_cast<GenericFn>(onKbRepeatInfo)};  // repeat_info = 5

// wl_pointer listener. Coordinates arrive as wl_fixed surface-local values; our
// toplevel is the output-sized composite surface, so surface coords == output
// pixels. The scroll/axis events carry no Westeros injection API and are dropped
// (documented limitation), as are frame and the axis-detail events.
void onPtrEnter(void* data, wl_proxy*, uint32_t, wl_proxy*, wl_fixed_t sx,
                wl_fixed_t sy) {
  const int x = wl_fixed_to_int(sx), y = wl_fixed_to_int(sy);
  WGL_LOG(2, "seat: pointer enter %d,%d", x, y);
  enqueueInput(static_cast<WstGLCtxImpl*>(data), WSTGL_INPUT_POINTER_ENTER, x, y,
               0);
}
void onPtrLeave(void* data, wl_proxy*, uint32_t, wl_proxy*) {
  WGL_LOG(2, "seat: pointer leave");
  enqueueInput(static_cast<WstGLCtxImpl*>(data), WSTGL_INPUT_POINTER_LEAVE, 0, 0,
               0);
}
void onPtrMotion(void* data, wl_proxy*, uint32_t, wl_fixed_t sx, wl_fixed_t sy) {
  const int x = wl_fixed_to_int(sx), y = wl_fixed_to_int(sy);
  WGL_LOG(3, "seat: motion %d,%d", x, y);  // trace level: high frequency
  enqueueInput(static_cast<WstGLCtxImpl*>(data), WSTGL_INPUT_POINTER_MOTION, x, y,
               0);
}
void onPtrButton(void* data, wl_proxy*, uint32_t, uint32_t, uint32_t button,
                 uint32_t state) {
  const bool pressed = state != 0;
  WGL_LOG(2, "seat: button %u %s", button, pressed ? "down" : "up");
  enqueueInput(static_cast<WstGLCtxImpl*>(data), WSTGL_INPUT_POINTER_BUTTON,
               static_cast<int>(button), pressed ? 1 : 0, 0);
}
void onPtrAxis(void*, wl_proxy*, uint32_t, uint32_t, wl_fixed_t) {}
void onPtrFrame(void*, wl_proxy*) {}
void onPtrAxisSource(void*, wl_proxy*, uint32_t) {}
void onPtrAxisStop(void*, wl_proxy*, uint32_t, uint32_t) {}
void onPtrAxisDiscrete(void*, wl_proxy*, uint32_t, int32_t) {}
void onPtrAxisValue120(void*, wl_proxy*, uint32_t, int32_t) {}
void onPtrAxisRelDir(void*, wl_proxy*, uint32_t, uint32_t) {}
const GenericFn kPointerListener[] = {
    reinterpret_cast<GenericFn>(onPtrEnter),         // enter = 0
    reinterpret_cast<GenericFn>(onPtrLeave),         // leave = 1
    reinterpret_cast<GenericFn>(onPtrMotion),        // motion = 2
    reinterpret_cast<GenericFn>(onPtrButton),        // button = 3
    reinterpret_cast<GenericFn>(onPtrAxis),          // axis = 4
    reinterpret_cast<GenericFn>(onPtrFrame),         // frame = 5
    reinterpret_cast<GenericFn>(onPtrAxisSource),    // axis_source = 6
    reinterpret_cast<GenericFn>(onPtrAxisStop),      // axis_stop = 7
    reinterpret_cast<GenericFn>(onPtrAxisDiscrete),  // axis_discrete = 8
    reinterpret_cast<GenericFn>(onPtrAxisValue120),  // axis_value120 = 9
    reinterpret_cast<GenericFn>(onPtrAxisRelDir)};   // axis_relative_direction = 10

// Snapshot the tracker's per-frame delta and queue it for the runner.
void queueTouchFrame(WstGLCtxImpl* c) {
  wstgl::TouchPointOut tp[16];
  const int n = c->touchTracker.frame(tp, 16);
  if (n <= 0)
    return;
  std::vector<WstGLTouchPoint> frame;
  frame.reserve(static_cast<size_t>(n));
  for (int i = 0; i < n; ++i)
    frame.push_back(WstGLTouchPoint{tp[i].id, tp[i].x, tp[i].y, tp[i].flags});
  std::lock_guard<std::mutex> lk(c->touchMutex);
  c->touchFrames.push_back(std::move(frame));
}

// wl_touch listener. Coordinates are surface-local wl_fixed on the output-sized
// toplevel, so they map to output pixels. The tracker assembles per-frame deltas;
// on frame (or cancel) the delta is queued for the runner.
void onTouchDown(void* data, wl_proxy*, uint32_t, uint32_t, wl_proxy*, int32_t id,
                 wl_fixed_t x, wl_fixed_t y) {
  auto* c = static_cast<WstGLCtxImpl*>(data);
  const int ix = wl_fixed_to_int(x), iy = wl_fixed_to_int(y);
  WGL_LOG(2, "seat: touch down id=%d %d,%d", id, ix, iy);
  c->touchTracker.down(id, ix, iy);
}
void onTouchUp(void* data, wl_proxy*, uint32_t, uint32_t, int32_t id) {
  auto* c = static_cast<WstGLCtxImpl*>(data);
  WGL_LOG(2, "seat: touch up id=%d", id);
  c->touchTracker.up(id);
}
void onTouchMotion(void* data, wl_proxy*, uint32_t, int32_t id, wl_fixed_t x,
                   wl_fixed_t y) {
  auto* c = static_cast<WstGLCtxImpl*>(data);
  c->touchTracker.motion(id, wl_fixed_to_int(x), wl_fixed_to_int(y));
}
void onTouchFrame(void* data, wl_proxy*) {
  queueTouchFrame(static_cast<WstGLCtxImpl*>(data));
}
void onTouchCancel(void* data, wl_proxy*) {
  auto* c = static_cast<WstGLCtxImpl*>(data);
  c->touchTracker.cancel();
  queueTouchFrame(c);  // deliver the resulting touch-ups
}
void onTouchShape(void*, wl_proxy*, int32_t, wl_fixed_t, wl_fixed_t) {}
void onTouchOrientation(void*, wl_proxy*, int32_t, wl_fixed_t) {}
const GenericFn kTouchListener[] = {
    reinterpret_cast<GenericFn>(onTouchDown),          // down = 0
    reinterpret_cast<GenericFn>(onTouchUp),            // up = 1
    reinterpret_cast<GenericFn>(onTouchMotion),        // motion = 2
    reinterpret_cast<GenericFn>(onTouchFrame),         // frame = 3
    reinterpret_cast<GenericFn>(onTouchCancel),        // cancel = 4
    reinterpret_cast<GenericFn>(onTouchShape),         // shape = 5
    reinterpret_cast<GenericFn>(onTouchOrientation)};  // orientation = 6

// wp_fractional_scale_v1.preferred_scale (A5): the parent's preferred scale for
// our toplevel, in 120ths. Resize the compositor to the physical size so it
// renders at the output's density; the toplevel's wp_viewport presents it back
// at the logical size (crisp on a HiDPI output). Only created when a viewport is
// available, so a resize here always has a viewport to map it back.
void onFractionalPreferredScale(void* data, wl_proxy*, uint32_t scale120) {
  auto* c = static_cast<WstGLCtxImpl*>(data);
  WGL_LOG(2, "fractional scale: preferred_scale %u/120 = %.3f", scale120,
          scale120 / 120.0);
  if (scale120 == 0)
    return;
  const uint32_t prev =
      c->preferredScale120.exchange(scale120, std::memory_order_relaxed);
  if (scale120 == prev)
    return;  // unchanged
  const int lw = c->logicalW.load(std::memory_order_relaxed);
  const int lh = c->logicalH.load(std::memory_order_relaxed);
  if (lw <= 0 || lh <= 0)
    return;
  const int pw = static_cast<int>((static_cast<long>(lw) * scale120 + 60) / 120);
  const int ph = static_cast<int>((static_cast<long>(lh) * scale120 + 60) / 120);
  WGL_LOG(1, "fractional scale %.3f -> physical %dx%d (logical %dx%d)",
          scale120 / 120.0, pw, ph, lw, lh);
  c->pendingResizeW.store(pw, std::memory_order_relaxed);
  c->pendingResizeH.store(ph, std::memory_order_relaxed);
  c->resizePending.store(true, std::memory_order_release);
}
const GenericFn kFractionalScaleListener[] = {
    reinterpret_cast<GenericFn>(onFractionalPreferredScale)};  // preferred_scale=0

// wl_seat.capabilities: bind the keyboard and pointer once the parent announces
// them (POINTER = 1, KEYBOARD = 2 in the wl_seat capability bitmask).
void onSeatCapabilities(void* data, wl_proxy* seat, uint32_t caps) {
  auto* c = static_cast<WstGLCtxImpl*>(data);
  const uint32_t sv = wl_proxy_get_version(seat);
  WGL_LOG(1, "seat: capabilities 0x%x (keyboard=%d pointer=%d)", caps,
          (caps & 2u) ? 1 : 0, (caps & 1u) ? 1 : 0);
  if ((caps & 2u) && !c->seatKeyboard) {
    c->seatKeyboard = wl_proxy_marshal_flags(
        seat, wl_seat_traits::Op::GetKeyboard, &wl_keyboard_traits::wl_iface(),
        sv, 0, nullptr);
    if (c->seatKeyboard)
      wl_proxy_add_listener(c->seatKeyboard,
                            (void (**)(void))kKeyboardListener, c);
  }
  if ((caps & 1u) && !c->seatPointer) {
    c->seatPointer = wl_proxy_marshal_flags(
        seat, wl_seat_traits::Op::GetPointer, &wl_pointer_traits::wl_iface(), sv,
        0, nullptr);
    if (c->seatPointer)
      wl_proxy_add_listener(c->seatPointer,
                            (void (**)(void))kPointerListener, c);
  }
  if ((caps & 4u) && !c->seatTouch) {  // WL_SEAT_CAPABILITY_TOUCH
    c->seatTouch = wl_proxy_marshal_flags(
        seat, wl_seat_traits::Op::GetTouch, &wl_touch_traits::wl_iface(), sv, 0,
        nullptr);
    if (c->seatTouch)
      wl_proxy_add_listener(c->seatTouch, (void (**)(void))kTouchListener, c);
  }
}
void onSeatName(void*, wl_proxy*, const char*) {}
const GenericFn kSeatListener[] = {
    reinterpret_cast<GenericFn>(onSeatCapabilities),  // capabilities = 0
    reinterpret_cast<GenericFn>(onSeatName)};         // name = 1

// Build the FormatTable: for every format the local EGL can import, intersect
// its EGL modifiers with the parent's accepted modifiers, ordering scanout-
// eligible modifiers first. Requires an initialized EGLDisplay, so it runs on
// the first query (by which point the renderer has called eglInitialize).
// Returns a fresh snapshot, or nullptr if the table cannot be built yet (no EGL
// display / missing extension) so the caller can leave the dirty flag set and
// retry -- the FormatTable must not latch empty just because the first query
// beat eglInitialize.
std::shared_ptr<const FormatSnapshot> computeFormatTable(WstGLCtxImpl* c) {
  const EGLDisplay dpy = c->eglDisplay;
  if (dpy == EGL_NO_DISPLAY)
    return nullptr;
  auto queryFormats = reinterpret_cast<PFNEGLQUERYDMABUFFORMATSEXTPROC>(
      eglGetProcAddress("eglQueryDmaBufFormatsEXT"));
  auto queryMods = reinterpret_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(
      eglGetProcAddress("eglQueryDmaBufModifiersEXT"));
  if (!queryFormats || !queryMods) {
    WGL_ERR("EGL_EXT_image_dma_buf_import_modifiers unavailable");
    return nullptr;
  }

  EGLint nFormats = 0;
  if (!queryFormats(dpy, 0, nullptr, &nFormats) || nFormats <= 0)
    return nullptr;
  std::vector<EGLint> formats(static_cast<size_t>(nFormats));
  queryFormats(dpy, nFormats, formats.data(), &nFormats);

  auto snap = std::make_shared<FormatSnapshot>();
  snap->formats.reserve(formats.size());
  snap->mods.reserve(formats.size());  // stable backing (no realloc)
  std::lock_guard<std::mutex> lk(c->feedbackMutex);
  for (const EGLint fmt : formats) {
    const auto pit = c->feedback.all.find(static_cast<uint32_t>(fmt));
    if (pit == c->feedback.all.end())
      continue;  // parent does not accept this format

    EGLint nMods = 0;
    queryMods(dpy, fmt, 0, nullptr, nullptr, &nMods);
    std::set<uint64_t> eglMods;
    if (nMods > 0) {
      std::vector<EGLuint64KHR> mods(static_cast<size_t>(nMods));
      queryMods(dpy, fmt, nMods, mods.data(), nullptr, &nMods);
      for (const auto m : mods)
        eglMods.insert(m);
    }

    const auto sit = c->feedback.scanout.find(static_cast<uint32_t>(fmt));
    const std::set<uint64_t>* scanMods =
        (sit != c->feedback.scanout.end()) ? &sit->second : nullptr;
    std::vector<uint64_t> scanoutFirst, rest;
    for (const uint64_t m : pit->second) {
      // An empty EGL modifier set means the format imports only with the
      // implicit modifier; keep the parent's modifiers in that case, else
      // require EGL to accept the modifier explicitly.
      if (!eglMods.empty() && eglMods.find(m) == eglMods.end())
        continue;
      if (scanMods && scanMods->count(m))
        scanoutFirst.push_back(m);
      else
        rest.push_back(m);
    }
    if (scanoutFirst.empty() && rest.empty())
      continue;

    std::vector<uint64_t> ordered = std::move(scanoutFirst);
    const int scanoutCount = static_cast<int>(ordered.size());
    ordered.insert(ordered.end(), rest.begin(), rest.end());
    snap->mods.push_back(std::move(ordered));
    snap->formats.push_back(WstGLDmabufFormat{
        static_cast<uint32_t>(fmt), snap->mods.back().data(),
        static_cast<int>(snap->mods.back().size()), scanoutCount > 0 ? 1 : 0});
  }
  WGL_LOG(1, "FormatTable seeded: %zu formats (parent main_device %" PRIu64 ")",
          snap->formats.size(), c->feedback.mainDevice);
  return snap;
}

// Return the current FormatTable snapshot, rebuilding it first if the parent's
// feedback changed. If a rebuild is due but cannot complete yet (EGL not up),
// the dirty flag is left set so the next call retries instead of caching an
// empty table. The returned shared_ptr keeps the snapshot alive for the caller.
std::shared_ptr<const FormatSnapshot> currentFormatSnapshot(WstGLCtxImpl* c) {
  std::lock_guard<std::mutex> lk(c->formatMutex);
  if (c->formatTableDirty.exchange(false, std::memory_order_acquire)) {
    if (auto fresh = computeFormatTable(c))
      c->formatSnapshot = std::move(fresh);
    else
      c->formatTableDirty.store(true, std::memory_order_release);  // retry later
  }
  return c->formatSnapshot;
}

// ── BufferBridge + Tier 2 passthrough ──────────────────────────────────────

// wl_buffer.release for a bridged parent buffer: the parent is done reading it
// (implicit sync -> GPU reads complete; explicit sync -> after the release
// point). Chain it back to the originating client buffer -- unless it is still
// the attached frame -- by queueing its key for the renderer module to drain.
void onBridgedBufferRelease(void* data, wl_proxy* buffer) {
  auto* c = static_cast<WstGLCtxImpl*>(data);
  std::lock_guard<std::mutex> lk(c->bridgeMutex);
  const auto it = c->parentToKey.find(buffer);
  if (it == c->parentToKey.end())
    return;
  void* key = it->second;
  if (key != c->lastAttachedKey)
    c->releasedKeys.push_back(key);
  else
    c->deferredReleaseKeys.insert(key);  // still attached; hand back once it isn't
}

// The attached frame changed to `key`. Any earlier attached key whose parent
// release we deferred can now be chained back to its client. Call with
// bridgeMutex held, before updating lastAttachedKey.
void promoteDeferredReleaseLocked(WstGLCtxImpl* c, void* key) {
  if (c->lastAttachedKey == key)
    return;
  const auto it = c->deferredReleaseKeys.find(c->lastAttachedKey);
  if (it != c->deferredReleaseKeys.end()) {
    c->releasedKeys.push_back(*it);
    c->deferredReleaseKeys.erase(it);
  }
}
const GenericFn kBridgedBufferListener[] = {
    reinterpret_cast<GenericFn>(onBridgedBufferRelease)};

// Build a parent wl_buffer from a client dmabuf's planes via
// zwp_linux_buffer_params_v1. Plane fds are dup'd and closed after the buffer is
// created and the requests are flushed (the parent holds its own refs).
wl_proxy* bridgeCreateParentBuffer(WstGLCtxImpl* c, uint32_t format,
                                   uint64_t modifier, int width, int height,
                                   int planeCount, const int* fds,
                                   const uint32_t* offsets,
                                   const uint32_t* strides) {
  wl_proxy* params = wl_proxy_marshal_flags(
      c->dmabuf.proxy, zwp_linux_dmabuf_v1_traits::Op::CreateParams,
      &zwp_linux_buffer_params_v1_traits::wl_iface(),
      wl_proxy_get_version(c->dmabuf.proxy), 0, nullptr);
  if (!params)
    return nullptr;

  const int n = planeCount > 4 ? 4 : planeCount;
  int dups[4] = {-1, -1, -1, -1};
  const uint32_t modHi = static_cast<uint32_t>(modifier >> 32);
  const uint32_t modLo = static_cast<uint32_t>(modifier & 0xffffffffu);
  const uint32_t pver = wl_proxy_get_version(params);
  for (int i = 0; i < n; ++i) {
    dups[i] = dup(fds[i]);
    wl_proxy_marshal_flags(params, zwp_linux_buffer_params_v1_traits::Op::Add,
                           nullptr, pver, 0, dups[i], static_cast<uint32_t>(i),
                           offsets[i], strides[i], modHi, modLo);
  }
  wl_proxy* buffer = wl_proxy_marshal_flags(
      params, zwp_linux_buffer_params_v1_traits::Op::CreateImmed,
      &wl_buffer_traits::wl_iface(), pver, 0, nullptr, width, height, format,
      0u);
  wl_display_flush(c->display.Get());  // send the add fds before closing dups
  for (int i = 0; i < n; ++i)
    if (dups[i] >= 0)
      close(dups[i]);
  wl_proxy_marshal_flags(params, zwp_linux_buffer_params_v1_traits::Op::Destroy,
                         nullptr, pver, WL_MARSHAL_FLAG_DESTROY);
  if (buffer)
    wl_proxy_add_listener(buffer, (void (**)(void))kBridgedBufferListener, c);
  return buffer;
}

// ── Explicit sync ──────────────────────────────────────────────────────────
// Applied to the Tier 1 video subsurface: we own that surface and every commit
// carries a dmabuf, so it can require acquire/release points without clashing
// with Mesa's own explicit-sync handling of the composite toplevel.

bool explicitSyncEnabled(WstGLCtxImpl* c) {
  if (!c->drmSyncobj.proxy)
    return false;
  // Cache the env toggle: this is checked once per video frame. Default on when
  // the manager is present.
  static const bool envOn = [] {
    const char* e = getenv("WSTGL_EXPLICIT_SYNC");
    return !e || strcmp(e, "0") != 0;
  }();
  return envOn;
}

// Lazily open a render node, create the acquire/release syncobj timelines, and
// bind a syncobj surface to `target`. Returns false (implicit fallback) on any
// failure. Render-thread only.
bool ensureExplicitSync(WstGLCtxImpl* c, NativeWindow* w, wl_proxy* target) {
  if (w->syncobjSurface)
    return true;
  if (c->drmFd < 0) {
    c->drmFd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (c->drmFd < 0)
      return false;
    if (drmSyncobjCreate(c->drmFd, 0, &c->acquireSyncobj) != 0 ||
        drmSyncobjCreate(c->drmFd, 0, &c->releaseSyncobj) != 0 ||
        drmSyncobjCreate(c->drmFd, 0, &c->scratchImport) != 0 ||
        drmSyncobjCreate(c->drmFd, 0, &c->scratchExport) != 0) {
      if (c->acquireSyncobj) drmSyncobjDestroy(c->drmFd, c->acquireSyncobj);
      if (c->releaseSyncobj) drmSyncobjDestroy(c->drmFd, c->releaseSyncobj);
      if (c->scratchImport) drmSyncobjDestroy(c->drmFd, c->scratchImport);
      if (c->scratchExport) drmSyncobjDestroy(c->drmFd, c->scratchExport);
      c->acquireSyncobj = c->releaseSyncobj = 0;
      c->scratchImport = c->scratchExport = 0;
      close(c->drmFd);
      c->drmFd = -1;
      return false;
    }
  }
  const uint32_t mv = wl_proxy_get_version(c->drmSyncobj.proxy);
  auto importTimeline = [&](uint32_t handle) -> wl_proxy* {
    int fd = -1;
    if (drmSyncobjHandleToFD(c->drmFd, handle, &fd) != 0 || fd < 0)
      return nullptr;
    wl_proxy* tl = wl_proxy_marshal_flags(
        c->drmSyncobj.proxy,
        wp_linux_drm_syncobj_manager_v1_traits::Op::ImportTimeline,
        &wp_linux_drm_syncobj_timeline_v1_traits::wl_iface(), mv, 0, nullptr, fd);
    close(fd);
    return tl;
  };
  w->acquireTimeline = importTimeline(c->acquireSyncobj);
  w->releaseTimeline = importTimeline(c->releaseSyncobj);
  w->syncobjSurface = wl_proxy_marshal_flags(
      c->drmSyncobj.proxy,
      wp_linux_drm_syncobj_manager_v1_traits::Op::GetSurface,
      &wp_linux_drm_syncobj_surface_v1_traits::wl_iface(), mv, 0, nullptr, target);
  const bool ok = w->acquireTimeline && w->releaseTimeline && w->syncobjSurface;
  if (ok)
    WGL_LOG(1, "explicit sync engaged on the video surface (drm-syncobj-v1)");
  return ok;
}

// Export the dmabuf's implicit fence as a sync_file (the fences a `syncFlags`
// access must wait for), or -1 if the buffer carries none.
int exportDmabufFence(int dmabufFd, uint32_t syncFlags) {
  dma_buf_export_sync_file req{};
  req.flags = syncFlags;
  req.fd = -1;
  if (ioctl(dmabufFd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &req) != 0)
    return -1;
  return req.fd;
}

// Insert a sync_file into the dmabuf as an implicit `syncFlags` fence.
void importDmabufFence(int dmabufFd, uint32_t syncFlags, int syncFileFd) {
  dma_buf_import_sync_file req{};
  req.flags = syncFlags;
  req.fd = syncFileFd;
  ioctl(dmabufFd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &req);
}

// Materialize a sync_file at `handle`'s timeline `point` (via a reusable scratch
// binary syncobj), or set the point from one. Import overwrites the scratch
// fence each call, so no reset is needed between frames.
bool timelinePointFromSyncFile(WstGLCtxImpl* c, uint32_t handle, uint64_t point,
                               int syncFile) {
  const uint32_t tmp = c->scratchImport;
  if (!tmp)
    return false;
  return drmSyncobjImportSyncFile(c->drmFd, tmp, syncFile) == 0 &&
         drmSyncobjTransfer(c->drmFd, handle, point, tmp, 0, 0) == 0;
}
int syncFileFromTimelinePoint(WstGLCtxImpl* c, uint32_t handle, uint64_t point) {
  const uint32_t tmp = c->scratchExport;
  if (!tmp)
    return -1;
  int sf = -1;
  if (drmSyncobjTransfer(c->drmFd, tmp, 0, handle, point, 0) != 0 ||
      drmSyncobjExportSyncFile(c->drmFd, tmp, &sf) != 0)
    sf = -1;
  return sf;
}

// Bridge implicit sync to the parent's explicit sync for one video frame
// Acquire: import the client dmabuf's write fence so the parent
// waits for the client's GPU writes before reading (falling back to signaling
// the point when the buffer carries no fence). Release: chain the parent's read
// fence from the previous frame back into the buffer so a client rewrite waits
// for it. Render thread; call between attach and commit.
void applyExplicitSync(WstGLCtxImpl* c, NativeWindow* w, int dmabufFd) {
  // Release chaining: import the previous frame's parent-read fence back into
  // this buffer before it is reused.
  if (w->lastReleasePoint) {
    const int sf =
        syncFileFromTimelinePoint(c, c->releaseSyncobj, w->lastReleasePoint);
    if (sf >= 0) {
      importDmabufFence(dmabufFd, DMA_BUF_SYNC_WRITE, sf);
      close(sf);
    }
  }

  const uint64_t point = ++c->syncPoint;
  bool fromFence = false;
  const int acq = exportDmabufFence(dmabufFd, DMA_BUF_SYNC_READ);
  if (acq >= 0) {
    fromFence = timelinePointFromSyncFile(c, c->acquireSyncobj, point, acq);
    close(acq);
  }
  if (!fromFence) {  // no client fence (e.g. a CPU-filled buffer) -> ready now
    uint64_t p = point;
    drmSyncobjTimelineSignal(c->drmFd, &c->acquireSyncobj, &p, 1);
  }
  WGL_LOG(2, "explicit sync: acquire=%s point=%llu",
          fromFence ? "dmabuf-fence" : "signaled",
          static_cast<unsigned long long>(point));

  const uint32_t sv = wl_proxy_get_version(w->syncobjSurface);
  wl_proxy_marshal_flags(
      w->syncobjSurface,
      wp_linux_drm_syncobj_surface_v1_traits::Op::SetAcquirePoint, nullptr, sv, 0,
      w->acquireTimeline, static_cast<uint32_t>(point >> 32),
      static_cast<uint32_t>(point & 0xffffffff));
  wl_proxy_marshal_flags(
      w->syncobjSurface,
      wp_linux_drm_syncobj_surface_v1_traits::Op::SetReleasePoint, nullptr, sv, 0,
      w->releaseTimeline, static_cast<uint32_t>(point >> 32),
      static_cast<uint32_t>(point & 0xffffffff));
  w->lastReleasePoint = point;
}

// ── Dispatch thread ─────────────────────────────────────────────────────────
// Standard multi-thread read cycle on the private queue: drain what is already
// queued, arm a read, poll (the parent fd plus the shutdown eventfd), then read
// and dispatch. read_events / cancel_read coordinate with any other thread
// (Mesa) that has also armed a read on this connection.
void dispatchThreadMain(WstGLCtxImpl* c) {
  wl_display* const dpy = c->display.Get();
  const int wlFd = wl_display_get_fd(dpy);

  while (c->running.load(std::memory_order_acquire)) {
    // Drain events already queued for our queue, then announce a read. Dispatch
    // runs under dispatchLock so window-proxy teardown cannot race event
    // delivery on those proxies.
    while (wl_display_prepare_read_queue(dpy, c->queue) != 0) {
      std::lock_guard<std::mutex> lk(c->dispatchLock);
      if (wl_display_dispatch_queue_pending(dpy, c->queue) < 0) {
        WGL_ERR("dispatch_queue_pending failed: %s", strerror(errno));
        c->running.store(false, std::memory_order_release);
        fireShutdown(wl_display_get_error(dpy) == EPROTO
                         ? WSTGL_SHUTDOWN_PROTOCOL_ERROR
                         : WSTGL_SHUTDOWN_PARENT_EOF);
        return;
      }
    }

    // Flush outgoing requests; back off on a full socket.
    int flush;
    while ((flush = wl_display_flush(dpy)) < 0 && errno == EAGAIN) {
      pollfd out{wlFd, POLLOUT, 0};
      if (poll(&out, 1, -1) < 0 && errno != EINTR)
        break;
    }
    if (flush < 0 && errno != EAGAIN) {
      WGL_ERR("flush failed: %s", strerror(errno));
      wl_display_cancel_read(dpy);
      c->running.store(false, std::memory_order_release);
      // A write-side break is the parent going away; notify like the read paths
      // so the runner exits instead of spinning on a dead connection.
      fireShutdown(wl_display_get_error(dpy) == EPROTO
                       ? WSTGL_SHUTDOWN_PROTOCOL_ERROR
                       : WSTGL_SHUTDOWN_PARENT_EOF);
      return;
    }

    pollfd pfds[2] = {{wlFd, POLLIN, 0}, {c->wakeFd, POLLIN, 0}};
    const int n = poll(pfds, 2, -1);
    if (n < 0) {
      if (errno == EINTR) {
        wl_display_cancel_read(dpy);
        maybeDumpStats(c);
        continue;
      }
      WGL_ERR("poll failed: %s", strerror(errno));
      wl_display_cancel_read(dpy);
      c->running.store(false, std::memory_order_release);
      return;
    }

    // Wake from the eventfd: shutdown request or a SIGUSR2 stats nudge. Drain
    // it, cancel the armed read, service stats, then re-check running.
    if (pfds[1].revents & POLLIN) {
      uint64_t v;
      while (read(c->wakeFd, &v, sizeof v) == sizeof v) {
      }
      wl_display_cancel_read(dpy);
      maybeDumpStats(c);
      continue;
    }

    // Parent went away.
    if (pfds[0].revents & (POLLERR | POLLHUP)) {
      WGL_ERR("parent connection closed");
      wl_display_cancel_read(dpy);
      c->running.store(false, std::memory_order_release);
      fireShutdown(WSTGL_SHUTDOWN_PARENT_EOF);
      return;
    }

    if (pfds[0].revents & POLLIN) {
      if (wl_display_read_events(dpy) < 0) {
        WGL_ERR("read_events failed: %s", strerror(errno));
        c->running.store(false, std::memory_order_release);
        // EPROTO => the parent raised a protocol error; anything else is EOF.
        fireShutdown(wl_display_get_error(dpy) == EPROTO
                         ? WSTGL_SHUTDOWN_PROTOCOL_ERROR
                         : WSTGL_SHUTDOWN_PARENT_EOF);
        return;
      }
      std::lock_guard<std::mutex> lk(c->dispatchLock);
      if (wl_display_dispatch_queue_pending(dpy, c->queue) < 0) {
        WGL_ERR("dispatch_queue_pending failed: %s", strerror(errno));
        c->running.store(false, std::memory_order_release);
        fireShutdown(wl_display_get_error(dpy) == EPROTO
                         ? WSTGL_SHUTDOWN_PROTOCOL_ERROR
                         : WSTGL_SHUTDOWN_PARENT_EOF);
        return;
      }
    } else {
      wl_display_cancel_read(dpy);
    }
  }
}

// ── Registry binding ────────────────────────────────────────────────────────
template <typename Traits>
BoundGlobal bindGlobal(wl::CRegistry& reg,
                       uint32_t name,
                       uint32_t advertised,
                       uint32_t maxVersion) {
  const uint32_t version = std::min(advertised, maxVersion);
  wl_proxy* proxy = reg.Bind<Traits>(name, version);
  if (!proxy) {
    WGL_ERR("failed to bind %.*s", static_cast<int>(Traits::interface_name.size()),
            Traits::interface_name.data());
    return {};
  }
  WGL_LOG(1, "bound %.*s v%u (name %u, parent advertised v%u)",
          static_cast<int>(Traits::interface_name.size()),
          Traits::interface_name.data(), version, name, advertised);
  return {proxy, name, version};
}

void onGlobal(WstGLCtxImpl* c,
              wl::CRegistry& reg,
              uint32_t name,
              std::string_view iface,
              uint32_t version) {
  if (iface == wl_compositor_traits::interface_name)
    c->compositor = bindGlobal<wl_compositor_traits>(reg, name, version,
                                                     WL_COMPOSITOR_INTERFACE_VERSION);
  else if (iface == xdg_wm_base_traits::interface_name) {
    c->xdgWmBase = bindGlobal<xdg_wm_base_traits>(reg, name, version,
                                                  XDG_WM_BASE_INTERFACE_VERSION);
    // Answer ping from the moment we bind, before any window exists.
    if (c->xdgWmBase.proxy)
      wl_proxy_add_listener(c->xdgWmBase.proxy,
                            (void (**)(void))kWmBaseListener, c);
  }
  else if (iface == wl_seat_traits::interface_name) {
    c->seat = bindGlobal<wl_seat_traits>(reg, name, version,
                                         WL_SEAT_INTERFACE_VERSION);
    // Listen from the moment we bind: the parent sends capabilities immediately,
    // so a listener attached later (after the enumeration roundtrips) would miss
    // it and never create the keyboard/pointer.
    if (c->seat.proxy)
      wl_proxy_add_listener(c->seat.proxy, (void (**)(void))kSeatListener, c);
  }
  else if (iface == zwp_linux_dmabuf_v1_traits::interface_name)
    c->dmabuf = bindGlobal<zwp_linux_dmabuf_v1_traits>(reg, name, version,
                                                       ZWP_LINUX_DMABUF_V1_INTERFACE_VERSION);
  else if (iface == wp_viewporter_traits::interface_name)
    c->viewporter = bindGlobal<wp_viewporter_traits>(reg, name, version,
                                                     WP_VIEWPORTER_INTERFACE_VERSION);
  else if (iface == wl_subcompositor_traits::interface_name)
    c->subcompositor = bindGlobal<wl_subcompositor_traits>(
        reg, name, version, WL_SUBCOMPOSITOR_INTERFACE_VERSION);
  else if (iface == zxdg_decoration_manager_v1_traits::interface_name)
    c->decoration = bindGlobal<zxdg_decoration_manager_v1_traits>(
        reg, name, version, ZXDG_DECORATION_MANAGER_V1_INTERFACE_VERSION);
  else if (iface == wp_presentation_traits::interface_name) {
    c->presentation = bindGlobal<wp_presentation_traits>(
        reg, name, version, WP_PRESENTATION_INTERFACE_VERSION);
    if (c->presentation.proxy)
      wl_proxy_add_listener(c->presentation.proxy,
                            (void (**)(void))kPresentationListener, c);
  } else if (iface == wp_linux_drm_syncobj_manager_v1_traits::interface_name)
    c->drmSyncobj = bindGlobal<wp_linux_drm_syncobj_manager_v1_traits>(
        reg, name, version, WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_INTERFACE_VERSION);
  else if (iface == wp_fractional_scale_manager_v1_traits::interface_name)
    c->fractionalScaleMgr = bindGlobal<wp_fractional_scale_manager_v1_traits>(
        reg, name, version, WP_FRACTIONAL_SCALE_MANAGER_V1_INTERFACE_VERSION);
  // Unknown globals are ignored.
}

void onGlobalRemove(WstGLCtxImpl* c, uint32_t name) {
  // v1: log removals of globals we hold. The nested compositor is torn down by
  // the runner on a fatal loss; hot-unbind handling is out of scope for the core.
  for (BoundGlobal* g : {&c->compositor, &c->xdgWmBase, &c->seat, &c->dmabuf,
                         &c->viewporter, &c->decoration}) {
    if (g->proxy && g->name == name)
      WGL_LOG(1, "parent removed a bound global (name %u)", name);
  }
}

// Bind everything the parent advertises, on the private queue. Returns false if
// a required global (compositor, xdg_wm_base) is missing.
bool setupRegistry(WstGLCtxImpl* c) {
  wl_display* const dpy = c->display.Get();

  // Route the registry -- and thus every global bound from it -- onto the
  // private queue via a proxy wrapper.
  auto* wrapper = static_cast<wl_proxy*>(wl_proxy_create_wrapper(dpy));
  if (!wrapper) {
    WGL_ERR("wl_proxy_create_wrapper failed");
    return false;
  }
  wl_proxy_set_queue(wrapper, c->queue);
  const bool created = c->registry.Create(reinterpret_cast<wl_display*>(wrapper));
  wl_proxy_wrapper_destroy(wrapper);
  if (!created) {
    WGL_ERR("failed to create registry");
    return false;
  }

  c->registry.OnGlobal([c](wl::CRegistry& reg, uint32_t name,
                           std::string_view iface, uint32_t version) {
    onGlobal(c, reg, name, iface, version);
  });
  c->registry.OnRemove(
      [c](wl::CRegistry&, uint32_t name) { onGlobalRemove(c, name); });

  // First roundtrip enumerates globals (callbacks bind them); the second flushes
  // the binds and drains any initial events they emit. Both dispatch only the
  // private queue.
  if (wl_display_roundtrip_queue(dpy, c->queue) < 0 ||
      wl_display_roundtrip_queue(dpy, c->queue) < 0) {
    WGL_ERR("registry roundtrip failed: %s", strerror(errno));
    return false;
  }

  if (!c->compositor) {
    WGL_ERR("parent does not offer wl_compositor");
    return false;
  }
  if (!c->xdgWmBase) {
    WGL_ERR("parent does not offer xdg_wm_base (required for a nested toplevel)");
    return false;
  }

  // Seed dmabuf negotiation from the parent's default feedback while still
  // single-threaded, so the FormatTable's parent half is ready before clients.
  setupDmabufFeedback(c);
  if (c->dmabufFeedback)
    wl_display_roundtrip_queue(dpy, c->queue);  // drain format table + tranches
  return true;
}

void destroyProxy(BoundGlobal& g) {
  if (g.proxy) {
    wl_proxy_destroy(std::exchange(g.proxy, nullptr));
  }
}

}  // namespace

extern "C" {

WstGLCtx* WstGLInit(void) {
  std::lock_guard<std::mutex> guard(g_ctxLock);
  if (g_ctx) {
    WGL_ERR("WstGLInit called twice (single-instance provider)");
    return nullptr;
  }

  auto* c = new WstGLCtxImpl();

  const char* name = getenv("WSTGL_PARENT_DISPLAY");
  if (name && name[0] == '\0')
    name = nullptr;  // empty override => fall back to WAYLAND_DISPLAY
  if (!c->display.Connect(name)) {
    WGL_ERR("cannot connect to parent Wayland display %s",
            name ? name : "(WAYLAND_DISPLAY)");
    delete c;
    return nullptr;
  }
  WGL_LOG(1, "connected to parent display %s", name ? name : "(WAYLAND_DISPLAY)");

  // The eglGetDisplay interposer needs the Wayland EGL platform. Warn early if
  // it is absent (Mesa always advertises it).
  const char* clientExts = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
  if (!clientExts || (!strstr(clientExts, "EGL_KHR_platform_wayland") &&
                      !strstr(clientExts, "EGL_EXT_platform_wayland")))
    WGL_ERR("EGL platform_wayland not advertised; eglGetDisplay redirect may fail");

  c->queue = wl_display_create_queue(c->display.Get());
  if (!c->queue) {
    WGL_ERR("wl_display_create_queue failed");
    delete c;
    return nullptr;
  }

  c->wakeFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (c->wakeFd < 0) {
    WGL_ERR("eventfd failed: %s", strerror(errno));
    wl_event_queue_destroy(c->queue);
    delete c;
    return nullptr;
  }

  if (const char* to = getenv("WSTGL_FRAME_TIMEOUT_MS"); to && to[0]) {
    const int t = atoi(to);
    if (t > 0)
      c->frameTimeoutMs = t;
  }

  // Publish the wake fd and install the SIGUSR2 stats dumper (default on).
  g_shutdownReason.store(WSTGL_SHUTDOWN_NONE, std::memory_order_release);
  g_wakeFd.store(c->wakeFd, std::memory_order_release);
  if (const char* e = getenv("WSTGL_STATS_SIGUSR2"); !e || strcmp(e, "0") != 0) {
    struct sigaction sa {};
    sa.sa_handler = onStatsSignal;
    sigaction(SIGUSR2, &sa, nullptr);
    g_statsHandlerInstalled = true;
  }

  if (!setupRegistry(c)) {
    if (g_statsHandlerInstalled) {
      struct sigaction sa {};
      sa.sa_handler = SIG_DFL;
      sigaction(SIGUSR2, &sa, nullptr);
      g_statsHandlerInstalled = false;
    }
    g_wakeFd.store(-1, std::memory_order_release);
    close(c->wakeFd);
    c->registry.Reset();
    wl_event_queue_destroy(c->queue);
    delete c;
    return nullptr;
  }

  c->running.store(true, std::memory_order_release);
  c->dispatchThread = std::thread(dispatchThreadMain, c);

  g_ctx = c;
  return reinterpret_cast<WstGLCtx*>(c);
}

void WstGLTerm(WstGLCtx* ctx) {
  auto* c = reinterpret_cast<WstGLCtxImpl*>(ctx);
  if (!c)
    return;

  std::lock_guard<std::mutex> guard(g_ctxLock);

  // Stop the dispatch thread before touching the connection: signal, wake the
  // poll, join.
  if (c->dispatchThread.joinable()) {
    c->running.store(false, std::memory_order_release);
    const uint64_t one = 1;
    if (write(c->wakeFd, &one, sizeof one) < 0)
      WGL_ERR("failed to wake dispatch thread: %s", strerror(errno));
    c->dispatchThread.join();
  }

  // Thread is joined: window teardown needs no dispatchLock. Detach and hold a
  // ref, then take opMutex + mark torndown so any in-flight render-thread
  // operation bails instead of touching freed proxies (the shared_ptr keeps the
  // struct alive until that operation releases opMutex).
  std::shared_ptr<NativeWindow> w = std::move(c->window);
  c->window = nullptr;
  if (w) {
    std::lock_guard<std::mutex> op(w->opMutex);
    w->torndown = true;
    if (w->eglWindow)
      wl_egl_window_destroy(w->eglWindow);
    teardownWindowProxies(w.get());
  }

  // Explicit-sync render node + syncobjs.
  if (c->drmFd >= 0) {
    if (c->acquireSyncobj)
      drmSyncobjDestroy(c->drmFd, c->acquireSyncobj);
    if (c->releaseSyncobj)
      drmSyncobjDestroy(c->drmFd, c->releaseSyncobj);
    if (c->scratchImport)
      drmSyncobjDestroy(c->drmFd, c->scratchImport);
    if (c->scratchExport)
      drmSyncobjDestroy(c->drmFd, c->scratchExport);
    close(c->drmFd);
    c->drmFd = -1;
  }

  for (auto& [key, buf] : c->bridgeCache)
    if (buf)
      wl_proxy_destroy(buf);
  c->bridgeCache.clear();
  c->parentToKey.clear();
  c->releasedKeys.clear();
  c->deferredReleaseKeys.clear();
  c->lastAttachedKey = nullptr;

  if (c->dmabufFeedback) {
    wl_proxy_destroy(c->dmabufFeedback);
    c->dmabufFeedback = nullptr;
  }
  if (c->seatKeyboard) {
    wl_proxy_destroy(c->seatKeyboard);
    c->seatKeyboard = nullptr;
  }
  if (c->seatPointer) {
    wl_proxy_destroy(c->seatPointer);
    c->seatPointer = nullptr;
  }
  if (c->seatTouch) {
    wl_proxy_destroy(c->seatTouch);
    c->seatTouch = nullptr;
  }
  destroyProxy(c->compositor);
  destroyProxy(c->xdgWmBase);
  destroyProxy(c->seat);
  destroyProxy(c->dmabuf);
  destroyProxy(c->viewporter);
  destroyProxy(c->subcompositor);
  destroyProxy(c->decoration);
  destroyProxy(c->presentation);
  destroyProxy(c->drmSyncobj);
  destroyProxy(c->fractionalScaleMgr);

  wl_display_flush(c->display.Get());  // push destructor requests to the parent
  c->registry.Reset();  // before disconnect: touches display internals

  // Restore the default SIGUSR2 disposition BEFORE invalidating/closing the wake
  // fd, so the handler can no longer be entered and race the close (a stale fd
  // number could otherwise be reused and written to). WstGLTerm has already
  // joined the dispatch thread, so nothing else consumes the fd.
  if (g_statsHandlerInstalled) {
    struct sigaction sa {};
    sa.sa_handler = SIG_DFL;
    sigaction(SIGUSR2, &sa, nullptr);
    g_statsHandlerInstalled = false;
  }
  g_wakeFd.store(-1, std::memory_order_release);  // stop the signal handler
  if (c->wakeFd >= 0)
    close(c->wakeFd);
  if (c->queue)
    wl_event_queue_destroy(c->queue);

  if (g_ctx == c)
    g_ctx = nullptr;

  delete c;  // DisplayHandle dtor disconnects last
}

void* WstGLCreateNativeWindow(WstGLCtx* ctx, int /*x*/, int /*y*/, int width,
                              int height) {
  auto* c = reinterpret_cast<WstGLCtxImpl*>(ctx);
  if (!c || width <= 0 || height <= 0) {
    WGL_ERR("CreateNativeWindow: bad args (%dx%d)", width, height);
    return nullptr;
  }

  auto* w = new NativeWindow();
  w->ctx = c;
  w->width = width;
  w->height = height;
  c->logicalW.store(width, std::memory_order_relaxed);   // A5: logical size
  c->logicalH.store(height, std::memory_order_relaxed);

  // A helper to tear down and bail out on any failure before the window maps.
  // Proxies are torn down under dispatchLock since the dispatch thread is live.
  auto fail = [&](const char* msg) -> void* {
    WGL_ERR("CreateNativeWindow: %s", msg);
    {
      std::lock_guard<std::mutex> d(c->dispatchLock);
      teardownWindowProxies(w);
    }
    delete w;
    return nullptr;
  };

  // wl_compositor.create_surface -> wl_surface.
  w->surface = wl_proxy_marshal_flags(
      c->compositor.proxy, wl_compositor_traits::Op::CreateSurface,
      &wl_surface_traits::wl_iface(),
      wl_proxy_get_version(c->compositor.proxy), 0, nullptr);
  if (!w->surface)
    return fail("create_surface failed");

  // xdg_wm_base.get_xdg_surface(surface) -> xdg_surface.
  w->xdgSurface = wl_proxy_marshal_flags(
      c->xdgWmBase.proxy, xdg_wm_base_traits::Op::GetXdgSurface,
      &xdg_surface_traits::wl_iface(), wl_proxy_get_version(c->xdgWmBase.proxy),
      0, nullptr, w->surface);
  if (!w->xdgSurface)
    return fail("get_xdg_surface failed");
  wl_proxy_add_listener(w->xdgSurface, (void (**)(void))kXdgSurfaceListener, w);

  // xdg_surface.get_toplevel -> xdg_toplevel.
  w->xdgToplevel = wl_proxy_marshal_flags(
      w->xdgSurface, xdg_surface_traits::Op::GetToplevel,
      &xdg_toplevel_traits::wl_iface(), wl_proxy_get_version(w->xdgSurface), 0,
      nullptr);
  if (!w->xdgToplevel)
    return fail("get_toplevel failed");
  wl_proxy_add_listener(w->xdgToplevel, (void (**)(void))kXdgToplevelListener, w);

  const uint32_t tv = wl_proxy_get_version(w->xdgToplevel);
  wl_proxy_marshal_flags(w->xdgToplevel, xdg_toplevel_traits::Op::SetAppId,
                         nullptr, tv, 0, "com.groundplane.westeros");
  const char* title = getenv("WSTGL_TITLE");
  wl_proxy_marshal_flags(w->xdgToplevel, xdg_toplevel_traits::Op::SetTitle,
                         nullptr, tv, 0,
                         (title && title[0]) ? title : "Westeros");

  // Fixed geometry (min == max) pins the toplevel to the requested size unless
  // WSTGL_RESIZABLE is set, in which case the parent may resize it and we honor
  // the configure. WSTGL_FULLSCREEN asks the parent to fullscreen us (which then
  // configures us at the output size).
  const char* rz = getenv("WSTGL_RESIZABLE");
  w->resizable = rz && rz[0] == '1';
  if (!w->resizable) {
    wl_proxy_marshal_flags(w->xdgToplevel, xdg_toplevel_traits::Op::SetMinSize,
                           nullptr, tv, 0, width, height);
    wl_proxy_marshal_flags(w->xdgToplevel, xdg_toplevel_traits::Op::SetMaxSize,
                           nullptr, tv, 0, width, height);
  }
  if (const char* fs = getenv("WSTGL_FULLSCREEN"); fs && fs[0] == '1')
    wl_proxy_marshal_flags(w->xdgToplevel, xdg_toplevel_traits::Op::SetFullscreen,
                           nullptr, tv, 0, nullptr);

  // Request server-side decorations when the parent offers them; the configure
  // reply (handled on the dispatch thread) may downgrade to client-side, which
  // we tolerate by proceeding undecorated.
  if (c->decoration.proxy) {
    w->decoration = wl_proxy_marshal_flags(
        c->decoration.proxy,
        zxdg_decoration_manager_v1_traits::Op::GetToplevelDecoration,
        &zxdg_toplevel_decoration_v1_traits::wl_iface(),
        wl_proxy_get_version(c->decoration.proxy), 0, nullptr, w->xdgToplevel);
    if (w->decoration) {
      wl_proxy_add_listener(w->decoration,
                            (void (**)(void))kDecorationListener, w);
      wl_proxy_marshal_flags(w->decoration,
                             zxdg_toplevel_decoration_v1_traits::Op::SetMode,
                             nullptr, wl_proxy_get_version(w->decoration), 0,
                             kDecoModeServerSide);
    }
  }

  // Initial commit with no buffer (xdg protocol requirement), then flush so the
  // parent sends the first configure. The dispatch thread acks it and signals.
  wl_proxy_marshal_flags(w->surface, wl_surface_traits::Op::Commit, nullptr,
                         wl_proxy_get_version(w->surface), 0);
  wl_display_flush(c->display.Get());

  const char* toEnv = getenv("WSTGL_CONFIGURE_TIMEOUT_MS");
  const int toMs = toEnv ? atoi(toEnv) : 2000;
  {
    std::unique_lock<std::mutex> lk(w->m);
    if (!w->cv.wait_for(lk, std::chrono::milliseconds(toMs),
                        [w] { return w->configured || w->closed; })) {
      lk.unlock();
      return fail("timed out waiting for first xdg configure");
    }
    if (w->closed) {
      lk.unlock();
      return fail("parent closed the toplevel before it mapped");
    }
  }

  w->eglWindow = wl_egl_window_create(reinterpret_cast<wl_surface*>(w->surface),
                                      width, height);
  if (!w->eglWindow)
    return fail("wl_egl_window_create failed");

  {
    std::lock_guard<std::mutex> g(g_ctxLock);
    c->window = std::shared_ptr<NativeWindow>(w);  // single toplevel
  }

  // Ask the parent for per-surface dmabuf feedback: for a scanout-candidate
  // toplevel it returns a scanout-flagged tranche, upgrading the FormatTable's
  // scanout eligibility beyond the default feedback. The events arrive on the
  // dispatch thread and mark the FormatTable dirty for the next query.
  if (c->dmabuf.proxy && c->dmabuf.version >= 4) {
    w->surfaceFeedback = wl_proxy_marshal_flags(
        c->dmabuf.proxy, zwp_linux_dmabuf_v1_traits::Op::GetSurfaceFeedback,
        &zwp_linux_dmabuf_feedback_v1_traits::wl_iface(),
        wl_proxy_get_version(c->dmabuf.proxy), 0, nullptr, w->surface);
    if (w->surfaceFeedback)
      wl_proxy_add_listener(w->surfaceFeedback,
                            (void (**)(void))kDmabufFeedbackListener, c);
  }

  // Fractional scale (A5): only when we can also present physical->logical with a
  // wp_viewport. Create the viewport with destination = logical size (identity
  // until a scale != 1 resizes the compositor to physical), then subscribe to
  // the parent's preferred scale.
  if (c->fractionalScaleMgr.proxy && c->viewporter.proxy) {
    w->toplevelViewport = wl_proxy_marshal_flags(
        c->viewporter.proxy, wp_viewporter_traits::Op::GetViewport,
        &wp_viewport_traits::wl_iface(),
        wl_proxy_get_version(c->viewporter.proxy), 0, nullptr, w->surface);
    if (w->toplevelViewport)
      wl_proxy_marshal_flags(w->toplevelViewport,
                             wp_viewport_traits::Op::SetDestination, nullptr,
                             wl_proxy_get_version(w->toplevelViewport), 0, width,
                             height);
    w->fractionalScale = wl_proxy_marshal_flags(
        c->fractionalScaleMgr.proxy,
        wp_fractional_scale_manager_v1_traits::Op::GetFractionalScale,
        &wp_fractional_scale_v1_traits::wl_iface(),
        wl_proxy_get_version(c->fractionalScaleMgr.proxy), 0, nullptr,
        w->surface);
    if (w->fractionalScale)
      wl_proxy_add_listener(w->fractionalScale,
                            (void (**)(void))kFractionalScaleListener, c);
  }

  // Configured, not yet visibly mapped: the toplevel maps once the renderer
  // attaches its first buffer (via the EGL swap path, added later).
  WGL_LOG(1, "native window configured %dx%d, wl_egl_window %p", width, height,
          static_cast<void*>(w->eglWindow));
  return w->eglWindow;
}

void WstGLDestroyNativeWindow(WstGLCtx* ctx, void* nativeWindow) {
  auto* c = reinterpret_cast<WstGLCtxImpl*>(ctx);
  if (!c || !nativeWindow)
    return;

  // Detach the window from the context under g_ctxLock so no new operation can
  // pick it up, keeping our own ref so the struct stays alive through teardown.
  std::shared_ptr<NativeWindow> w;
  {
    std::lock_guard<std::mutex> g(g_ctxLock);
    if (!c->window || c->window->eglWindow != nativeWindow) {
      WGL_LOG(1, "DestroyNativeWindow: unknown window %p", nativeWindow);
      return;
    }
    w = std::move(c->window);
    c->window = nullptr;
  }

  // Take opMutex and mark torndown before destroying any proxy, so an in-flight
  // render-thread operation either finishes first or bails on the flag rather
  // than marshalling on a freed proxy. Mesa's wl_egl_window is client-side; the
  // wl proxies are torn down while the dispatch thread is quiesced.
  std::lock_guard<std::mutex> op(w->opMutex);
  w->torndown = true;
  if (w->eglWindow) {
    wl_egl_window_destroy(w->eglWindow);
    w->eglWindow = nullptr;
  }
  {
    std::lock_guard<std::mutex> d(c->dispatchLock);
    teardownWindowProxies(w.get());
  }
  wl_display_flush(c->display.Get());
}

// Pixmap path is not supported on the Wayland backend; render-gl callers
// tolerate false/0 and fall back.
bool WstGLGetNativePixmap(WstGLCtx*, void*, void**) { return false; }
void WstGLGetNativePixmapDimensions(WstGLCtx*, void*, int*, int*) {}
void* WstGLGetEGLNativePixmap(WstGLCtx*, void*) { return nullptr; }
void WstGLReleaseNativePixmap(WstGLCtx*, void*) {}

// ── wstgl-wayland.h extensions ──────────────────────────────────────────────

void WstGLSetShutdownCallback(WstGLCtx* /*ctx*/, WstGLShutdownCallback cb,
                              void* userData) {
  // Process-scoped: the single nested compositor's toplevel drives it, and the
  // runner registers it before render-gl creates the context. Accepts a null
  // context so it can be called before WstGLInit.
  std::lock_guard<std::mutex> lk(g_shutdownLock);
  g_shutdownCb = cb;
  g_shutdownData = userData;
}

WstGLShutdownReason WstGLGetShutdownReason(WstGLCtx* /*ctx*/) {
  // Process-scoped so it survives the context teardown the runner does before
  // reading it.
  return static_cast<WstGLShutdownReason>(
      g_shutdownReason.load(std::memory_order_acquire));
}

void WstGLSetTierMax(WstGLCtx*, int /*tierMax*/) {
  // Tier control lands with the renderer module; no-op in the provider core.
}

int WstGLGetStatsJson(WstGLCtx* ctx, char* buf, int bufLen) {
  auto* c = reinterpret_cast<WstGLCtxImpl*>(ctx);
  if (!c) {
    if (buf && bufLen > 0)
      buf[0] = '\0';
    return 1;
  }
  return formatStatsJson(c, buf, bufLen);
}

// A null ctx means "the current context": the single-instance provider, so the
// renderer module can query without holding a WstGLCtx handle. The context
// outlives these queries in practice (they happen during active compositing,
// well before WstGLTerm).
static WstGLCtxImpl* resolveCtx(WstGLCtx* ctx) {
  if (ctx)
    return reinterpret_cast<WstGLCtxImpl*>(ctx);
  std::lock_guard<std::mutex> g(g_ctxLock);
  return g_ctx;
}

// A ref-counted handle to the current toplevel, taken under g_ctxLock so a
// concurrent teardown cannot free it while the caller uses it. The caller then
// takes the window's opMutex and re-checks torndown before touching its proxies.
static std::shared_ptr<NativeWindow> lockedWindow(WstGLCtxImpl* c) {
  std::lock_guard<std::mutex> g(g_ctxLock);
  return c ? c->window : nullptr;
}

WstGLDmabufFormatsHandle WstGLAcquireDmabufFormats(
    WstGLCtx* ctx, const WstGLDmabufFormat** formats, int* count) {
  if (formats)
    *formats = nullptr;
  if (count)
    *count = 0;
  WstGLCtxImpl* c = resolveCtx(ctx);
  if (!c)
    return nullptr;
  std::shared_ptr<const FormatSnapshot> snap = currentFormatSnapshot(c);
  if (!snap || snap->formats.empty())
    return nullptr;
  if (formats)
    *formats = snap->formats.data();
  if (count)
    *count = static_cast<int>(snap->formats.size());
  // Hand the caller an owning reference; the snapshot stays alive until release,
  // even if the table is rebuilt on another thread meanwhile.
  return reinterpret_cast<WstGLDmabufFormatsHandle>(
      new std::shared_ptr<const FormatSnapshot>(std::move(snap)));
}

void WstGLReleaseDmabufFormats(WstGLDmabufFormatsHandle handle) {
  delete reinterpret_cast<std::shared_ptr<const FormatSnapshot>*>(handle);
}

uint64_t WstGLGetDmabufMainDevice(WstGLCtx* ctx) {
  WstGLCtxImpl* c = resolveCtx(ctx);
  if (!c)
    return 0;
  std::lock_guard<std::mutex> lk(c->feedbackMutex);
  return c->feedback.mainDevice;
}

bool WstGLPassthroughDmabuf(WstGLCtx* ctx, void* key, uint32_t format,
                            uint64_t modifier, int width, int height,
                            int planeCount, const int* fds,
                            const uint32_t* offsets, const uint32_t* strides) {
  WstGLCtxImpl* c = resolveCtx(ctx);
  if (!c || !c->dmabuf.proxy || planeCount <= 0)
    return false;
  std::shared_ptr<NativeWindow> win = lockedWindow(c);
  if (!win)
    return false;
  std::lock_guard<std::mutex> op(win->opMutex);
  if (win->torndown)
    return false;

  wl_proxy* buf = nullptr;
  {
    std::lock_guard<std::mutex> lk(c->bridgeMutex);
    const auto it = c->bridgeCache.find(key);
    if (it != c->bridgeCache.end()) {
      buf = it->second;  // reuse the cached parent buffer for this client buffer
    } else {
      buf = bridgeCreateParentBuffer(c, format, modifier, width, height,
                                     planeCount, fds, offsets, strides);
      if (buf) {
        c->bridgeCache[key] = buf;
        c->parentToKey[buf] = key;
      }
    }
    if (buf) {
      promoteDeferredReleaseLocked(c, key);
      c->lastAttachedKey = key;  // this frame's buffer is the attached one
    }
  }
  if (!buf)
    return false;
  win->pendingPassthrough = buf;
  win->passW = width;
  win->passH = height;
  return true;
}

void WstGLReleaseBridgedBuffer(WstGLCtx* ctx, void* key) {
  WstGLCtxImpl* c = resolveCtx(ctx);
  if (!c)
    return;
  std::lock_guard<std::mutex> lk(c->bridgeMutex);
  const auto it = c->bridgeCache.find(key);
  if (it != c->bridgeCache.end()) {
    if (it->second) {
      c->parentToKey.erase(it->second);
      wl_proxy_destroy(it->second);
    }
    c->bridgeCache.erase(it);
  }
  if (c->lastAttachedKey == key)
    c->lastAttachedKey = nullptr;
  c->deferredReleaseKeys.erase(key);
  c->releasedKeys.erase(
      std::remove(c->releasedKeys.begin(), c->releasedKeys.end(), key),
      c->releasedKeys.end());
}

int WstGLDrainReleasedBuffers(WstGLCtx* ctx, void** keys, int maxKeys) {
  WstGLCtxImpl* c = resolveCtx(ctx);
  if (!c || !keys || maxKeys <= 0)
    return 0;
  std::lock_guard<std::mutex> lk(c->bridgeMutex);
  const int n = static_cast<int>(c->releasedKeys.size()) < maxKeys
                    ? static_cast<int>(c->releasedKeys.size())
                    : maxKeys;
  for (int i = 0; i < n; ++i)
    keys[i] = c->releasedKeys[i];
  c->releasedKeys.erase(c->releasedKeys.begin(), c->releasedKeys.begin() + n);
  return n;
}

bool WstGLSetVideoSurface(WstGLCtx* ctx, void* key, int x, int y, int width,
                          int height, uint32_t format, uint64_t modifier,
                          int planeCount, const int* fds,
                          const uint32_t* offsets, const uint32_t* strides) {
  WstGLCtxImpl* c = resolveCtx(ctx);
  if (!c || !c->subcompositor.proxy || !c->dmabuf.proxy || planeCount <= 0)
    return false;
  std::shared_ptr<NativeWindow> win = lockedWindow(c);
  if (!win)
    return false;
  std::lock_guard<std::mutex> op(win->opMutex);
  NativeWindow* w = win.get();
  if (w->torndown || !w->surface)
    return false;

  // Lazily create the video surface + a subsurface placed below the composite.
  // Placement (place_below, set_position) is applied on the toplevel's next
  // commit; set_desync lets the video buffer commit independently of it.
  if (!w->videoSurface) {
    w->videoSurface = wl_proxy_marshal_flags(
        c->compositor.proxy, wl_compositor_traits::Op::CreateSurface,
        &wl_surface_traits::wl_iface(),
        wl_proxy_get_version(c->compositor.proxy), 0, nullptr);
    if (!w->videoSurface)
      return false;
    w->videoSubsurface = wl_proxy_marshal_flags(
        c->subcompositor.proxy, wl_subcompositor_traits::Op::GetSubsurface,
        &wl_subsurface_traits::wl_iface(),
        wl_proxy_get_version(c->subcompositor.proxy), 0, nullptr, w->videoSurface,
        w->surface);
    if (!w->videoSubsurface)
      return false;
    const uint32_t sv = wl_proxy_get_version(w->videoSubsurface);
    wl_proxy_marshal_flags(w->videoSubsurface,
                           wl_subsurface_traits::Op::PlaceBelow, nullptr, sv, 0,
                           w->surface);
    wl_proxy_marshal_flags(w->videoSubsurface,
                           wl_subsurface_traits::Op::SetDesync, nullptr, sv, 0);
    if (c->viewporter.proxy)
      w->videoViewport = wl_proxy_marshal_flags(
          c->viewporter.proxy, wp_viewporter_traits::Op::GetViewport,
          &wp_viewport_traits::wl_iface(),
          wl_proxy_get_version(c->viewporter.proxy), 0, nullptr, w->videoSurface);
    w->videoState = NativeWindow::VideoState::Reserved;
  }

  wl_proxy* buf = nullptr;
  {
    std::lock_guard<std::mutex> lk(c->bridgeMutex);
    const auto it = c->bridgeCache.find(key);
    if (it != c->bridgeCache.end()) {
      buf = it->second;
    } else {
      buf = bridgeCreateParentBuffer(c, format, modifier, width, height,
                                     planeCount, fds, offsets, strides);
      if (buf) {
        c->bridgeCache[key] = buf;
        c->parentToKey[buf] = key;
      }
    }
    if (buf) {
      promoteDeferredReleaseLocked(c, key);
      c->lastAttachedKey = key;
    }
  }
  if (!buf)
    return false;

  // Position/scale the subsurface, attach the video buffer, and commit it
  // (desync -> applies now; visible once the toplevel commit applies placement).
  wl_proxy_marshal_flags(w->videoSubsurface,
                         wl_subsurface_traits::Op::SetPosition, nullptr,
                         wl_proxy_get_version(w->videoSubsurface), 0, x, y);
  if (w->videoViewport)
    wl_proxy_marshal_flags(w->videoViewport, wp_viewport_traits::Op::SetDestination,
                           nullptr, wl_proxy_get_version(w->videoViewport), 0,
                           width, height);
  const uint32_t vv = wl_proxy_get_version(w->videoSurface);
  wl_proxy_marshal_flags(w->videoSurface, wl_surface_traits::Op::Attach, nullptr,
                         vv, 0, buf, 0, 0);
  wl_proxy_marshal_flags(w->videoSurface, wl_surface_traits::Op::Damage, nullptr,
                         vv, 0, 0, 0, width, height);
  // Explicit sync: with a syncobj manager present, gate this dmabuf
  // commit on acquire/release points; otherwise implicit dmabuf reservations
  // order it (no behavior change).
  if (explicitSyncEnabled(c) && ensureExplicitSync(c, w, w->videoSurface))
    applyExplicitSync(c, w, fds[0]);
  wl_proxy_marshal_flags(w->videoSurface, wl_surface_traits::Op::Commit, nullptr,
                         vv, 0);
  wl_display_flush(c->display.Get());
  w->videoState = NativeWindow::VideoState::Active;
  return true;
}

void WstGLHideVideoSurface(WstGLCtx* ctx) {
  WstGLCtxImpl* c = resolveCtx(ctx);
  if (!c)
    return;
  std::shared_ptr<NativeWindow> win = lockedWindow(c);
  if (!win)
    return;
  std::lock_guard<std::mutex> op(win->opMutex);
  NativeWindow* w = win.get();
  if (w->torndown || !w->videoSurface)
    return;
  // Detach: attach a null buffer and commit. The subsurface stays (Draining)
  // for quick reuse; the composite may fill the hole again.
  const uint32_t vv = wl_proxy_get_version(w->videoSurface);
  wl_proxy_marshal_flags(w->videoSurface, wl_surface_traits::Op::Attach, nullptr,
                         vv, 0, nullptr, 0, 0);
  wl_proxy_marshal_flags(w->videoSurface, wl_surface_traits::Op::Commit, nullptr,
                         vv, 0);
  wl_display_flush(c->display.Get());
  w->videoState = NativeWindow::VideoState::Draining;
}

int WstGLDrainInput(WstGLCtx* ctx, WstGLInputEvent* events, int maxEvents) {
  WstGLCtxImpl* c = resolveCtx(ctx);
  if (!c || !events || maxEvents <= 0)
    return 0;
  std::lock_guard<std::mutex> lk(c->inputMutex);
  const int n = static_cast<int>(c->inputQueue.size()) < maxEvents
                    ? static_cast<int>(c->inputQueue.size())
                    : maxEvents;
  for (int i = 0; i < n; ++i)
    events[i] = c->inputQueue[i];
  c->inputQueue.erase(c->inputQueue.begin(), c->inputQueue.begin() + n);
  return n;
}

int WstGLDrainTouchFrame(WstGLCtx* ctx, WstGLTouchPoint* points, int maxPoints) {
  WstGLCtxImpl* c = resolveCtx(ctx);
  if (!c || !points || maxPoints <= 0)
    return -1;
  std::lock_guard<std::mutex> lk(c->touchMutex);
  if (c->touchFrames.empty())
    return -1;
  const std::vector<WstGLTouchPoint>& frame = c->touchFrames.front();
  const int n = static_cast<int>(frame.size()) < maxPoints
                    ? static_cast<int>(frame.size())
                    : maxPoints;
  for (int i = 0; i < n; ++i)
    points[i] = frame[i];
  c->touchFrames.erase(c->touchFrames.begin());
  return n;
}

bool WstGLGetPendingResize(WstGLCtx* ctx, int* width, int* height) {
  WstGLCtxImpl* c = resolveCtx(ctx);
  if (!c || !c->resizePending.exchange(false, std::memory_order_acquire))
    return false;
  if (width)
    *width = c->pendingResizeW.load(std::memory_order_relaxed);
  if (height)
    *height = c->pendingResizeH.load(std::memory_order_relaxed);
  return true;
}

// ==========================================================================
// EGL interposers. Real symbols resolved via RTLD_NEXT; the renderer
// links -lwesteros_gl before -lEGL so these shadow the real entry points.
// ==========================================================================

EGLDisplay eglGetDisplay(EGLNativeDisplayType display_id) {
  static auto real = reinterpret_cast<EGLDisplay (*)(EGLNativeDisplayType)>(
      dlsym(RTLD_NEXT, "eglGetDisplay"));

  std::lock_guard<std::mutex> g(g_ctxLock);
  // Redirect Westeros's eglGetDisplay(EGL_DEFAULT_DISPLAY) onto the parent
  // Wayland connection so Mesa's wayland-egl platform drives our toplevel.
  if (g_ctx && display_id == EGL_DEFAULT_DISPLAY) {
    auto getPlatform = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
        eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (getPlatform) {
      EGLDisplay d = getPlatform(EGL_PLATFORM_WAYLAND_KHR, g_ctx->display.Get(),
                                 nullptr);
      g_ctx->eglDisplay = d;
      // The FormatTable needs this display to build; a query that ran before now
      // could not complete, so force a rebuild on the next one.
      g_ctx->formatTableDirty.store(true, std::memory_order_release);
      WGL_LOG(1, "eglGetDisplay -> wayland platform display %p",
              static_cast<void*>(d));
      return d;
    }
    WGL_ERR("eglGetPlatformDisplayEXT unavailable; falling through");
  }
  return real ? real(display_id) : EGL_NO_DISPLAY;
}

EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval) {
  static auto real = reinterpret_cast<EGLBoolean (*)(EGLDisplay, EGLint)>(
      dlsym(RTLD_NEXT, "eglSwapInterval"));
  // Frame pacing is the provider's (added later); never let Mesa block on the
  // parent's frame callbacks -- an occluded window would stall the render thread
  // and, with it, Westeros client dispatch.
  if (interval != 0)
    WGL_LOG(2, "eglSwapInterval(%d) forced to 0", interval);
  return real ? real(dpy, 0) : EGL_FALSE;
}

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
  static auto real = reinterpret_cast<EGLBoolean (*)(EGLDisplay, EGLSurface)>(
      dlsym(RTLD_NEXT, "eglSwapBuffers"));
  if (!real)
    return EGL_FALSE;

  // Take a ref-counted handle to the window under g_ctxLock, then release
  // g_ctxLock immediately so the pace wait and the real swap below do NOT hold
  // it -- an occluded frame must not block client-thread dmabuf negotiation
  // (which only takes g_ctxLock briefly). The window's opMutex, held across the
  // rest of the body, provides lifetime safety instead: teardown takes it before
  // freeing the proxies, and the shared_ptr keeps the struct alive meanwhile.
  WstGLCtxImpl* c = nullptr;
  std::shared_ptr<NativeWindow> win;
  {
    std::lock_guard<std::mutex> g(g_ctxLock);
    c = g_ctx;
    if (c)
      win = c->window;
  }
  if (!c || !win)
    return real(dpy, surface);  // nothing to pace against yet

  std::lock_guard<std::mutex> op(win->opMutex);
  NativeWindow* w = win.get();
  if (w->torndown || !w->surface)
    return real(dpy, surface);

  wl_proxy* passthrough = nullptr;
  int passW = 0, passH = 0;
  {
    std::unique_lock<std::mutex> lk(w->paceMutex);
    // Pace on the previous commit's frame callback; on occlusion the callback
    // never comes, so time out and proceed (~1/timeout Hz heartbeat) instead of
    // stalling the render thread and, with it, Westeros client dispatch.
    if (!w->frameReady) {
      c->stats.paceWaits.fetch_add(1, std::memory_order_relaxed);
      if (!w->paceCv.wait_for(lk, std::chrono::milliseconds(c->frameTimeoutMs),
                              [w] { return w->frameReady; }))
        c->stats.paceTimeouts.fetch_add(1, std::memory_order_relaxed);
    }
    w->frameReady = false;
    // Arm the frame callback and (if bound) presentation feedback BEFORE the
    // commit, so both ride the same commit whether we composite or pass through.
    armFrameCallbackLocked(w);
    const uint64_t commitNs =
        nowNs(c->presentationClock.load(std::memory_order_relaxed));
    armPresentationFeedbackLocked(w, c, commitNs);
    passthrough = w->pendingPassthrough;
    w->pendingPassthrough = nullptr;
    passW = w->passW;
    passH = w->passH;
  }

  // Tier 2: attach the client dmabuf straight to the toplevel and skip the GL
  // composite. Mesa's swapchain is left untouched; the next Tier 0 frame's real
  // swap re-attaches its own buffer and resumes normally.
  if (passthrough) {
    const uint32_t sver = wl_proxy_get_version(w->surface);
    wl_proxy_marshal_flags(w->surface, wl_surface_traits::Op::Attach, nullptr,
                           sver, 0, passthrough, 0, 0);
    wl_proxy_marshal_flags(w->surface, wl_surface_traits::Op::Damage, nullptr,
                           sver, 0, 0, 0, passW, passH);
    wl_proxy_marshal_flags(w->surface, wl_surface_traits::Op::Commit, nullptr,
                           sver, 0);
    wl_display_flush(c->display.Get());
    c->stats.frames.fetch_add(1, std::memory_order_relaxed);
    c->stats.tier2.fetch_add(1, std::memory_order_relaxed);
    return EGL_TRUE;
  }

  const EGLBoolean ok = real(dpy, surface);
  c->stats.frames.fetch_add(1, std::memory_order_relaxed);
  return ok;
}

}  // extern "C"
