<!-- SPDX-License-Identifier: Apache-2.0 -->
# westeros-gl — Wayland nested backend

Run an **unpatched Westeros compositor as an ordinary Wayland client** — an
`xdg_toplevel` — inside a desktop session (Mutter, KWin, Sway/wlroots). No X11,
no DRM master, no SoC layer. Client buffers reach the host with as little copying
as the scene allows: a single GL composite pass by default, and direct dmabuf
passthrough or a video subsurface when the scene qualifies.

This is the `-Dprovider=wayland` build of the repo. The DRM/KMS backend
(`-Dprovider=drm`, the default) is documented in [`README.md`](README.md); both
implement the same `westeros-gl.h` C ABI and produce the same
`libwesteros_gl.so.0` soname — they are mutually exclusive at runtime.

---

## What it is

Westeros's GL renderer does its own EGL and calls a small `WstGL*` API plus
`eglGetDisplay(EGL_DEFAULT_DISPLAY)`. On the DRM backend those resolve to a KMS
scanout. Here they resolve to a **connection to the parent compositor**: the
renderer draws into a `wl_egl_window` backed by the parent, and the composite
output is mapped as a toplevel. Nothing in Westeros is patched — its render-gl
module is reused as-is.

Artifacts:

| Artifact | Role |
|---|---|
| `libwesteros_gl.so` | Wayland WstGL provider + EGL shadow symbols |
| `libwesteros_render_wcs.so` | renderer module: dmabuf seeding + Tier 1/2 policy |
| `wstgl-wayland.h` | C extension API (shutdown, tiers, stats, passthrough) |
| `westeros-desktop` | runner: creates the `WstCompositor`, wires config |

Client bindings are generated from Wayland XML by
[`wayland-cxx-scanner`](../wayland-cxx-scanner) (wcs) at build time.

---

## Architecture

```
┌───────────────────────────── westeros-desktop process ─────────────────────────────┐
│                                                                                     │
│  WstCompositor (server display "westeros-0", ENABLE_LDBPROTOCOL)                     │
│    └── libwesteros_render_wcs.so  (renderer module)                                 │
│          ├── delegates all compositing to stock libwesteros_render_gl              │
│          ├── answers client dmabuf queries from the FormatTable (seeding)          │
│          └── SceneClassifier → Tier 2 passthrough / Tier 1 hole punch decisions    │
│                                                                                     │
│  libwesteros_gl.so  (provider)                                                      │
│    ├── one parent wl_display connection, private wl_event_queue                     │
│    ├── binds xdg_wm_base / wl_compositor / wl_seat / zwp_linux_dmabuf_v1 /          │
│    │        wp_viewporter / wl_subcompositor / wp_presentation / decoration         │
│    ├── EGL shadows: eglGetDisplay → parent, eglSwapInterval → 0, eglSwapBuffers     │
│    ├── FormatTable (parent dmabuf feedback ∩ local EGL import caps)                 │
│    ├── BufferBridge (client dmabuf planes → parent wl_buffer)                       │
│    └── dispatch thread ("wstgl-parent", prepare_read pattern)                       │
│                                                                                     │
└──────────────┬──────────────────────────────────────────────────────────────────────┘
               │ wl_surface + xdg_toplevel     (Tier 0 composite / Tier 2 attach)
               │ wl_subsurface place_below      (Tier 1 video, alpha-0 hole)
        Parent compositor (Mutter / KWin / Sway)
```

### Connection & threading

One parent `wl_display` connection is owned by the provider (created in
`WstGLInit`). The registry — and every global bound from it — lives on a
**private `wl_event_queue`**, so provider dispatch never contends with Mesa's
wayland-egl (which uses its own internal queue) on the default queue. A dedicated
`wstgl-parent` thread services the private queue with the multi-thread-safe
`prepare_read_queue` / `read_events` cycle, woken for shutdown by an eventfd and
joined before the display is disconnected.

### EGL shadow symbols

The renderer links `-lwesteros_gl` before `-lEGL`, so these shadow the real
entry points (resolved via `dlsym(RTLD_NEXT, …)`):

- **`eglGetDisplay(EGL_DEFAULT_DISPLAY)`** → `eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, parent)`.
- **`eglSwapInterval`** → forced to 0 (frame pacing is ours; never block in Mesa).
- **`eglSwapBuffers`** → frame-callback pacing gate; passes through to Mesa's swap
  (Tier 0) or is skipped in favor of a direct attach (Tier 2).

### Tiers

