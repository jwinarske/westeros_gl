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

#ifdef __cplusplus
}  // extern "C"
#endif

#endif /* WSTGL_WAYLAND_H_ */
