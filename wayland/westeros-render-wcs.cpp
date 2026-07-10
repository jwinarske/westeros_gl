// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// westeros-render-wcs.cpp
//
// Renderer module (D2). Westeros loads it via WstCompositorSetRendererModule,
// resolving the "renderer_init" entry point (RENDERER_MODULE_INIT). Rather than
// reimplement the GL composite path, this module delegates initialization to the
// stock render-gl module and then overrides only the dmabuf-format negotiation:
// it advertises to Westeros's clients the FormatTable the provider seeded from
// the parent (intersection of the parent's accepted modifiers and the local EGL
// import caps, scanout-eligible first). All compositing and surface management
// remain render-gl's -- unpatched, unforked.
//
// render-gl's own WstGL*/eglGetDisplay symbols already resolve to the Wayland
// provider (libwesteros_gl.so), so the reused composite path runs nested. When
// the FormatTable is empty (parent offered no dmabuf feedback), the module falls
// back to render-gl's original EGL-derived formats.
#include "wstgl-wayland.h"  // WstGLGetDmabufFormats

#include "westeros-render.h"  // WstRenderer vtable, RENDERER_MODULE_INIT

#include <dlfcn.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

// render-gl's original hooks, kept for fallback when the FormatTable is empty.
WSTMethodQueryDmabufFormats g_glFormats = nullptr;
WSTMethodQueryDmabufModifiers g_glModifiers = nullptr;

// Answer client dmabuf format queries from the seeded FormatTable. The LDB
// global frees the returned array (westeros-linux-dmabuf.cpp), so return a
// malloc'd copy.
void wcsQueryDmabufFormats(WstRenderer* r, int** formats, int* numFormats) {
  const WstGLDmabufFormat* ft = nullptr;
  const int n = WstGLGetDmabufFormats(nullptr, &ft);
  if (n <= 0) {
    if (g_glFormats) {
      g_glFormats(r, formats, numFormats);
    } else {
      *formats = nullptr;
      *numFormats = 0;
    }
    return;
  }
  int* out = static_cast<int*>(malloc(sizeof(int) * static_cast<size_t>(n)));
  for (int i = 0; i < n; ++i)
    out[i] = static_cast<int>(ft[i].format);
  *formats = out;
  *numFormats = n;
}

// Answer modifier queries per format, preserving the scanout-first ordering so
// Mesa clients prefer scanout-eligible modifiers. malloc'd; the caller frees.
void wcsQueryDmabufModifiers(WstRenderer* r, int format, uint64_t** modifiers,
                             int* numModifiers) {
  const WstGLDmabufFormat* ft = nullptr;
  const int n = WstGLGetDmabufFormats(nullptr, &ft);
  for (int i = 0; i < n; ++i) {
    if (static_cast<int>(ft[i].format) == format) {
      const int m = ft[i].modifierCount;
      auto* out =
          static_cast<uint64_t*>(malloc(sizeof(uint64_t) * static_cast<size_t>(m)));
      memcpy(out, ft[i].modifiers, sizeof(uint64_t) * static_cast<size_t>(m));
      *modifiers = out;
      *numModifiers = m;
      return;
    }
  }
  if (g_glModifiers) {
    g_glModifiers(r, format, modifiers, numModifiers);
    return;
  }
  *modifiers = nullptr;
  *numModifiers = 0;
}

}  // namespace

extern "C" int renderer_init(WstRenderer* renderer, int argc, char** argv) {
  // Delegate all composite/surface behavior to the stock GL renderer.
  const char* glModule = getenv("WSTGL_GL_RENDERER_MODULE");
  if (!glModule || !glModule[0])
    glModule = "libwesteros_render_gl.so.0.0.0";
  void* gl = dlopen(glModule, RTLD_NOW | RTLD_LOCAL);
  if (!gl) {
    fprintf(stderr, "westeros-render-wcs: dlopen(%s) failed: %s\n", glModule,
            dlerror());
    return -1;
  }
  auto glInit = reinterpret_cast<int (*)(WstRenderer*, int, char**)>(
      dlsym(gl, RENDERER_MODULE_INIT));
  if (!glInit) {
    fprintf(stderr, "westeros-render-wcs: %s missing %s\n", glModule,
            RENDERER_MODULE_INIT);
    return -1;
  }
  const int rc = glInit(renderer, argc, argv);
  if (rc != 0)
    return rc;

  // Override only the dmabuf negotiation hooks; keep render-gl's for fallback.
  g_glFormats = renderer->queryDmabufFormats;
  g_glModifiers = renderer->queryDmabufModifiers;
  renderer->queryDmabufFormats = wcsQueryDmabufFormats;
  renderer->queryDmabufModifiers = wcsQueryDmabufModifiers;
  fprintf(stderr,
          "westeros-render-wcs: reusing %s; seeding dmabuf negotiation from the "
          "FormatTable\n",
          glModule);
  return 0;
}
