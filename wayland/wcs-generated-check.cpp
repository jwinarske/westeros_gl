// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// Compile-check for the wcs-generated client bindings. Including every
// generated header in one translation unit proves they compile against the
// header-only wl/ framework at the project's C++ standard. This also locks the
// RK-6 guard: the ArgType::NewId LP64 defect class (a truncating `.n` read of a
// new_id event argument) is absent in the pinned wcs -- every generated event
// path reads object/new_id args via the 64-bit `wl_argument::o` member. If a
// future wcs bump reintroduces the defect, the generated code fails to build
// here rather than corrupting a proxy pointer at runtime.
//
// The headers are generated into the build tree by custom_target()s in
// meson.build; the basenames below match those outputs.
#include "wayland_client.hpp"
#include "xdg_shell_client.hpp"
#include "xdg_decoration_client.hpp"
#include "viewporter_client.hpp"
#include "fractional_scale_client.hpp"
#include "linux_dmabuf_client.hpp"
#include "presentation_time_client.hpp"

// Nothing to run; success is that this translation unit compiles.
namespace {
[[maybe_unused]] void wcs_generated_check() {}
}  // namespace
