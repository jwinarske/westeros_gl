// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// westeros-desktop -- runs an unpatched Westeros compositor as a Wayland client
// (an xdg_toplevel) inside the host session.
//
// It creates a WstCompositor, loads the stock GL renderer module, and starts
// it. The renderer draws through the Wayland WstGL provider (libwesteros_gl.so):
// render-gl's WstGL* and eglGetDisplay symbols must resolve to that provider, so
// the provider is linked into this runner (and can also be LD_PRELOAD'ed). The
// provider redirects the renderer's EGL onto the parent connection and maps the
// composite output as a toplevel.
//
// The main loop also drains parent-seat input the provider mirrored (keyboard +
// pointer) and injects it into the compositor -- on this thread, so the
// WstCompositor* calls never race the provider's dispatch thread.
//
// Config (env):
//   WSTGL_RENDERER_MODULE   renderer .so (default libwesteros_render_gl.so.0.0.0)
//   WSTGL_DISPLAY_NAME      nested compositor socket (default westeros-0)
//   WSTGL_OUTPUT_WIDTH      nested output width  (default 1280)
//   WSTGL_OUTPUT_HEIGHT     nested output height (default 720)
//   WSTGL_FRAMERATE         nested frame rate    (optional)
//   WSTGL_TITLE             toplevel title       (consumed by the provider)
//
// Exit codes: 0 clean shutdown; 70 compositor create/config/start
// failure.
#include "wstgl-wayland.h"  // WstGLSetShutdownCallback (pulls in westeros-gl.h)

#include "westeros-compositor.h"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace {

std::atomic<bool> g_running{false};

// Log each injected input event when WSTGL_INPUT_DEBUG is set (motion excluded --
// too frequent; the provider logs motion at WESTEROS_GL_DEBUG=3).
bool g_inputDebug = false;

void onSignal(int /*sig*/) { g_running.store(false); }

// Westeros stopped on its own (fatal renderer/display error, etc.).
void onTerminated(WstCompositor* /*wctx*/, void* /*user*/) {
  g_running.store(false);
}

// The parent closed our toplevel (xdg_toplevel.close). Runs on the provider's
// dispatch thread; just leave the run loop -- teardown happens on main.
void onParentClose(void* /*user*/) { g_running.store(false); }

int envInt(const char* name, int dflt) {
  const char* v = getenv(name);
  if (!v || !v[0])
    return dflt;
  const int n = atoi(v);
  return n > 0 ? n : dflt;
}

const char* envStr(const char* name, const char* dflt) {
  const char* v = getenv(name);
  return (v && v[0]) ? v : dflt;
}

}  // namespace

