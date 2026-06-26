// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
// clang-format off
/*
 * westeros-gl-drm.cpp
 *
 * A DRM/KMS implementation of the Westeros graphics backend (libwesteros_gl.so),
 * built on drm-cxx for the DRM side and GBM + EGL for the scanout/present side.
 *
 * ============================================================================
 * ARCHITECTURE  (why this is also an LD_PRELOAD shim)
 * ============================================================================
 * Westeros's GL renderer does its OWN EGL setup. In DRM-master mode it calls:
 *
 *     eglGetDisplay(EGL_DEFAULT_DISPLAY)                  (render-gl.cpp:1813)
 *     eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)nativeWindow, ...)
 *     eglSwapBuffers(dpy, surf)                           (per frame)
 *
 * where `nativeWindow` is whatever WstGLCreateNativeWindow returned. For GBM that
 * native window must be a `struct gbm_surface*`. But two things still have to be
 * injected that Westeros never does itself:
 *
 *   1. eglGetDisplay(EGL_DEFAULT_DISPLAY) must resolve to OUR gbm device's
 *      EGLDisplay (eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm)). Stock EGL
 *      has no idea which /dev/dri/cardN we modeset.
 *   2. After eglSwapBuffers, somebody must lock the gbm front buffer, wrap it in
 *      a KMS framebuffer, and modeset/page-flip the CRTC to it. EGL/GBM does NOT
 *      auto-present.
 *
 * The RDK libwesteros_gl solves both by being LD_PRELOAD'ed
 * (runtime-conf.txt:17) and interposing eglGetDisplay / eglCreateWindowSurface /
 * eglSwapBuffers. We do the same here. The interposers are thin; all DRM state
 * lives on the WstGLCtx created by WstGLInit.
 *
 * ============================================================================
 * PRESENT MODEL  (async, non-blocking)
 * ============================================================================
 * eglSwapBuffers does NOT block on vblank. The initial frame does a one-time
 * drmModeSetCrtc; subsequent frames arm a non-blocking drmModePageFlip and
 * return immediately. A dedicated thread runs a drm::PageFlip dispatcher and,
 * on each verified flip-complete, releases the previously-displayed buffer and
 * arms any frame that was queued while the flip was in flight (mailbox-style:
 * at most one queued frame, newest wins). A buffer is reclaimed ONLY after its
 * successor is confirmed on screen, so the scanout buffer is never recycled
 * mid-display. Back-pressure is the gbm swap chain: if the renderer outruns the
 * display, lock_front_buffer blocks until the dispatcher frees one.
 *
 * Scanout buffers and the gbm device/surface are drm::gbm RAII types
 * (GbmDevice / Surface / Buffer): a Surface-locked Buffer releases its bo on
 * destruction, so the mailbox slots are std::optional<Buffer> and teardown is
 * implicit. drm-cxx does NOT build a KMS FB for surface-locked buffers, so
 * addFb() does that here -- modifier-aware and multi-planar via
 * drmModeAddFB2WithModifiers, cached in the bo's user data.
 *
 * Locking: g_ctxLock guards the g_ctx pointer + lifetime (held across an
 * interposer body); ctx->lock guards per-window present state and is taken
 * briefly by both the render thread (arm) and the dispatch thread (complete) --
 * never across the blocking lock_front_buffer or dispatch() wait. The dispatch
 * thread never takes g_ctxLock, so render(g_ctxLock->ctx->lock) and
 * dispatch(ctx->lock) cannot invert.
 *
 * ============================================================================
 * SCOPE OF THIS SCAFFOLD
 * ============================================================================
 *  - Graphics only. The video-plane (wl_vpc) pixmap path is stubbed.
 *  - drm-cxx: device open + caps (Device), the gbm device/surface/buffer
 *    (drm::gbm), and the PageFlip dispatcher. Connector/CRTC/mode discovery and
 *    FB creation use libdrm directly; TODO: drm::display enumeration and
 *    drm::scene::LayerScene.
 *  - Legacy drmModeSetCrtc/drmModePageFlip arming (single CRTC). Migrate to
 *    atomic for multi-plane / the wl_vpc video path.
 *  - The gbm surface is created without explicit modifiers; addFb() honors the
 *    bo's actual modifier. TODO: gbm_surface_create_with_modifiers2 negotiated
 *    against EGL-advertised modifiers.
 *
 * Build: see meson.build. Needs drm-cxx, libgbm, libdrm, EGL, GLESv2.
 */
