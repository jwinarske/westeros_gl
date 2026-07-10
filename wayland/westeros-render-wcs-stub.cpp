// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// Placeholder renderer module, built only when a Westeros checkout is not
// available at configure time (-Dwesteros_root). The real module in
// westeros-render-wcs.cpp needs the WstRenderer vtable from westeros-render.h;
// this keeps the renderer-module target present so the build stays green without
// Westeros.

extern "C" {

// Not the real renderer entry point (which is "renderer_init"); a placeholder so
// the shared object is non-empty.
int wstgl_render_wcs_placeholder(void) { return 0; }

}  // extern "C"