| Tier | Scene | Path |
|---|---|---|
| **0** composite | anything | render-gl draws the scene into the `wl_egl_window`; `eglSwapBuffers` commits it to the toplevel |
| **1** hole punch | a `wl_vpc` video surface | video dmabuf → `wl_subsurface` placed **below** the toplevel; the GL pass punches an alpha-0 hole so it shows through |
| **2** passthrough | one opaque fullscreen dmabuf surface, scanout-eligible modifier, untransformed | the client dmabuf is attached **directly** to the toplevel, skipping the GL composite; the parent can scan it out |

Tier 2 is chosen by the `SceneClassifier` (in the renderer module) after
`WSTGL_PROMOTE_FRAMES` consecutive qualifying frames, and demotes immediately on
the first disqualifying frame.

### dmabuf negotiation seeding

So client allocations are passthrough-eligible from the first commit, the
provider builds a **FormatTable** = intersection( parent dmabuf feedback, local
`eglQueryDmaBufFormats/ModifiersEXT` ), scanout-eligible modifiers first. The
renderer module answers client `zwp_linux_dmabuf_v1` format/modifier queries from
it. The parent's render device is exposed via `WstGLGetDmabufMainDevice`.

### Frame pacing & presentation timing

`eglSwapBuffers` gates each swap on the previous commit's `wl_surface.frame`
callback, so the renderer produces at most one frame per host refresh (no wasted
GPU work, low latency). On occlusion the wait times out after
`WSTGL_FRAME_TIMEOUT_MS` and proceeds — a heartbeat, not a stall. When the host
offers `wp_presentation`, real commit-to-light latency and the refresh interval
are recorded and exposed through `WstGLGetStatsJson` / `SIGUSR2`.

### Input forwarding

The provider mirrors the parent `wl_seat` — keyboard, pointer, and touch — on
its dispatch thread and queues the events. The runner drains those queues on its
own thread (`WstGLDrainInput` / `WstGLDrainTouchFrame`) and injects each into the
compositor (`WstCompositorKeyEvent` / `WstCompositorPointer*` /
`WstCompositorTouchEvent`), so the `WstCompositor*` calls stay on one thread and
never clash with a reconfigure. Evdev keycodes and button codes pass through
unchanged (Westeros re-emits them to its own clients); modifiers are tracked from
keycodes, which is keymap-independent. Pointer and touch coordinates are
surface-local, and the toplevel is the output-sized composite surface, so they
map straight to output pixels. Touch events are assembled into the per-frame
`WstTouchSet` delta Westeros expects. Scroll/axis carries no Westeros injection
entry point and is not forwarded.

### Fractional scale (HiDPI)

When the host offers `wp_fractional_scale_v1`, the provider subscribes to the
toplevel's preferred scale. On a scale other than 1.0 it resizes the compositor
to the physical pixel size (logical × scale) and presents it back at the logical
size through a `wp_viewport`, so content renders at the output's density instead
of being upscaled. On a 1.0 output it is a no-op. Requires `wp_viewporter`; with
no viewport the scale is ignored (the surface renders at logical pixels).

---

## Build

```bash
meson setup build -Dprovider=wayland \
  -Dwcs_root=/path/to/wayland-cxx-scanner \
  -Dwesteros_root=/path/to/westeros            # optional: enables the renderer module + runner
meson compile -C build
meson test    -C build                         # unit tests (api-surface, scene-classifier)
```