// clang-format on

#include "westeros-gl.h"

#include <drm-cxx/core/device.hpp>
#include <drm-cxx/gbm/buffer.hpp>
#include <drm-cxx/gbm/device.hpp>
#include <drm-cxx/gbm/surface.hpp>
#include <drm-cxx/modeset/page_flip.hpp>
#include <drm-cxx/session/seat.hpp>

#include <drm_fourcc.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <dlfcn.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>

namespace {

// secure_getenv: ignore the environment when running with elevated privileges
// (set*id / capabilities). This backend takes DRM master and is often run from
// a privileged context, so env-controlled paths must not be trusted there.
const char* secureEnv(const char* name) {
#if defined(__GLIBC__)
  return secure_getenv(name);
#else
  return getenv(name);
#endif
}

// Accept only a single device node directly under /dev/dri (no sub-paths or
// traversal), so WESTEROS_DRM_CARD cannot point at an arbitrary device.
bool validDriPath(const char* p) {
  static const char kPrefix[] = "/dev/dri/";
  const size_t n = sizeof(kPrefix) - 1;
  if (strncmp(p, kPrefix, n) != 0)
    return false;
  const char* rest = p + n;
  return *rest != '\0' && strchr(rest, '/') == nullptr;
}

// --------------------------------------------------------------------------
// Logging helper (gated by WESTEROS_GL_DEBUG, matching the env var convention).
// --------------------------------------------------------------------------
int g_debugLevel = [] {
  const char* e = secureEnv("WESTEROS_GL_DEBUG");
  return e ? static_cast<int>(strtol(e, nullptr, 10)) : 0;
}();
#define WGL_LOG(lvl, ...)                           \
  do {                                              \
    if (g_debugLevel >= (lvl)) {                    \
      fprintf(stderr, "westeros-gl: " __VA_ARGS__); \
      fputc('\n', stderr);                          \
    }                                               \
  } while (0)
#define WGL_ERR(...)                                     \
  do {                                                   \
    fprintf(stderr, "westeros-gl: ERROR: " __VA_ARGS__); \
    fputc('\n', stderr);                                 \
  } while (0)

// --------------------------------------------------------------------------
// Per-native-window scanout state. Guarded by ctx->lock. Move-only: the
// drm::gbm::Surface and the mailbox Buffers are RAII (releasing their bo /
// destroying the gbm_surface on destruction). Declaration order matters --
// `surface` is declared first so it is destroyed LAST, after the Buffers that
// reference it have released their bos.
// --------------------------------------------------------------------------
struct WindowState {
  drm::gbm::Surface surface;
  int width = 0;
  int height = 0;
  bool modeset = false;      // has the initial drmModeSetCrtc run?
  bool flipPending = false;  // a page flip is armed and awaiting vblank
  std::optional<drm::gbm::Buffer> boOnScreen;  // currently scanned out
  std::optional<drm::gbm::Buffer> boPending;   // flip armed; awaiting vblank
  std::optional<drm::gbm::Buffer> boNext;  // queued while a flip was inflight

  WindowState(drm::gbm::Surface s, int w, int h)
      : surface(std::move(s)), width(w), height(h) {}
};

}  // namespace

// --------------------------------------------------------------------------
// The backend context. One per device. Holds the drm-cxx Device + gbm device,
// the chosen connector/CRTC/mode, and the async-present machinery.
// --------------------------------------------------------------------------
struct WstGLCtxImpl {
  // Optional libseat session for VT-switch survival. Declared FIRST so it is
  // destroyed LAST: it owns the revocable device fd (via take_device), which
  // the gbm device, the drm Device (from_fd, non-owning) and PageFlip all
  // reference, so it must outlive them.
  std::optional<drm::session::Seat> seat;

  std::optional<drm::Device> dev;          // from_fd(seat) or open() fallback
  std::optional<drm::gbm::GbmDevice> gbm;  // gbm device on the same fd
  int drmFd = -1;

  uint32_t connectorId = 0;
  uint32_t crtcId = 0;
  drmModeModeInfo mode{};  // chosen mode
  uint32_t gbmFormat = GBM_FORMAT_XRGB8888;

  EGLDisplay eglDisplay = EGL_NO_DISPLAY;

