<!-- SPDX-License-Identifier: Apache-2.0 -->
# westeros-gl

A standalone **graphics backend for the [Westeros](https://github.com/rdkcentral/westeros) Wayland compositor** — the `libwesteros_gl.so` that Westeros's GL renderer draws through. Two interchangeable providers share one `westeros-gl.h` ABI and soname, selected at build time with `-Dprovider`:

| `-Dprovider` | Backend | Doc |
|---|---|---|
| `drm` *(default)* | Westeros as **DRM master** on `/dev/dri/cardN` (libdrm/GBM/EGL via [drm-cxx](../drm-cxx)) | this file |
| `wayland` | Westeros **nested as an `xdg_toplevel`** inside a desktop session, with zero-copy dmabuf passthrough | [`WAYLAND.md`](WAYLAND.md) |

The rest of this file documents the **DRM** backend.

---

## Motivation

Westeros ships a GL renderer (`libwesteros_render_gl`) and a sample compositor, but **not** the backend that actually drives KMS. In `rdkcentral/westeros` the renderer and sample app call a small `WstGL*` API:

```c
WstGLInit / WstGLTerm
WstGLCreateNativeWindow / WstGLDestroyNativeWindow
WstGLGetNativePixmap / …Dimensions / …EGLNativePixmap / …Release
```

…whose implementation (`libwesteros_gl.so`, a.k.a. `westeros-soc-drm`) is delivered separately by the SoC/RDK vendor layer and is gated behind `./configure --enable-embedded --enable-modules` (`AC_CONFIG_SUBDIRS([drm/modules])`). That `drm/modules` source is **not present in the westeros repo on any branch**, so on a generic Linux box Westeros can only run nested under another compositor or as an X11/GLUT desktop demo — never as DRM master.

`westeros-gl` fills that gap with a clean, generic implementation:

- **No RDK/SoC dependency.** Pure libdrm/GBM/EGL + drm-cxx.
- **Graphics-first.** Gets a compositor on screen; the hardware-video plane path (`wl_vpc`) is a clear phase-2 extension.
- **drm-cxx for the hard DRM bits** (device, atomic, planes, page-flip, scene).

The `WstGL*` contract here was reconstructed from every call site in `westeros-render-gl.cpp`, `westeros-render-embedded.cpp`, `westeros-main.cpp`, and `test/test-render.cpp`; see `westeros-gl.h` for the derivation notes.

---

## Architecture

Westeros's GL renderer does its **own** EGL setup. In DRM-master mode it calls:

```c
eglGetDisplay(EGL_DEFAULT_DISPLAY)                        // render-gl.cpp:1813
eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)WstGLCreateNativeWindow(...), ...)
eglSwapBuffers(dpy, surf)                                 // per frame
```

For GBM the native window must be a `struct gbm_surface*`. Two things still have to be injected that Westeros never does itself — so, exactly like the RDK backend (`LD_PRELOAD=libwesteros_gl.so` in `docs/ref/runtime-conf.txt`), `westeros-gl` is **both a `WstGL*` provider and an EGL interposer**:

```
            ┌────────────────────────── westeros (sample app) ──────────────────────────┐
            │  libwesteros_render_gl  ──calls──►  WstGLInit / WstGLCreateNativeWindow     │
            │                          ──calls──►  eglGetDisplay / CreateWindowSurface /  │
            │                                      eglSwapBuffers                         │
            └───────────────┬───────────────────────────────────────────┬───────────────┘
                            │ WstGL* (gbm_surface)                       │ EGL (interposed)
                            ▼                                            ▼
        ┌──────────────────────────────────  libwesteros_gl  ──────────────────────────────────┐
        │  WstGLInit            drm::Device::open(WESTEROS_DRM_CARD) + caps; gbm_create_device   │
        │  WstGLCreateNativeWindow   gbm_surface_create(mode w×h)                                │
        │  eglGetDisplay(EGL_DEFAULT_DISPLAY)  → eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR,gbm) │
        │  eglCreateWindowSurface              → record EGLSurface → gbm_surface                 │
        │  eglSwapBuffers                      → lock front bo → AddFB2 → modeset / page-flip    │
        └───────────────────────────────────────────┬──────────────────────────────────────────┘
                                                     ▼
                                drm-cxx ── Device / atomic / planes / page-flip / scene
                                                     ▼
                                          /dev/dri/cardN  (DRM master)
```

- The first `eglSwapBuffers` on a surface triggers the KMS **modeset**; subsequent swaps **page-flip** the CRTC.
- `WESTEROS_DRM_CARD` selects the device (default `/dev/dri/card0`); `WESTEROS_GL_DEBUG` controls logging.

### Status / scope

| Area | State |
|---|---|
| Device open + capability negotiation | ✅ drm-cxx `Device::open`, `enable_universal_planes`, `enable_atomic` |
| Output discovery (connector/CRTC/mode) | ✅ preferred mode (raw libdrm; migrate to drm-cxx display enum) |
| Scanout surface + present | ✅ legacy `drmModeSetCrtc` + `drmModePageFlip`, one frame in flight |
| EGL interposition | ✅ `eglGetDisplay` / `eglCreateWindowSurface` / `eglSwapBuffers` |
| Video plane (`wl_vpc`) pixmap path | ⏳ stubbed (graphics-only) |
| Atomic present, modifiers, hotplug, libseat VT switch | ⏳ TODO (see source) |

This is a working **scaffold**: correct ABI and a real on-screen modeset, with production hardening (atomic + `drm::modeset::PageFlip` / `drm::scene::LayerScene`, `drm::gbm::Buffer` FB lifetime, `gbm_surface_create_with_modifiers2`, `WESTEROS_GL_MODE`, hardware-plane video) called out inline as TODOs.

---

## How to build

Requires a C++23 toolchain, meson/ninja, and a built [drm-cxx](../drm-cxx) (plus its deps: libdrm, gbm, libinput, libudev, xkbcommon, libdisplay-info, vulkan, fmt), and EGL/GLESv2 headers.

```bash
# Point -Ddrm_cxx_root at a drm-cxx *build* dir (has the drm-cxx/ header symlink
# and src/libdrm-cxx.so). Default is ../drm-cxx/builddir.
meson setup build -Ddrm_cxx_root=/path/to/drm-cxx/builddir
meson compile -C build
# -> build/libwesteros_gl.so.0.0.0   and   build/wstgl-selftest
```

---

## How to test (standalone — no Westeros)

`wstgl-selftest` drives only the backend (`WstGLInit` → `WstGLCreateNativeWindow` → EGL/GLES `glClear` → swap), fading the panel **green → red**. A pass proves modeset + page-flip on the card in isolation. **Run from a free VT** (it takes DRM master) with the backend `LD_PRELOAD`ed so its EGL interposers win:

```bash
export WESTEROS_DRM_CARD=/dev/dri/card1
export WESTEROS_GL_DEBUG=1
export LD_PRELOAD=$PWD/build/libwesteros_gl.so.0.0.0
./build/wstgl-selftest 240
```

Expected: `OK: WstGLInit` → `output: connector … crtc … mode …` → `eglGetDisplay -> gbm platform display` → `modeset done on crtc …` → `OK: presented 240 frames` → `DONE`. Against a missing/held card it fails cleanly at `WstGLInit`.

---

## How to run (Westeros as DRM master)

Build Westeros against this header with the KMS path enabled, then launch on a free VT:

```bash
# In the westeros tree, configure against this project:
GL=/mnt/raid10/workspace-automation/app/westeros_gl
./configure --enable-embedded --enable-rendergl --enable-app --enable-ldbprotocol \
            CPPFLAGS="-I$GL <existing includes>" \
            LDFLAGS="-L$GL/build <existing libdirs>"
make

# Launch (free VT):
export XDG_RUNTIME_DIR=/run/user/$(id -u)
export WESTEROS_DRM_CARD=/dev/dri/card1
export WESTEROS_GL_DEBUG=1
export LD_PRELOAD=$GL/build/libwesteros_gl.so.0.0.0
export LD_LIBRARY_PATH=$PWD/.libs:$GL/build:$PWD/external/install/lib:$LD_LIBRARY_PATH
.libs/westeros --renderer libwesteros_render_gl.so.0.0.0 --display westeros-0
```

> The card must be free (no X/Wayland/other compositor holding it) and have a connected output.

---

## Files

| File | Purpose |
|---|---|
| `westeros-gl.h` | Reconstructed `WstGL*` contract (extern "C" ABI) |
| `westeros-gl-drm.cpp` | Backend implementation + EGL interposers |
| `wstgl-selftest.cpp` | Standalone KMS smoke test |
| `meson.build` / `meson.options` | Build (`libwesteros_gl.so` + self-test) |
| `.clang-format` / `.clang-tidy` | Style + static analysis (Chromium base) |
| `LICENSE` | Apache License 2.0 (matches Westeros) |

## License

Apache License 2.0 — see [`LICENSE`](LICENSE). Matches the licensing of Westeros itself.
