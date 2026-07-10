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
libdrm_dep    = dependency('libdrm',         required : true)  # drm syncobj (explicit sync)

# --- wcs-generated client protocol bindings ---------------------------------
# The scanner tool and header-only wl/ framework come from -Dwcs_root; the XML
# comes from the installed wayland-protocols (+ core wayland.xml). Bindings are
# generated into the build tree, not vendored, so they track the pinned wcs.
#
# Generated WITH --emit-interface-tables: each header defines wl_iface() and its
# own namespaced wl_interface tables (ODR-safe, header-only), so binding via the
# traits requires no hand-written table definitions. A protocol's own interfaces
# are self-contained; references to a FOREIGN interface are emitted as the global
# C symbol (e.g. xdg-decoration's table references xdg_toplevel_interface). Core
# wl_* globals come from libwayland-client; the one non-core foreign symbol,
# xdg_toplevel_interface, is supplied by a wayland-scanner private-code source for
# xdg-shell (below). The compile-check is a static library, so it tolerates that
# unresolved symbol; only the shared provider needs it linked.
wcs_root      = get_option('wcs_root')
wcs_scanner   = find_program(
  join_paths(wcs_root, 'build', 'src', 'wayland-cxx-scanner'),
  'wayland-cxx-scanner',   # fall back to PATH if the build-tree copy is absent
  required : true)
wcs_fw_inc    = include_directories(join_paths(wcs_root, 'include'), is_system : true)

wl_scanner    = find_program('wayland-scanner', required : true)
wl_protos_dep = dependency('wayland-protocols', required : true)
wp_dir        = wl_protos_dep.get_variable(pkgconfig : 'pkgdatadir')
wl_core_dir   = dependency('wayland-scanner', required : true).get_variable(
  pkgconfig : 'pkgdatadir')
xdg_shell_xml = join_paths(wp_dir, 'stable/xdg-shell/xdg-shell.xml')

# name -> XML source. wl_core is wl_compositor/surface/subsurface/seat/etc.
wcs_protocols = [
  ['wayland',            join_paths(wl_core_dir, 'wayland.xml')],
  ['xdg-shell',          xdg_shell_xml],
  ['xdg-decoration',     join_paths(wp_dir, 'unstable/xdg-decoration/xdg-decoration-unstable-v1.xml')],
  ['viewporter',         join_paths(wp_dir, 'stable/viewporter/viewporter.xml')],
  ['fractional-scale',   join_paths(wp_dir, 'staging/fractional-scale/fractional-scale-v1.xml')],
  ['linux-dmabuf',       join_paths(wp_dir, 'stable/linux-dmabuf/linux-dmabuf-v1.xml')],
  ['presentation-time',  join_paths(wp_dir, 'stable/presentation-time/presentation-time.xml')],
  ['linux-drm-syncobj',  join_paths(wp_dir, 'staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml')],
]

wcs_generated = []
foreach p : wcs_protocols
  wcs_generated += custom_target('wcs-' + p[0],
    input   : p[1],
    output  : p[0].underscorify() + '_client.hpp',
    command : [wcs_scanner, '--mode=client-header', '--std=c++23',
               '--emit-interface-tables', '@INPUT@', '@OUTPUT@'])
endforeach

# Foreign global interface symbols the wcs tables reference across protocols.
# wayland-scanner private-code defines the C xdg_*_interface tables (notably
# xdg_toplevel_interface, referenced by xdg-decoration); linked into the provider.
wcs_foreign_ifaces = custom_target('xdg-shell-protocol',
  input   : xdg_shell_xml,
  output  : 'xdg-shell-protocol.c',
  command : [wl_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

# westeros-gl.h lives at the repo root; wstgl-wayland.h (D3) lives here; the
# generated headers land in this target's build dir.
wl_inc = [include_directories('..', '.'), wcs_fw_inc]

# --- Westeros (for the renderer module D2 and the runner D4) -----------------
# Both the real renderer module and the real runner need a Westeros checkout
# (-Dwesteros_root): headers plus a built libwesteros_compositor under .libs/.
# When absent, D2/D4 build as placeholders so the target set stays complete.
westeros_root  = get_option('westeros_root')
westeros_lib   = cc.find_library('westeros_compositor',
  dirs : join_paths(meson.current_source_dir(), '..', westeros_root, '.libs'),
  required : false)
have_westeros  = westeros_root != '' and westeros_lib.found()
if have_westeros
  westeros_inc = include_directories(join_paths('..', westeros_root),
    is_system : true)
else
  message('Westeros not found (-Dwesteros_root); D2/D4 build as placeholders')
endif

# Verify the generated bindings compile against the wl/ framework (RK-6: guards
# the ArgType::NewId LP64 defect class -- absent in the pinned wcs, locked here).
static_library('wcs-generated-check',
  'wcs-generated-check.cpp',
  wcs_generated,
  include_directories : wl_inc,
  dependencies : [wl_client_dep],
  build_by_default : true,
  install : false)

# D1: libwesteros_gl.so -- Wayland provider (same soname as the DRM backend).
# The generated bindings are listed as sources so meson generates them first and
# adds their build dir to the include path.
westeros_gl = shared_library('westeros_gl',
  'westeros-gl-wayland.cpp', wcs_generated, wcs_foreign_ifaces,
  version    : '0.0.0',
  soversion  : '0',
  include_directories : wl_inc,
  dependencies : [wl_client_dep, wl_egl_dep, egl_dep, dl_dep, libdrm_dep],
  install    : true)

# D2: libwesteros_render_wcs.so -- renderer module loaded via
# WstCompositorSetRendererModule (westeros-compositor.h:215-222). The real module
# delegates to the stock render-gl and overrides only the dmabuf negotiation,
# answering from the provider's FormatTable; it needs the WstRenderer vtable from
# westeros-render.h and resolves WstGLGetDmabufFormats from the provider.
if have_westeros
  shared_library('westeros_render_wcs',
    'westeros-render-wcs.cpp',
    include_directories : [wl_inc, westeros_inc],
    link_with    : westeros_gl,
    dependencies : [wl_client_dep, dl_dep],
    install    : true)
else
  shared_library('westeros_render_wcs',
    'westeros-render-wcs-stub.cpp',
    install    : true)
endif

# D3: extension header (seat wiring, tier control, stats query).
install_headers('wstgl-wayland.h')

# D4: westeros-desktop runner binary. Real runner when Westeros is present, else
# a placeholder (see the detection block above).
if have_westeros
  executable('westeros-desktop',
    'westeros-desktop.cpp',
    include_directories : [wl_inc, westeros_inc],
    link_with    : westeros_gl,
    dependencies : [westeros_lib, wl_client_dep, egl_dep, dl_dep],
    install      : true)
else
  executable('westeros-desktop',
    'westeros-desktop-stub.cpp',
    install      : true)
endif

# T-U04: WstGL API-surface contract (symbol completeness + pixmap not-supported
# tolerance). Needs no compositor; runs under `meson test`.
api_surface_test = executable('wstgl-api-surface-test',
  'test-api-surface.cpp',
  include_directories : include_directories('..'),
  link_with    : westeros_gl,
  install      : false)
test('api-surface', api_surface_test)

# T-U13: SceneClassifier predicate + hysteresis. Pure logic, no compositor.
scene_classifier_test = executable('wstgl-scene-classifier-test',
  'test-scene-classifier.cpp',
  include_directories : include_directories('.'),
  install      : false)
test('scene-classifier', scene_classifier_test)
