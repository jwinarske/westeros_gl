# SPDX-License-Identifier: Apache-2.0
# Pure-Wayland nested WstGL provider + renderer module + runner (see ../plan.md).
# Phase 0 scaffolding: deliverables D1-D4 build as stubs so `-Dbackend=wayland`
# configures and links green (gate G-P0) under -Dprovider=wayland; real
# behavior lands per phase.
#
# egl_dep and dl_dep come from the parent meson.build (common to every backend).

wl_client_dep = dependency('wayland-client', required : true)
wl_egl_dep    = dependency('wayland-egl',    required : true)
glesv2_dep    = dependency('glesv2',         required : true)

# westeros-gl.h lives at the repo root; wstgl-wayland.h (D3) lives here.
wl_inc = include_directories('..', '.')

# TODO(P0.2): wcs-generated client bindings (xdg-shell, xdg-decoration-unstable-v1,
# viewporter, fractional-scale-v1, linux-dmabuf-v1 v4, presentation-time) sourced
# from -Dwcs_root. Unused until generation is wired.
# wcs_root = get_option('wcs_root')

# D1: libwesteros_gl.so -- Wayland provider (same soname as the DRM backend).
westeros_gl = shared_library('westeros_gl',
  'westeros-gl-wayland.cpp',
  version    : '0.0.0',
  soversion  : '0',
  include_directories : wl_inc,
  dependencies : [wl_client_dep, wl_egl_dep, egl_dep, dl_dep],
  install    : true)

# D2: libwesteros_render_wcs.so -- renderer module loaded via
# WstCompositorSetRendererModule (westeros-compositor.h:215-222).
shared_library('westeros_render_wcs',
  'westeros-render-wcs.cpp',
  include_directories : wl_inc,
  dependencies : [wl_client_dep, egl_dep, glesv2_dep, dl_dep],
  install    : true)

# D3: extension header (seat wiring, tier control, stats query).
install_headers('wstgl-wayland.h')

# D4: westeros-desktop runner binary.
executable('westeros-desktop',
  'westeros-desktop.cpp',
  include_directories : wl_inc,
  link_with    : westeros_gl,
  dependencies : [wl_client_dep, egl_dep, dl_dep],
  install      : true)