  // Present state, guarded by `lock`.
  std::map<EGLSurface, struct gbm_surface*> eglSurfaceToGbm;
  std::map<struct gbm_surface*, WindowState> windows;
  WindowState* flipInflight = nullptr;  // window awaiting flip-complete
  bool paused = false;  // true while VT-switched away (seat disabled)
  std::mutex lock;

  // Async page-flip dispatcher (its own thread); also pumps the seat fd.
  std::optional<drm::PageFlip> pageFlip;
  std::thread presentThread;
  std::atomic<bool> presentRun{false};
};

// The process has at most one active backend context (matches RDK single-output
// model). The EGL interposers consult it under g_ctxLock.
static WstGLCtxImpl* g_ctx = nullptr;
static std::mutex g_ctxLock;

// ==========================================================================
// DRM helpers (libdrm). TODO: replace with drm::display enumeration.
// ==========================================================================
namespace {

// Pick the first connected connector, a usable CRTC, and the preferred mode.
bool chooseOutput(WstGLCtxImpl* c) {
  drmModeRes* res = drmModeGetResources(c->drmFd);
  if (!res) {
    WGL_ERR("drmModeGetResources failed");
    return false;
  }

  bool found = false;
  for (int i = 0; i < res->count_connectors && !found; ++i) {
    drmModeConnector* conn = drmModeGetConnector(c->drmFd, res->connectors[i]);
    if (!conn)
      continue;
    if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
      // Preferred mode = first PREFERRED, else mode 0 (highest).
      drmModeModeInfo chosen = conn->modes[0];
      for (int m = 0; m < conn->count_modes; ++m) {
        if (conn->modes[m].type & DRM_MODE_TYPE_PREFERRED) {
          chosen = conn->modes[m];
          break;
        }
      }
      // Find an encoder + CRTC for this connector.
      drmModeEncoder* enc = conn->encoder_id
                                ? drmModeGetEncoder(c->drmFd, conn->encoder_id)
                                : nullptr;
      uint32_t crtcId = 0;
      if (enc && enc->crtc_id) {
        crtcId = enc->crtc_id;
      } else {
        // Walk possible CRTCs of the connector's encoders.
        for (int e = 0; e < conn->count_encoders && !crtcId; ++e) {
          drmModeEncoder* en = drmModeGetEncoder(c->drmFd, conn->encoders[e]);
          if (!en)
            continue;
          for (int ci = 0; ci < res->count_crtcs; ++ci) {
            if (en->possible_crtcs & (1u << ci)) {
              crtcId = res->crtcs[ci];
              break;
            }
          }
          drmModeFreeEncoder(en);
        }
      }
      if (enc)
        drmModeFreeEncoder(enc);

      if (crtcId) {
        c->connectorId = conn->connector_id;
        c->crtcId = crtcId;
        c->mode = chosen;
        found = true;
        WGL_LOG(1, "output: connector %u crtc %u mode %s %dx%d@%d",
                c->connectorId, c->crtcId, chosen.name, chosen.hdisplay,
                chosen.vdisplay, chosen.vrefresh);
      }
    }
    drmModeFreeConnector(conn);
  }
  drmModeFreeResources(res);
  if (!found)
    WGL_ERR("no connected connector with a usable CRTC found");
  return found;
}

// KMS framebuffer for a gbm_bo, cached in the bo's user data so it is created
// once and torn down when gbm finally destroys the bo (surface teardown). Uses
// the bo's real modifier + all planes; falls back to legacy AddFB2 when the bo
// is linear / the driver lacks modifier support.
struct FbWrap {
  int drmFd;
  uint32_t fbId;
};

void boDestroyFb(struct gbm_bo* /*bo*/, void* data) {
  auto* fw = static_cast<FbWrap*>(data);
  if (fw) {
    if (fw->fbId)
      drmModeRmFB(fw->drmFd, fw->fbId);
    delete fw;
  }
}

