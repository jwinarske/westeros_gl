# SPDX-License-Identifier: Apache-2.0
# Wayland-backend test suite. Two groups:
#   default  -- pure logic + a self-contained mock; run anywhere, incl. CI.
#   'live'   -- drive a real host compositor; each returns 77 (meson "skip")
#               when WstGLInit cannot connect, so the suite stays green headless.
#
# westeros_gl, wcs_foreign_ifaces, egl_dep and glesv2_dep come from the parent
# wayland/meson.build.

test_inc      = include_directories('../..', '..', '.')  # repo root, wayland/, tests/
gbm_test_dep  = dependency('gbm', required : true)
wl_server_dep = dependency('wayland-server', required : true)

# ── default suite (no host compositor required) ──────────────────────────────

test('api-surface', executable('t-api-surface',
  'test-api-surface.cpp',
  include_directories : test_inc, link_with : westeros_gl, install : false))

test('scene-classifier', executable('t-scene-classifier',
  'test-scene-classifier.cpp',
  include_directories : test_inc, install : false))

test('input-modifiers', executable('t-input-modifiers',
  'test-input-modifiers.cpp',
  include_directories : test_inc, install : false))

test('touch-tracker', executable('t-touch-tracker',
  'test-touch-tracker.cpp',
  include_directories : test_inc, install : false))

# Forks a minimal mock compositor (needs the xdg_wm_base interface table from the
# wayland-scanner private-code) and kills it to exercise the EOF path.
test('parent-eof', executable('t-parent-eof',
  'test-parent-eof.cpp', wcs_foreign_ifaces,
  include_directories : test_inc, link_with : westeros_gl,
  dependencies : [wl_server_dep], install : false))

# ── live suite (skips without a host compositor) ─────────────────────────────
# All include harness.hpp, which pulls in EGL / GLES2 / GBM.

live_deps = [egl_dep, glesv2_dep, gbm_test_dep]
foreach t : ['connection', 'egl-render', 'format-table',
             'tier2-passthrough', 'tier1-holepunch', 'release-chaining']
  test(t, executable('t-' + t, 'test-' + t + '.cpp',
    include_directories : test_inc, link_with : westeros_gl,
    dependencies : live_deps, install : false),
    suite : 'live')
endforeach

# The soak reconnects many times; give it room.
test('soak', executable('t-soak', 'test-soak.cpp',
  include_directories : test_inc, link_with : westeros_gl,
  dependencies : live_deps, install : false),
  suite : 'live', timeout : 180)
