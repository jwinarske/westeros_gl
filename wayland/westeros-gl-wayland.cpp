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
 * This translation unit implements the connection core: connect, registry,
 * private queue, global binding, and the dispatch thread. The xdg surface
 * lifecycle, EGL shadow symbols, and frame pacing arrive in later work; the
 * WstGLCreateNativeWindow / pixmap entry points are stubs here.
 *
 * Parent socket selection: WSTGL_PARENT_DISPLAY overrides WAYLAND_DISPLAY.
 *
 * Build: see meson.build (-Dprovider=wayland). Needs wayland-client,
 * wayland-egl, EGL, and the wcs-generated client protocol bindings.
 */
// clang-format on

#include "westeros-gl.h"

// wcs-generated client protocol bindings (interface traits + versions).
#include "wayland_client.hpp"
#include "xdg_shell_client.hpp"
#include "xdg_decoration_client.hpp"
#include "viewporter_client.hpp"
#include "fractional_scale_client.hpp"
#include "linux_dmabuf_client.hpp"
#include "presentation_time_client.hpp"

#include <wl/display.hpp>
#include <wl/registry.hpp>

extern "C" {
#include <wayland-client-core.h>
}

#include <sys/eventfd.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

namespace {

// wcs emits each protocol's traits into its own <protocol>::client namespace;
// pull in the interface traits this provider binds. The *_INTERFACE_VERSION
// macros are plain #defines and need no using-declaration.
using wayland::client::wl_compositor_traits;
using wayland::client::wl_seat_traits;
using xdg_shell::client::xdg_wm_base_traits;
using linux_dmabuf_v1::client::zwp_linux_dmabuf_v1_traits;
using viewporter::client::wp_viewporter_traits;
using xdg_decoration_unstable_v1::client::zxdg_decoration_manager_v1_traits;

// Logging gated by WESTEROS_GL_DEBUG (integer level), matching the DRM
// provider's convention so both backends share one debug switch.
int logLevel() {
  const char* e = getenv("WESTEROS_GL_DEBUG");
  return e ? atoi(e) : 0;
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
  BoundGlobal decoration;

  // Dispatch thread servicing `queue`.
  std::thread dispatchThread;
  std::atomic<bool> running{false};
  int wakeFd = -1;                    // eventfd; write wakes the poll to stop
};

namespace {

// Single-instance model: the EGL interposers (added in later work) locate the
// context through g_ctx under g_ctxLock. One nested compositor == one context.
WstGLCtxImpl* g_ctx = nullptr;
std::mutex g_ctxLock;

// ── Dispatch thread ─────────────────────────────────────────────────────────
// Standard multi-thread read cycle on the private queue: drain what is already
// queued, arm a read, poll (the parent fd plus the shutdown eventfd), then read
// and dispatch. read_events / cancel_read coordinate with any other thread
// (Mesa) that has also armed a read on this connection.
void dispatchThreadMain(WstGLCtxImpl* c) {
  wl_display* const dpy = c->display.Get();
  const int wlFd = wl_display_get_fd(dpy);

  while (c->running.load(std::memory_order_acquire)) {
    // Drain events already queued for our queue, then announce a read.
    while (wl_display_prepare_read_queue(dpy, c->queue) != 0) {
      if (wl_display_dispatch_queue_pending(dpy, c->queue) < 0) {
        WGL_ERR("dispatch_queue_pending failed: %s", strerror(errno));
        c->running.store(false, std::memory_order_release);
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
      return;
    }

    pollfd pfds[2] = {{wlFd, POLLIN, 0}, {c->wakeFd, POLLIN, 0}};
    const int n = poll(pfds, 2, -1);
    if (n < 0) {
      if (errno == EINTR) {
        wl_display_cancel_read(dpy);
        continue;
      }
      WGL_ERR("poll failed: %s", strerror(errno));
      wl_display_cancel_read(dpy);
      c->running.store(false, std::memory_order_release);
      return;
    }

    // Shutdown wake: drain the eventfd, cancel the armed read, re-check running.
    if (pfds[1].revents & POLLIN) {
      uint64_t v;
      while (read(c->wakeFd, &v, sizeof v) == sizeof v) {
      }
      wl_display_cancel_read(dpy);
      continue;
    }

    // Parent went away.
    if (pfds[0].revents & (POLLERR | POLLHUP)) {
      WGL_ERR("parent connection closed");
      wl_display_cancel_read(dpy);
      c->running.store(false, std::memory_order_release);
      return;
    }

    if (pfds[0].revents & POLLIN) {
      if (wl_display_read_events(dpy) < 0) {
        WGL_ERR("read_events failed: %s", strerror(errno));
        c->running.store(false, std::memory_order_release);
        return;
      }
      if (wl_display_dispatch_queue_pending(dpy, c->queue) < 0) {
        WGL_ERR("dispatch_queue_pending failed: %s", strerror(errno));
        c->running.store(false, std::memory_order_release);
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
  else if (iface == xdg_wm_base_traits::interface_name)
    c->xdgWmBase = bindGlobal<xdg_wm_base_traits>(reg, name, version,
                                                  XDG_WM_BASE_INTERFACE_VERSION);
  else if (iface == wl_seat_traits::interface_name)
    c->seat = bindGlobal<wl_seat_traits>(reg, name, version,
                                         WL_SEAT_INTERFACE_VERSION);
  else if (iface == zwp_linux_dmabuf_v1_traits::interface_name)
    c->dmabuf = bindGlobal<zwp_linux_dmabuf_v1_traits>(reg, name, version,
                                                       ZWP_LINUX_DMABUF_V1_INTERFACE_VERSION);
  else if (iface == wp_viewporter_traits::interface_name)
    c->viewporter = bindGlobal<wp_viewporter_traits>(reg, name, version,
                                                     WP_VIEWPORTER_INTERFACE_VERSION);
  else if (iface == zxdg_decoration_manager_v1_traits::interface_name)
    c->decoration = bindGlobal<zxdg_decoration_manager_v1_traits>(
        reg, name, version, ZXDG_DECORATION_MANAGER_V1_INTERFACE_VERSION);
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

  if (!setupRegistry(c)) {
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

  destroyProxy(c->compositor);
  destroyProxy(c->xdgWmBase);
  destroyProxy(c->seat);
  destroyProxy(c->dmabuf);
  destroyProxy(c->viewporter);
  destroyProxy(c->decoration);

  c->registry.Reset();  // before disconnect: touches display internals

  if (c->wakeFd >= 0)
    close(c->wakeFd);
  if (c->queue)
    wl_event_queue_destroy(c->queue);

  if (g_ctx == c)
    g_ctx = nullptr;

  delete c;  // DisplayHandle dtor disconnects last
}

void* WstGLCreateNativeWindow(WstGLCtx*, int, int, int, int) {
  // xdg surface lifecycle lands in later work; the renderer tolerates a null
  // native window during bring-up.
  WGL_LOG(1, "WstGLCreateNativeWindow: not yet implemented");
  return nullptr;
}

void WstGLDestroyNativeWindow(WstGLCtx*, void*) {}

// Pixmap path is not supported on the Wayland backend (N3); render-gl callers
// tolerate false/0 and fall back.
bool WstGLGetNativePixmap(WstGLCtx*, void*, void**) { return false; }
void WstGLGetNativePixmapDimensions(WstGLCtx*, void*, int*, int*) {}
void* WstGLGetEGLNativePixmap(WstGLCtx*, void*) { return nullptr; }
void WstGLReleaseNativePixmap(WstGLCtx*, void*) {}

}  // extern "C"