int main(int /*argc*/, char** /*argv*/) {
  const char* rendererModule =
      envStr("WSTGL_RENDERER_MODULE", "libwesteros_render_gl.so.0.0.0");
  const char* displayName = envStr("WSTGL_DISPLAY_NAME", "westeros-0");
  const int width = envInt("WSTGL_OUTPUT_WIDTH", 1280);
  const int height = envInt("WSTGL_OUTPUT_HEIGHT", 720);
  const int frameRate = envInt("WSTGL_FRAMERATE", 0);
  g_inputDebug = getenv("WSTGL_INPUT_DEBUG") != nullptr;

  WstCompositor* wctx = WstCompositorCreate();
  if (!wctx) {
    std::fprintf(stderr, "westeros-desktop: WstCompositorCreate failed\n");
    return 70;
  }

  bool ok = WstCompositorSetTerminatedCallback(wctx, onTerminated, nullptr) &&
            WstCompositorSetRendererModule(wctx, rendererModule) &&
            WstCompositorSetOutputSize(wctx, width, height) &&
            WstCompositorSetDisplayName(wctx, displayName);
  if (ok && frameRate > 0)
    ok = WstCompositorSetFrameRate(wctx, static_cast<unsigned int>(frameRate));
  if (!ok) {
    std::fprintf(stderr, "westeros-desktop: configuration failed: %s\n",
                 WstCompositorGetLastErrorDetail(wctx));
    WstCompositorDestroy(wctx);
    return 70;
  }

  // Route xdg_toplevel.close into the run loop before the renderer starts (the
  // callback is process-scoped, so it survives the context the renderer creates).
  WstGLSetShutdownCallback(nullptr, onParentClose, nullptr);

  struct sigaction sa {};
  sa.sa_handler = onSignal;
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);

  g_running.store(true);
  if (!WstCompositorStart(wctx)) {
    std::fprintf(stderr, "westeros-desktop: WstCompositorStart failed: %s\n",
                 WstCompositorGetLastErrorDetail(wctx));
    WstCompositorDestroy(wctx);
    return 70;
  }

  // Apply the requested output size. render-gl creates its GL window at a
  // built-in default; this pushes the mode through so the composite output (and
  // our toplevel) match the requested size. Full configure-driven resize is a
  // later concern; this is the one-time initial mode set the sample runner does.
  WstCompositorResolutionChangeBegin(wctx);
  WstCompositorResolutionChangeEnd(wctx, width, height);

  std::fprintf(
      stderr,
      "westeros-desktop: nested compositor '%s' up (%dx%d, renderer %s)\n",
      displayName, width, height, rendererModule);

  // The compositor drives its own render thread; idle here until a signal, a
  // parent close, the parent connection dropping, or the terminated callback.
  // Also honor parent-driven resizes (WSTGL_RESIZABLE): push the new size
  // through WstCompositorResolutionChange from this thread (not the provider's
  // dispatch thread, which would deadlock against the reconfigure).
  const timespec tick{0, 8 * 1000 * 1000};  // 8 ms (input polling latency)
  while (g_running.load()) {
    int rw = 0, rh = 0;
    if (WstGLGetPendingResize(nullptr, &rw, &rh)) {
      WstCompositorResolutionChangeBegin(wctx);
      WstCompositorResolutionChangeEnd(wctx, rw, rh);
      std::fprintf(stderr, "westeros-desktop: resized to %dx%d\n", rw, rh);
    }

    // Inject parent-seat input the provider mirrored onto its dispatch thread.
    // Doing it here (not from that thread) keeps WstCompositor* calls on one
    // thread, avoiding a reconfigure/injection clash. The queued values already
    // use the Westeros enums, so they forward verbatim.
    WstGLInputEvent iev[32];
    const int nin = WstGLDrainInput(nullptr, iev, 32);
    for (int i = 0; i < nin; ++i) {
      switch (iev[i].type) {
        case WSTGL_INPUT_KEY:
          if (g_inputDebug)
            std::fprintf(stderr, "inject: key %d %s (mods 0x%x)\n", iev[i].a,
                         iev[i].b ? "down" : "up", iev[i].c);
          WstCompositorKeyEvent(wctx, iev[i].a,
                                static_cast<unsigned int>(iev[i].b),
                                static_cast<unsigned int>(iev[i].c));
          break;
        case WSTGL_INPUT_POINTER_ENTER:
          if (g_inputDebug)
            std::fprintf(stderr, "inject: pointer enter %d,%d\n", iev[i].a,
                         iev[i].b);
          WstCompositorPointerEnter(wctx);
          WstCompositorPointerMoveEvent(wctx, iev[i].a, iev[i].b);
          break;
        case WSTGL_INPUT_POINTER_LEAVE:
          if (g_inputDebug)
            std::fprintf(stderr, "inject: pointer leave\n");
          WstCompositorPointerLeave(wctx);
          break;
        case WSTGL_INPUT_POINTER_MOTION:
          WstCompositorPointerMoveEvent(wctx, iev[i].a, iev[i].b);
          break;
        case WSTGL_INPUT_POINTER_BUTTON:
          if (g_inputDebug)
            std::fprintf(stderr, "inject: button %d %s\n", iev[i].a,
                         iev[i].b ? "down" : "up");
          WstCompositorPointerButtonEvent(wctx,
                                          static_cast<unsigned int>(iev[i].a),
                                          static_cast<unsigned int>(iev[i].b));
          break;
        default:
          break;
      }
    }

    // Inject touch frames the provider assembled from the parent seat. Each drain
    // is one wl_touch frame; build a WstTouchSet and hand it to the compositor.
    WstGLTouchPoint tpts[16];
    int tn;
    while ((tn = WstGLDrainTouchFrame(nullptr, tpts, 16)) >= 0) {
      WstTouchSet set;
      std::memset(&set, 0, sizeof set);
      const int m = tn < WST_MAX_TOUCH ? tn : WST_MAX_TOUCH;
      for (int i = 0; i < m; ++i) {
        set.touch[i].id = tpts[i].id;
        set.touch[i].x = tpts[i].x;
        set.touch[i].y = tpts[i].y;
        set.touch[i].valid = true;
        set.touch[i].starting = (tpts[i].flags & WSTGL_TOUCH_STARTING) != 0;
        set.touch[i].stopping = (tpts[i].flags & WSTGL_TOUCH_STOPPING) != 0;
        set.touch[i].moved = (tpts[i].flags & WSTGL_TOUCH_MOVED) != 0;
      }
      if (g_inputDebug)
        std::fprintf(stderr, "inject: touch frame, %d point(s)\n", tn);
      WstCompositorTouchEvent(wctx, &set);
    }
    nanosleep(&tick, nullptr);
  }

  // Read the shutdown reason before tearing down (it is process-scoped and
  // survives, but read it here for clarity) and map to the supervisor contract.
  const WstGLShutdownReason reason = WstGLGetShutdownReason(nullptr);

  WstCompositorStop(wctx);
  WstCompositorDestroy(wctx);

  int code = 0;
  const char* why = "signal";
  switch (reason) {
    case WSTGL_SHUTDOWN_PARENT_EOF:      code = 69; why = "parent connection lost"; break;
    case WSTGL_SHUTDOWN_PROTOCOL_ERROR:  code = 75; why = "parent protocol error"; break;
    case WSTGL_SHUTDOWN_XDG_CLOSE:       code = 0;  why = "parent closed the toplevel"; break;
    default:                             code = 0;  why = "signal"; break;
  }
  std::fprintf(stderr, "westeros-desktop: exit %d (%s)\n", code, why);
  return code;
}
