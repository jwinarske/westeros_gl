// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// westeros-render-wcs.cpp
//
// Renderer module. Westeros loads it via WstCompositorSetRendererModule
// (the "renderer_init" entry point). It delegates the GL composite path to the
// stock render-gl module and layers two things on top:
//
//   1. dmabuf negotiation seeding -- client format/modifier queries are answered
//      from the provider's FormatTable (parent-and-EGL intersection), so nested
//      allocations are passthrough-eligible.
//
//   2. Tier 2 fullscreen passthrough -- a per-frame SceneClassifier watches the
//      surfaces render-gl commits; when a single opaque fullscreen dmabuf surface
//      qualifies for three consecutive frames, its client buffer is handed
//      straight to the parent toplevel (WstGLPassthroughDmabuf), and the parent
//      can scan it out directly. Any disqualifying frame demotes to compositing
//      immediately.
//
// All surface management and compositing remain render-gl's -- unpatched and
// unforked. The client LDB accessors (WstLDBBufferGet*) are resolved at runtime
// from the already-loaded compositor, so the module links nothing extra.
#include "wstgl-wayland.h"      // WstGLAcquireDmabufFormats, WstGLPassthroughDmabuf
#include "scene_classifier.hpp"

#include "westeros-render.h"  // WstRenderer vtable, RENDERER_MODULE_INIT
                              // (forward-declares struct wl_resource)

#include <dlfcn.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

