# SPDX-License-Identifier: Apache-2.0
project('westeros-gl', ['cpp', 'c'],
  version : '0.0.0',
  # C++23 so drm-cxx's expected/span adapters alias std:: (no tl/tcb fallback).
  # C is only used by the wayland provider to compile wayland-scanner private-code.
  default_options : ['cpp_std=c++23', 'warning_level=2'])

cc = meson.get_compiler('cpp')

# Which WstGL provider to build. Both backends implement the same westeros-gl.h
# C ABI and produce the same libwesteros_gl.so.0 soname; they are mutually
# exclusive at runtime (load one or the other). See plan.md.
provider = get_option('provider')

# --- deps common to every backend --------------------------------------------
# Both providers export EGL shadow symbols resolved via dlsym(RTLD_NEXT, ...).
egl_dep = dependency('egl', required : true)
dl_dep  = cc.find_library('dl', required : true)

# The WstGL C ABI contract, shared by every backend implementation.
install_headers('westeros-gl.h')

if provider == 'drm'
  # --- drm-cxx ---------------------------------------------------------------
  # drm-cxx is consumed straight from its build tree (it isn't installed system
  # -wide, and its uninstalled .pc points at a non-existent /usr/local prefix).
  # Point -Ddrm_cxx_root at a drm-cxx *build* dir that contains both the
  # `drm-cxx` -> src header symlink and a built libdrm-cxx.so under src/.
  drm_cxx_root = get_option('drm_cxx_root')
  # Two include roots: drm_cxx_root resolves <drm-cxx/...>; drm_cxx_root/drm-cxx
  # resolves the headers' own internal quote-includes (e.g. session/seat.hpp ->
  # "input/seat.hpp").
  drm_cxx_inc  = include_directories(drm_cxx_root,
    join_paths(drm_cxx_root, 'drm-cxx'), is_system : true)
  drm_cxx_lib  = cc.find_library('drm-cxx',
    dirs : join_paths(meson.current_source_dir(), drm_cxx_root, 'src'),
    required : true)
  drm_cxx_dep  = declare_dependency(
    include_directories : drm_cxx_inc,
    dependencies        : drm_cxx_lib)

  # --- platform deps ---------------------------------------------------------
  gbm_dep    = dependency('gbm',    required : true)
  libdrm_dep = dependency('libdrm', required : true)

  # Produces libwesteros_gl.so.0.0.0 / .so.0 / .so to match the RDK soname and
  # the LD_PRELOAD reference in docs/ref/runtime-conf.txt.
  westeros_gl = shared_library('westeros_gl',
    'westeros-gl-drm.cpp',
    version    : '0.0.0',
    soversion  : '0',
    dependencies : [drm_cxx_dep, gbm_dep, libdrm_dep, egl_dep, dl_dep],
    install    : true)

  # --- standalone KMS smoke test --------------------------------------------
  # Links the backend first (so its WstGL* symbols resolve and its EGL
  # interposers precede libEGL); GLESv2 for glClear. Still run with LD_PRELOAD
  # of the backend for guaranteed interposition. Needs a free VT + WESTEROS_DRM_CARD.
  glesv2_dep = dependency('glesv2', required : true)
  executable('wstgl-selftest',
    'wstgl-selftest.cpp',
    link_with    : westeros_gl,
    dependencies : [egl_dep, glesv2_dep],
    install      : false)

elif provider == 'wayland'
  # Pure-Wayland nested provider + renderer module + runner (plan.md D1-D4).
  subdir('wayland')
endif
