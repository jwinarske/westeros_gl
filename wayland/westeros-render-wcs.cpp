// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// Renderer module (D2), loaded via WstCompositorSetRendererModule
// (westeros-compositor.h:215-222). Implements Tier 0/1/2 composite, the
// SceneClassifier, BufferBridge, and negotiation seeding -- plan.md sections
// 3.5-3.7. Phase 4+ deliverable; this is a Phase 0 placeholder so the target
// exists at gate G-P0.

extern "C" {

// TODO(P4.1): export the Westeros renderer-module entry point
// (WstRenderer vtable init) in place of this placeholder.
int wstgl_render_wcs_placeholder(void) { return 0; }

}  // extern "C"