namespace {

// ── render-gl hooks we wrap ──────────────────────────────────────────────────
WSTMethodQueryDmabufFormats g_glFormats = nullptr;
WSTMethodQueryDmabufModifiers g_glModifiers = nullptr;
WSTMethodUpdateScene g_glUpdateScene = nullptr;
WSTMethodSurfaceCommit g_glSurfaceCommit = nullptr;
WSTMethodSurfaceDestroy g_glSurfaceDestroy = nullptr;
WSTMethodSurfaceSetVisible g_glSurfaceSetVisible = nullptr;
WSTMethodSurfaceSetGeometry g_glSurfaceSetGeometry = nullptr;
WSTMethodSurfaceSetOpacity g_glSurfaceSetOpacity = nullptr;

// ── Client LDB dmabuf accessors, resolved from the loaded compositor ─────────
struct wl_ldb_buffer;
struct LdbApi {
  struct wl_ldb_buffer* (*get)(struct wl_resource*) = nullptr;
  uint32_t (*format)(struct wl_ldb_buffer*) = nullptr;
  int32_t (*width)(struct wl_ldb_buffer*) = nullptr;
  int32_t (*height)(struct wl_ldb_buffer*) = nullptr;
  int (*planeFd)(struct wl_ldb_buffer*, int) = nullptr;
  void (*planeOffStride)(struct wl_ldb_buffer*, int, int32_t*, int32_t*) = nullptr;
  uint64_t (*planeModifier)(struct wl_ldb_buffer*, int) = nullptr;
};
LdbApi g_ldb;
bool g_ldbResolved = false;

void resolveLdb() {
  g_ldbResolved = true;
  g_ldb.get = reinterpret_cast<decltype(g_ldb.get)>(dlsym(RTLD_DEFAULT, "WstLDBBufferGet"));
  g_ldb.format = reinterpret_cast<decltype(g_ldb.format)>(dlsym(RTLD_DEFAULT, "WstLDBBufferGetFormat"));
  g_ldb.width = reinterpret_cast<decltype(g_ldb.width)>(dlsym(RTLD_DEFAULT, "WstLDBBufferGetWidth"));
  g_ldb.height = reinterpret_cast<decltype(g_ldb.height)>(dlsym(RTLD_DEFAULT, "WstLDBBufferGetHeight"));
  g_ldb.planeFd = reinterpret_cast<decltype(g_ldb.planeFd)>(dlsym(RTLD_DEFAULT, "WstLDBBufferGetPlaneFd"));
  g_ldb.planeOffStride = reinterpret_cast<decltype(g_ldb.planeOffStride)>(dlsym(RTLD_DEFAULT, "WstLDBBufferGetPlaneOffsetAndStride"));
  g_ldb.planeModifier = reinterpret_cast<decltype(g_ldb.planeModifier)>(dlsym(RTLD_DEFAULT, "WstLDBBufferGetPlaneModifier"));
}

// ── Per-surface scene state tracked from the wrapped vtable ───────────────────
struct SurfaceState {
  bool visible = true;
  float opacity = 1.0f;
  int x = 0, y = 0, w = 0, h = 0;
  // Last committed dmabuf (valid when the committed buffer was an LDB dmabuf).
  bool hasDmabuf = false;
  struct wl_resource* bufferResource = nullptr;  // key for the BufferBridge
  uint32_t format = 0;
  uint64_t modifier = 0;
  int planeCount = 0;
  int fds[4] = {-1, -1, -1, -1};
  uint32_t offsets[4] = {0, 0, 0, 0};
  uint32_t strides[4] = {0, 0, 0, 0};
};

std::map<WstRenderSurface*, SurfaceState> g_surfaces;

int envInt(const char* name, int dflt) {
  const char* v = getenv(name);
  if (!v || !v[0]) return dflt;
  const int n = atoi(v);
  return n > 0 ? n : dflt;
}

wstgl::SceneClassifier& classifier() {
  static wstgl::SceneClassifier c(envInt("WSTGL_PROMOTE_FRAMES", 3));
  return c;
}

bool tier2Enabled() {
  static const int tierMax = envInt("WSTGL_TIER_MAX", 2);
  return tierMax >= 2;
}

// ── Negotiation seeding overrides (answer from the FormatTable) ───────────────
void wcsQueryDmabufFormats(WstRenderer* r, int** formats, int* numFormats) {
  const WstGLDmabufFormat* ft = nullptr;
  int n = 0;
  WstGLDmabufFormatsHandle h = WstGLAcquireDmabufFormats(nullptr, &ft, &n);
  if (n <= 0) {
    WstGLReleaseDmabufFormats(h);
    if (g_glFormats) g_glFormats(r, formats, numFormats);
    else { *formats = nullptr; *numFormats = 0; }
    return;
  }
  int* out = static_cast<int*>(malloc(sizeof(int) * static_cast<size_t>(n)));
  for (int i = 0; i < n; ++i) out[i] = static_cast<int>(ft[i].format);
  *formats = out;
  *numFormats = n;
  WstGLReleaseDmabufFormats(h);
}

void wcsQueryDmabufModifiers(WstRenderer* r, int format, uint64_t** modifiers,
                             int* numModifiers) {
  const WstGLDmabufFormat* ft = nullptr;
  int n = 0;
  WstGLDmabufFormatsHandle h = WstGLAcquireDmabufFormats(nullptr, &ft, &n);
  for (int i = 0; i < n; ++i) {
    if (static_cast<int>(ft[i].format) == format) {
      const int m = ft[i].modifierCount;
      auto* out = static_cast<uint64_t*>(malloc(sizeof(uint64_t) * static_cast<size_t>(m)));
      memcpy(out, ft[i].modifiers, sizeof(uint64_t) * static_cast<size_t>(m));
      *modifiers = out;
      *numModifiers = m;
      WstGLReleaseDmabufFormats(h);
      return;
    }
  }
  WstGLReleaseDmabufFormats(h);
  if (g_glModifiers) { g_glModifiers(r, format, modifiers, numModifiers); return; }
  *modifiers = nullptr;
  *numModifiers = 0;
}

// Is (format, modifier) scanout-eligible per the seeded FormatTable?
bool formatScanoutEligible(uint32_t format, uint64_t modifier) {
  const WstGLDmabufFormat* ft = nullptr;
  int n = 0;
  WstGLDmabufFormatsHandle h = WstGLAcquireDmabufFormats(nullptr, &ft, &n);
  bool eligible = false;
  for (int i = 0; i < n && !eligible; ++i) {
    if (ft[i].format == format && ft[i].scanout) {
      for (int j = 0; j < ft[i].modifierCount; ++j)
        if (ft[i].modifiers[j] == modifier) {
          eligible = true;
          break;
        }
    }
  }
  WstGLReleaseDmabufFormats(h);
  return eligible;
}

// ── Scene-tracking overrides: record state, then delegate to render-gl ────────
void wcsSurfaceCommit(WstRenderer* r, WstRenderSurface* surface,
                      struct wl_resource* resource) {
  SurfaceState& st = g_surfaces[surface];
  st.hasDmabuf = false;
  st.bufferResource = resource;
  if (!g_ldbResolved) resolveLdb();
  if (resource && g_ldb.get) {
    if (struct wl_ldb_buffer* ldb = g_ldb.get(resource)) {
      st.hasDmabuf = true;
      st.format = g_ldb.format ? g_ldb.format(ldb) : 0;
      st.w = g_ldb.width ? g_ldb.width(ldb) : st.w;
      st.h = g_ldb.height ? g_ldb.height(ldb) : st.h;
      st.modifier = g_ldb.planeModifier ? g_ldb.planeModifier(ldb, 0) : 0;
      st.planeCount = 0;
      for (int i = 0; i < 4; ++i) {
        const int fd = g_ldb.planeFd ? g_ldb.planeFd(ldb, i) : -1;
        if (fd < 0) break;
        int32_t off = 0, stride = 0;
        if (g_ldb.planeOffStride) g_ldb.planeOffStride(ldb, i, &off, &stride);
        st.fds[i] = fd;
        st.offsets[i] = static_cast<uint32_t>(off);
        st.strides[i] = static_cast<uint32_t>(stride);
        ++st.planeCount;
      }
    }
  }
  if (g_glSurfaceCommit) g_glSurfaceCommit(r, surface, resource);
}

void wcsSurfaceSetVisible(WstRenderer* r, WstRenderSurface* surface, bool visible) {
  g_surfaces[surface].visible = visible;
  if (g_glSurfaceSetVisible) g_glSurfaceSetVisible(r, surface, visible);
}
void wcsSurfaceSetGeometry(WstRenderer* r, WstRenderSurface* surface, int x, int y,
                           int w, int h) {
  SurfaceState& st = g_surfaces[surface];
  st.x = x; st.y = y; st.w = w; st.h = h;
  if (g_glSurfaceSetGeometry) g_glSurfaceSetGeometry(r, surface, x, y, w, h);
}
void wcsSurfaceSetOpacity(WstRenderer* r, WstRenderSurface* surface, float opacity) {
  g_surfaces[surface].opacity = opacity;
  if (g_glSurfaceSetOpacity) g_glSurfaceSetOpacity(r, surface, opacity);
}
void wcsSurfaceDestroy(WstRenderer* r, WstRenderSurface* surface) {
  g_surfaces.erase(surface);
  if (g_glSurfaceDestroy) g_glSurfaceDestroy(r, surface);
}

// ── The classifier + passthrough, run once per composite frame ────────────────
void wcsUpdateScene(WstRenderer* r) {
  wstgl::SceneSnapshot snap;
  SurfaceState* sole = nullptr;
  for (auto& [surface, st] : g_surfaces) {
    if (!st.visible)
      continue;
    ++snap.visibleSurfaceCount;
    sole = &st;
  }
  if (tier2Enabled() && snap.visibleSurfaceCount == 1 && sole && sole->hasDmabuf) {
    snap.soleSurfaceIsDmabuf = true;
    snap.opaque = sole->opacity >= 1.0f;   // opaque-region tracking is a later refinement
    snap.untransformed = true;             // render-gl has no rotation in v1
    snap.geometryMatchesOutput =
        (sole->w == r->outputWidth && sole->h == r->outputHeight) ||
        (sole->w == 0 && sole->h == 0);
    snap.formatScanoutEligible = formatScanoutEligible(sole->format, sole->modifier);
  }

  if (classifier().classify(snap) == wstgl::Tier::Passthrough && sole) {
    // Hand the client buffer to the parent; the eglSwapBuffers interposer swaps
    // it in for render-gl's composite output this frame.
    WstGLPassthroughDmabuf(nullptr, sole->bufferResource, sole->format,
                           sole->modifier, sole->w, sole->h, sole->planeCount,
                           sole->fds, sole->offsets, sole->strides);
  }

  if (g_glUpdateScene) g_glUpdateScene(r);
}

}  // namespace