uint32_t addFb(int drmFd, struct gbm_bo* bo) {
  if (auto* fw = static_cast<FbWrap*>(gbm_bo_get_user_data(bo)))
    return fw->fbId;

  const uint32_t width = gbm_bo_get_width(bo);
  const uint32_t height = gbm_bo_get_height(bo);
  const uint32_t format = gbm_bo_get_format(bo);
  const uint64_t modifier = gbm_bo_get_modifier(bo);
  const int planes = gbm_bo_get_plane_count(bo);

  uint32_t handles[4] = {0}, strides[4] = {0}, offsets[4] = {0};
  uint64_t modifiers[4] = {0};
  for (int i = 0; i < planes && i < 4; ++i) {
    handles[i] = gbm_bo_get_handle_for_plane(bo, i).u32;
    strides[i] = gbm_bo_get_stride_for_plane(bo, i);
    offsets[i] = gbm_bo_get_offset(bo, i);
    modifiers[i] = modifier;
  }

  uint32_t fbId = 0;
  int ret = -1;
  const bool haveModifier =
      modifier != DRM_FORMAT_MOD_INVALID && modifier != DRM_FORMAT_MOD_LINEAR;
  if (haveModifier) {
    ret = drmModeAddFB2WithModifiers(drmFd, width, height, format, handles,
                                     strides, offsets, modifiers, &fbId,
                                     DRM_MODE_FB_MODIFIERS);
    if (ret)
      WGL_LOG(1, "AddFB2WithModifiers (mod %#lx) failed: %d; trying legacy",
              (unsigned long)modifier, ret);
  }
  if (ret) {  // no modifier, or the modifier path failed/unsupported
    ret = drmModeAddFB2(drmFd, width, height, format, handles, strides, offsets,
                        &fbId, 0);
  }
  if (ret) {
    WGL_ERR("drmModeAddFB2 failed: %d", ret);
    return 0;
  }

  gbm_bo_set_user_data(bo, new FbWrap{drmFd, fbId}, boDestroyFb);
  return fbId;
}

// Arm a page flip to `buf`. MUST be called with c->lock held. On success the
// Buffer is moved into w.boPending; on failure it is dropped (its dtor releases
// the bo) and false returned.
bool armFlipLocked(WstGLCtxImpl* c, WindowState& w, drm::gbm::Buffer buf) {
  uint32_t fb = addFb(c->drmFd, buf.raw());
  if (!fb)
    return false;
  // user_data MUST be the drm::PageFlip instance: its dispatch() trampoline
  // (page_flip_handler_v2) casts the flip's user_data to PageFlip* to reach the
  // handler. The window is identified by c->flipInflight, not user_data.
  int ret = drmModePageFlip(c->drmFd, c->crtcId, fb, DRM_MODE_PAGE_FLIP_EVENT,
                            &c->pageFlip.value());
  if (ret) {
    WGL_ERR("drmModePageFlip failed: %d", ret);
    return false;
  }
  w.flipPending = true;
  w.boPending = std::move(buf);
  c->flipInflight = &w;
  return true;
}

// Render-thread present: lock the freshly-rendered front buffer and either
// modeset (first frame), arm a flip, or coalesce into the queued slot. Never
// blocks on vblank.
void armPresent(WstGLCtxImpl* c, struct gbm_surface* gs) {
  // Obtain a stable Surface reference, then lock the front buffer OUTSIDE
  // c->lock: lock_front_buffer may block when the swap chain is exhausted, and
  // the dispatch thread needs c->lock to free a buffer. (Destroying a window
  // concurrently with presenting to it is a caller error.)
  drm::gbm::Surface* surf = nullptr;
  {
    std::lock_guard<std::mutex> lk(c->lock);
    auto it = c->windows.find(gs);
    if (it == c->windows.end())
      return;
    surf = &it->second.surface;
  }

  auto locked = surf->lock_front_buffer();
  if (!locked) {
    WGL_ERR("lock_front_buffer: %s", locked.error().message().c_str());
    return;
  }
  drm::gbm::Buffer buf = std::move(*locked);

  std::lock_guard<std::mutex> lk(c->lock);
  if (c->paused)  // VT-switched away: no DRM master, drop the frame (buf
                  // releases)
    return;
  auto it = c->windows.find(gs);
  if (it == c->windows.end())  // window destroyed while unlocked; buf releases
    return;
  WindowState& w = it->second;

  if (!w.modeset) {
    uint32_t fb = addFb(c->drmFd, buf.raw());
    if (!fb)
      return;
    int ret = drmModeSetCrtc(c->drmFd, c->crtcId, fb, 0, 0, &c->connectorId, 1,
                             &c->mode);
    if (ret) {
      WGL_ERR(
          "drmModeSetCrtc failed: %d (scanout %ux%u vs mode %dx%d -- the "
          "framebuffer must cover the mode; size the output to it)",
          ret, gbm_bo_get_width(buf.raw()), gbm_bo_get_height(buf.raw()),
          c->mode.hdisplay, c->mode.vdisplay);
      return;
    }
    w.modeset = true;
    w.boOnScreen = std::move(buf);
    WGL_LOG(2, "modeset done on crtc %u fb %u", c->crtcId, fb);
    return;
  }

  if (!w.flipPending) {
    armFlipLocked(c, w, std::move(buf));
  } else {
    // A flip is already in flight: keep only the newest queued frame. Assigning
    // the optional releases the previously-queued buffer's bo.
    w.boNext = std::move(buf);
  }
}