`-Dwcs_root` must point at a `wayland-cxx-scanner` checkout (the tool under
`build/src/` and the header-only `wl/` framework under `include/`). Without
`-Dwesteros_root` (or if `libwesteros_compositor` isn't found there), the
renderer module and runner build as placeholders so the build stays green.

Westeros must be compiled with `ENABLE_LDBPROTOCOL` and the embedded platform
path (its `libwesteros_render_gl.so` then has undefined `WstGL*` / `eglGetDisplay`
symbols that this provider resolves at load time).

---

## Run

```bash
./run-westeros-desktop.sh            # 1280x720 on $WAYLAND_DISPLAY
./run-westeros-desktop.sh 960 540
```

The script `LD_PRELOAD`s the provider (so render-gl's `WstGL*`/`eglGetDisplay`
resolve to it) and sets `LD_LIBRARY_PATH` for Westeros's renderer module. Clients
then connect with `WAYLAND_DISPLAY=westeros-0`.

### Configuration (environment)

| Var | Default | Meaning |
|---|---|---|
| `WSTGL_PARENT_DISPLAY` | `$WAYLAND_DISPLAY` | parent socket |
| `WSTGL_TITLE` | `Westeros` | toplevel title |
| `WSTGL_CONFIGURE_TIMEOUT_MS` | `2000` | wait for the first xdg configure |
| `WSTGL_RESIZABLE` | `0` | `1` lifts the fixed size and honors parent resize configures |
| `WSTGL_FULLSCREEN` | `0` | `1` asks the parent to fullscreen the toplevel |
| `WSTGL_FRAME_TIMEOUT_MS` | `150` | occlusion heartbeat |
| `WSTGL_TIER_MAX` | `2` | 0 = composite only, 1 = +hole punch, 2 = +passthrough |
| `WSTGL_PROMOTE_FRAMES` | `3` | Tier 2 promotion hysteresis |
| `WSTGL_EXPLICIT_SYNC` | on | use `linux-drm-syncobj-v1` on the video surface when the parent offers it; `0` forces implicit |
| `WSTGL_STATS_SIGUSR2` | on | dump JSON stats to stderr on `SIGUSR2` |
| `WESTEROS_GL_DEBUG` | `0` | provider log verbosity |
| `WSTGL_RENDERER_MODULE` | `libwesteros_render_gl.so.0.0.0` | renderer the runner loads |
| `WSTGL_DISPLAY_NAME` / `WSTGL_OUTPUT_WIDTH` / `_HEIGHT` / `WSTGL_FRAMERATE` | `westeros-0` / `1280` / `720` / — | runner output config |

### Exit codes (supervisor contract)

| Code | Cause |
|---|---|
| 0 | signal, or the parent closed the toplevel |
| 69 | parent connection lost |
| 75 | parent raised a protocol error |
| 70 | compositor create / configure / start failure |

---

## Testing & verification

`meson test` runs the suite in `wayland/tests/`. It stays green headless: the
compositor-driven tests return 77 (meson "skip") when they cannot connect, so CI
sees them skipped and a desktop runs them for real.

Default group (no host compositor needed):

- **api-surface** — the provider exports exactly the `WstGL*` symbols the
  renderer references; the pixmap path reports unsupported without crashing.
- **scene-classifier** — the Tier 2 predicate and promotion/demotion hysteresis.
- **parent-eof** — forks a minimal mock compositor and kills it, confirming the
  provider reports `PARENT_EOF` (the exit-code contract), with no desktop session.

Live group (`--suite live`; skips without a host):

- **connection** — map and tear down an `xdg_toplevel`.
- **egl-render** — render frames through the interposers; pacing caps the rate.
- **format-table** — the FormatTable is a real parent∩EGL intersection.
- **tier2-passthrough** — a synthetic GBM dmabuf is attached directly and
  presented.
- **tier1-holepunch** — a synthetic video dmabuf below an alpha-0 composite hole,
  with explicit sync when the host offers it, presents cleanly.
- **soak** — 40 full-lifecycle cycles hold the descriptor count flat.

No stock client both maps on Westeros and produces a dmabuf, so the Tier 1/2
tests exercise the mechanisms directly with a synthetic dmabuf rather than a live
nested client (see the limitation above).

### Known limitation (why some paths are verified synthetically)

No client on a stock desktop both **maps on Westeros** and **produces a dmabuf**:
clients that produce dmabuf (`weston-simple-dmabuf-egl`) need xdg-shell, which
Westeros does not offer (it ships `wl_simple_shell`); clients that use
`wl_simple_shell` via Mesa wayland-egl cannot acquire a render device — Westeros
LDB is **v3** with no feedback-v4 `main_device` and no `wl_drm` here — and fall
back to software/SHM. So a *hardware* dmabuf nested client, and therefore the
live Tier 2 / Tier 1 client-driven paths, cannot be exercised on an unpatched
Westeros; the mechanisms and the classifier are each verified independently
instead. Unblocking needs Westeros to gain xdg-shell or a feedback-v4 patch (both
upstream, out of scope here).

---

## Files

| File | Purpose |
|---|---|
| `westeros-gl.h` | shared `WstGL*` C ABI (both backends) |
| `wayland/westeros-gl-wayland.cpp` | provider: connection, xdg lifecycle, EGL shadows, pacing, FormatTable, BufferBridge, tiers |
| `wayland/wstgl-wayland.h` | Wayland-backend C extension API |
| `wayland/westeros-render-wcs.cpp` | renderer module: seeding + SceneClassifier wiring |
| `wayland/scene_classifier.hpp` | pure Tier decision logic |
| `wayland/input_modifiers.hpp` | pure evdev → Westeros modifier tracking |
| `wayland/touch_tracker.hpp` | pure wl_touch → per-frame WstTouchSet assembly |
| `wayland/westeros-desktop.cpp` | runner (creates the compositor, injects input) |
| `wayland/tests/` | test suite (unit, mock-based, live) + `harness.hpp` |
| `wayland/meson.build` | wcs generation + all Wayland targets |
| `tools/verify-upstream-refs.sh` | grounding-reference gate against the pinned Westeros |

## License

Apache License 2.0 — see [`LICENSE`](LICENSE).