extern "C" int renderer_init(WstRenderer* renderer, int argc, char** argv) {
  const char* glModule = getenv("WSTGL_GL_RENDERER_MODULE");
  if (!glModule || !glModule[0])
    glModule = "libwesteros_render_gl.so.0.0.0";
  void* gl = dlopen(glModule, RTLD_NOW | RTLD_LOCAL);
  if (!gl) {
    fprintf(stderr, "westeros-render-wcs: dlopen(%s) failed: %s\n", glModule, dlerror());
    return -1;
  }
  auto glInit = reinterpret_cast<int (*)(WstRenderer*, int, char**)>(
      dlsym(gl, RENDERER_MODULE_INIT));
  if (!glInit) {
    fprintf(stderr, "westeros-render-wcs: %s missing %s\n", glModule, RENDERER_MODULE_INIT);
    return -1;
  }
  const int rc = glInit(renderer, argc, argv);
  if (rc != 0)
    return rc;

  // Wrap the dmabuf negotiation hooks (seeding) and the scene hooks (Tier 2).
  g_glFormats = renderer->queryDmabufFormats;
  g_glModifiers = renderer->queryDmabufModifiers;
  renderer->queryDmabufFormats = wcsQueryDmabufFormats;
  renderer->queryDmabufModifiers = wcsQueryDmabufModifiers;

  g_glUpdateScene = renderer->updateScene;
  g_glSurfaceCommit = renderer->surfaceCommit;
  g_glSurfaceDestroy = renderer->surfaceDestroy;
  g_glSurfaceSetVisible = renderer->surfaceSetVisible;
  g_glSurfaceSetGeometry = renderer->surfaceSetGeometry;
  g_glSurfaceSetOpacity = renderer->surfaceSetOpacity;
  renderer->updateScene = wcsUpdateScene;
  renderer->surfaceCommit = wcsSurfaceCommit;
  renderer->surfaceDestroy = wcsSurfaceDestroy;
  renderer->surfaceSetVisible = wcsSurfaceSetVisible;
  renderer->surfaceSetGeometry = wcsSurfaceSetGeometry;
  renderer->surfaceSetOpacity = wcsSurfaceSetOpacity;

  fprintf(stderr,
          "westeros-render-wcs: reusing %s; dmabuf seeding + Tier 2 passthrough "
          "(promote=%d, tier_max=%d)\n",
          glModule, classifier().promoteFrames(), tier2Enabled() ? 2 : 0);
  return 0;
}