// Dispatch-thread flip-complete handler. crtc_id is 0 for legacy events; with a
// single output that is unambiguous (use flipInflight).
void onFlipComplete(WstGLCtxImpl* c, uint32_t crtc_id) {
  std::lock_guard<std::mutex> lk(c->lock);
  WindowState* w = c->flipInflight;
  if (!w || (crtc_id != 0 && crtc_id != c->crtcId))
    return;

  // The buffer leaving the screen is now safe to recycle; the pending one is
  // up.
  w->boOnScreen.reset();
  w->boOnScreen = std::move(w->boPending);
  w->boPending.reset();
  w->flipPending = false;
  c->flipInflight = nullptr;

  // Arm any frame that arrived while the flip was in flight.
  if (w->boNext) {
    drm::gbm::Buffer next = std::move(*w->boNext);
    w->boNext.reset();
    armFlipLocked(c, *w, std::move(next));
  }
}

}  // namespace

// ==========================================================================
// EGL interposers (LD_PRELOAD). Real symbols resolved via RTLD_NEXT.
// ==========================================================================
extern "C" {

EGLDisplay eglGetDisplay(EGLNativeDisplayType display_id) {
  static auto real = reinterpret_cast<EGLDisplay (*)(EGLNativeDisplayType)>(
      dlsym(RTLD_NEXT, "eglGetDisplay"));
  if (!real) {
    WGL_ERR("dlsym(eglGetDisplay) failed");
    return EGL_NO_DISPLAY;
  }

  std::lock_guard<std::mutex> g(g_ctxLock);
  // Redirect Westeros's eglGetDisplay(EGL_DEFAULT_DISPLAY) to our gbm device.
  if (g_ctx && g_ctx->gbm && display_id == EGL_DEFAULT_DISPLAY) {
    auto getPlatform = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
        eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (getPlatform) {
      EGLDisplay d =
          getPlatform(EGL_PLATFORM_GBM_KHR, g_ctx->gbm->raw(), nullptr);
      g_ctx->eglDisplay = d;
      WGL_LOG(1, "eglGetDisplay -> gbm platform display %p", (void*)d);
      return d;
    }
    WGL_ERR("eglGetPlatformDisplayEXT unavailable; falling through");
  }
  return real(display_id);
}

EGLSurface eglCreateWindowSurface(EGLDisplay dpy,
                                  EGLConfig config,
                                  EGLNativeWindowType win,
                                  const EGLint* attrib_list) {
  static auto real = reinterpret_cast<EGLSurface (*)(
      EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint*)>(
      dlsym(RTLD_NEXT, "eglCreateWindowSurface"));
  if (!real) {
    WGL_ERR("dlsym(eglCreateWindowSurface) failed");
    return EGL_NO_SURFACE;
  }

  EGLSurface s = real(dpy, config, win, attrib_list);

  std::lock_guard<std::mutex> g(g_ctxLock);
  if (g_ctx && s != EGL_NO_SURFACE) {
    auto gs = reinterpret_cast<struct gbm_surface*>(win);
    std::lock_guard<std::mutex> lk(g_ctx->lock);
    if (g_ctx->windows.count(gs)) {
      g_ctx->eglSurfaceToGbm[s] = gs;
      WGL_LOG(2, "eglCreateWindowSurface: EGLSurface %p -> gbm_surface %p",
              (void*)s, (void*)gs);
    }
  }
  return s;
}

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
  static auto real = reinterpret_cast<EGLBoolean (*)(EGLDisplay, EGLSurface)>(
      dlsym(RTLD_NEXT, "eglSwapBuffers"));
  if (!real) {
    WGL_ERR("dlsym(eglSwapBuffers) failed");
    return EGL_FALSE;
  }

  EGLBoolean ok = real(dpy, surface);

  // g_ctxLock spans the body for lifetime safety (WstGLTerm clears g_ctx under
  // it). The dispatch thread never takes g_ctxLock, so no inversion.
  std::lock_guard<std::mutex> g(g_ctxLock);
  if (ok && g_ctx) {
    struct gbm_surface* gs = nullptr;
    {
      std::lock_guard<std::mutex> lk(g_ctx->lock);
      auto it = g_ctx->eglSurfaceToGbm.find(surface);
      if (it != g_ctx->eglSurfaceToGbm.end())
        gs = it->second;
    }
    if (gs)
      armPresent(g_ctx, gs);  // re-takes g_ctx->lock internally
  }
  return ok;
}

EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface) {
  static auto real = reinterpret_cast<EGLBoolean (*)(EGLDisplay, EGLSurface)>(
      dlsym(RTLD_NEXT, "eglDestroySurface"));
  if (!real) {
    WGL_ERR("dlsym(eglDestroySurface) failed");
    return EGL_FALSE;
  }

  // Before Mesa tears down the surface's bos, drop our holds on this window's
  // buffers and detach it from the flip dispatcher. The locks are held across
  // the real call so the dispatch thread cannot touch this gbm state while Mesa
  // destroys it (the dispatch thread never takes g_ctxLock, so no inversion).
  std::lock_guard<std::mutex> g(g_ctxLock);
  if (g_ctx) {
    std::lock_guard<std::mutex> lk(g_ctx->lock);
    auto it = g_ctx->eglSurfaceToGbm.find(surface);
    if (it != g_ctx->eglSurfaceToGbm.end()) {
      struct gbm_surface* gs = it->second;
      g_ctx->eglSurfaceToGbm.erase(it);
      auto wit = g_ctx->windows.find(gs);
      if (wit != g_ctx->windows.end()) {
        WindowState& w = wit->second;
        if (g_ctx->flipInflight == &w)
          g_ctx->flipInflight = nullptr;
        w.boNext.reset();
        w.boPending.reset();
        w.boOnScreen.reset();
        w.flipPending = false;
        w.modeset = false;
      }
    }
  }
  return real(dpy, surface);
}

}  // extern "C"  (EGL interposers)

// ==========================================================================
// WstGL API
// ==========================================================================
extern "C" {

WstGLCtx* WstGLInit(void) {
  auto* c = new WstGLCtxImpl();

  const char* card = secureEnv("WESTEROS_DRM_CARD");
  if (!card || !*card) {
    card = "/dev/dri/card0";
  } else if (!validDriPath(card)) {
    WGL_ERR("WESTEROS_DRM_CARD=%s rejected (expected /dev/dri/<node>)", card);
    delete c;
    return nullptr;
  }

  // --- acquire the DRM device --------------------------------------------
  // Prefer libseat: it hands out a revocable fd and signals VT pause/resume, so
  // the display survives VT switches. preserve_fd_across_resume keeps the SAME
  // fd across the cycle (logind/seatd revoke only the master capability), which
  // is essential here -- it keeps the gbm device and Westeros's EGL state
  // valid, so resume only has to re-modeset. Falls back to a direct open +
  // drmSetMaster when no seat backend is available (no logind/seatd, headless).
  if (auto s = drm::session::Seat::open()) {
    c->seat.emplace(std::move(*s));
    drm::session::TakeDeviceOpts opts;
    opts.preserve_fd_across_resume = true;
    if (auto h = c->seat->take_device(card, opts)) {
      c->dev.emplace(drm::Device::from_fd(h->fd));
      c->drmFd = h->fd;
      WGL_LOG(1, "acquired %s via libseat (fd %d, VT-switch aware)", card,
              h->fd);
    } else {
      WGL_LOG(1, "seat take_device(%s) failed; opening directly", card);
      c->seat.reset();
    }
  }
  if (!c->dev) {
    auto opened = drm::Device::open(card);
    if (!opened) {
      WGL_ERR("drm::Device::open(%s) failed: %s", card,
              opened.error().message().c_str());
      delete c;
      return nullptr;
    }
    c->dev.emplace(std::move(opened.value()));
    c->drmFd = c->dev->fd();
  }

  if (auto r = c->dev->enable_universal_planes(); !r)
    WGL_LOG(1, "enable_universal_planes: %s (continuing)",
            r.error().message().c_str());
  if (auto r = c->dev->enable_atomic(); !r)
    WGL_LOG(1, "enable_atomic: %s (legacy modeset path)",
            r.error().message().c_str());

  // --- choose connector / crtc / mode ------------------------------------
  if (!chooseOutput(c)) {
    delete c;
    return nullptr;
  }
  // TODO: honor WESTEROS_GL_MODE here (match against connector modes).

  // --- gbm device on the same fd -----------------------------------------
  auto gd = drm::gbm::GbmDevice::create(c->drmFd);
  if (!gd) {
    WGL_ERR("gbm device create failed: %s", gd.error().message().c_str());
    delete c;
    return nullptr;
  }
  c->gbm.emplace(std::move(gd.value()));

  // --- async page-flip dispatcher ----------------------------------------
  c->pageFlip.emplace(*c->dev);
  c->pageFlip->set_handler([c](uint32_t crtc_id, uint64_t, uint64_t) {
    onFlipComplete(c, crtc_id);
  });

  // --- VT-switch handling: pump the seat fd from the flip dispatcher and
  //     re-modeset on resume. Set up before the thread starts (add_source and
  //     dispatch must not run concurrently on the same PageFlip).
  if (c->seat) {
    c->seat->set_pause_callback([c] {
      // VT switched away: DRM master revoked. Stop scanning out; an in-flight
      // flip will never complete, so drop the flip state.
      std::lock_guard<std::mutex> lk(c->lock);
      c->paused = true;
      if (c->flipInflight) {
        c->flipInflight->flipPending = false;
        c->flipInflight = nullptr;
      }
      WGL_LOG(1, "seat paused (VT switched away)");
    });
    c->seat->set_resume_callback([c](std::string_view, int new_fd) {
      std::lock_guard<std::mutex> lk(c->lock);
      // preserve_fd keeps the same fd; adopt + rebind only if it ever changes.
      if (new_fd != c->drmFd) {
        c->drmFd = new_fd;
        c->dev.emplace(drm::Device::from_fd(new_fd));
        if (c->pageFlip)
          if (auto r = c->pageFlip->rebind(*c->dev); !r)
            WGL_LOG(1, "resume rebind: %s", r.error().message().c_str());
      }
      // Client caps and the CRTC mode are reset while inactive; restore them.
      if (c->dev) {
        if (auto r = c->dev->enable_universal_planes(); !r)
          WGL_LOG(1, "resume enable_universal_planes: %s",
                  r.error().message().c_str());
        if (auto r = c->dev->enable_atomic(); !r)
          WGL_LOG(1, "resume enable_atomic: %s", r.error().message().c_str());
      }
      for (auto& [gs, w] : c->windows) {
        w.flipPending = false;
        w.boPending.reset();
        w.boNext.reset();
        // Re-modeset now from the last-presented buffer (its FB survives on the
        // preserved fd) so the display restores even without a new frame; if
        // that fails, let the next frame re-modeset.
        w.modeset = false;
        if (w.boOnScreen) {
          uint32_t fb = addFb(c->drmFd, w.boOnScreen->raw());
          if (fb && drmModeSetCrtc(c->drmFd, c->crtcId, fb, 0, 0,
                                   &c->connectorId, 1, &c->mode) == 0)
            w.modeset = true;
        }
      }
      c->flipInflight = nullptr;
      c->paused = false;
      WGL_LOG(1, "seat resumed (display restored)");
    });
    if (int pfd = c->seat->poll_fd(); pfd >= 0) {
      if (auto r = c->pageFlip->add_source(pfd, [c] { c->seat->dispatch(); });
          !r)
        WGL_LOG(1, "seat add_source: %s", r.error().message().c_str());
    }
  }

  c->presentRun.store(true, std::memory_order_relaxed);
  c->presentThread = std::thread([c] {
    while (c->presentRun.load(std::memory_order_relaxed)) {
      // Finite timeout so shutdown is observed; timed_out is the idle case.
      auto r = c->pageFlip->dispatch(200);
      if (!r && r.error() != std::errc::timed_out)
        WGL_LOG(1, "page_flip dispatch: %s", r.error().message().c_str());
    }
  });

  bool clash = false;
  {
    std::lock_guard<std::mutex> g(g_ctxLock);
    if (g_ctx) {
      // Single-output only: refuse rather than clobber/leak the existing ctx.
      WGL_ERR("WstGLInit: a context already exists; multi-output unsupported");
      clash = true;
    } else {
      g_ctx = c;
    }
  }
  if (clash) {
    c->presentRun.store(false, std::memory_order_relaxed);
    if (c->presentThread.joinable())
      c->presentThread.join();
    delete c;  // RAII: pageFlip, gbm, dev all torn down in order
    return nullptr;
  }
  WGL_LOG(1, "WstGLInit ok on %s (fd %d)", card, c->drmFd);
  return c;
}

void WstGLTerm(WstGLCtx* ctx) {
  if (!ctx)
    return;
  {
    std::lock_guard<std::mutex> g(g_ctxLock);
    if (g_ctx == ctx)
      g_ctx = nullptr;
  }
  // Stop the dispatch thread before tearing down DRM/gbm state so no
  // flip-complete handler runs against freed buffers.
  ctx->presentRun.store(false, std::memory_order_relaxed);
  if (ctx->presentThread.joinable())
    ctx->presentThread.join();
  ctx->pageFlip.reset();
  // RAII: clearing windows releases all mailbox Buffers, then destroys each
  // Surface; gbm/dev are torn down by the WstGLCtxImpl destructor in order.
  ctx->windows.clear();
  delete ctx;
}

void* WstGLCreateNativeWindow(WstGLCtx* ctx,
                              int /*x*/,
                              int /*y*/,
                              int width,
                              int height) {
  if (!ctx || !ctx->gbm)
    return nullptr;
  if (width <= 0)
    width = ctx->mode.hdisplay;
  if (height <= 0)
    height = ctx->mode.vdisplay;

  // SCANOUT | RENDERING so EGL can render into it and KMS can scan it out.
  auto created = drm::gbm::Surface::create(
      *ctx->gbm, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
      ctx->gbmFormat, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
  if (!created) {
    WGL_ERR("gbm Surface::create(%dx%d) failed: %s", width, height,
            created.error().message().c_str());
    return nullptr;
  }
  struct gbm_surface* gs = created->raw();

  {
    std::lock_guard<std::mutex> g(ctx->lock);
    ctx->windows.try_emplace(gs, std::move(created.value()), width, height);
  }
  WGL_LOG(1, "WstGLCreateNativeWindow %dx%d -> gbm_surface %p", width, height,
          (void*)gs);
  return gs;  // becomes (EGLNativeWindowType) for eglCreateWindowSurface
}

void WstGLDestroyNativeWindow(WstGLCtx* ctx, void* nativeWindow) {
  if (!ctx || !nativeWindow)
    return;
  auto gs = reinterpret_cast<struct gbm_surface*>(nativeWindow);
  std::lock_guard<std::mutex> g(ctx->lock);
  auto it = ctx->windows.find(gs);
  if (it != ctx->windows.end()) {
    if (ctx->flipInflight == &it->second)
      ctx->flipInflight = nullptr;
    ctx->windows.erase(it);  // RAII: releases buffers, then destroys surface
  }
  for (auto i = ctx->eglSurfaceToGbm.begin(); i != ctx->eglSurfaceToGbm.end();)
    i = (i->second == gs) ? ctx->eglSurfaceToGbm.erase(i) : std::next(i);
}

// -- Video/simplebuffer pixmap path: stubbed (graphics-only scaffold). ------
//    Phase 2: import the SoC device buffer as a dma-buf and bind it to a
//    drm-cxx hardware plane (drm::planes::Allocator / LayerScene) for the
//    wl_vpc video path, returning an EGLImage source here for the GFX path.
bool WstGLGetNativePixmap(WstGLCtx*, void*, void**) {
  return false;
}
void WstGLGetNativePixmapDimensions(WstGLCtx*, void*, int* w, int* h) {
  if (w)
    *w = 0;
  if (h)
    *h = 0;
}
void* WstGLGetEGLNativePixmap(WstGLCtx*, void*) {
  return nullptr;
}
void WstGLReleaseNativePixmap(WstGLCtx*, void*) {}

}  // extern "C"  (WstGL API)
