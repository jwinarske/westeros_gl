// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// Evdev-keycode -> WstKeyboard_modifiers tracking. Pure logic, no compositor
// needed. Guards the mapping the provider applies to parent keyboard events
// before forwarding them to WstCompositorKeyEvent.
#include "input_modifiers.hpp"

#include <cstdio>

namespace {

using wstgl::kModAlt;
using wstgl::kModCaps;
using wstgl::kModCtrl;
using wstgl::kModMeta;
using wstgl::kModShift;
using wstgl::ModifierTracker;

int g_failures = 0;
void expect(bool cond, const char* what) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
  }
}

constexpr bool kDown = true;
constexpr bool kUp = false;

}  // namespace

int main() {
  // A held modifier is set on press and cleared on release.
  {
    ModifierTracker t;
    t.key(KEY_LEFTSHIFT, kDown);
    expect(t.mask() == kModShift, "left shift down sets shift");
    t.key(KEY_LEFTSHIFT, kUp);
    expect(t.mask() == 0, "left shift up clears shift");
  }

  // Left and right of a pair are tracked independently: releasing one while the
  // other is held keeps the modifier active.
  {
    ModifierTracker t;
    t.key(KEY_LEFTCTRL, kDown);
    t.key(KEY_RIGHTCTRL, kDown);
    expect(t.mask() == kModCtrl, "either ctrl sets the ctrl bit");
    t.key(KEY_LEFTCTRL, kUp);
    expect(t.mask() == kModCtrl, "ctrl stays set while the other ctrl is held");
    t.key(KEY_RIGHTCTRL, kUp);
    expect(t.mask() == 0, "ctrl clears once both are released");
  }

  // Distinct modifiers accumulate independently.
  {
    ModifierTracker t;
    t.key(KEY_LEFTALT, kDown);
    t.key(KEY_LEFTMETA, kDown);
    expect(t.mask() == (kModAlt | kModMeta), "alt and meta accumulate");
    t.key(KEY_LEFTALT, kUp);
    expect(t.mask() == kModMeta, "releasing alt leaves meta");
  }

  // Caps lock latches: toggles on press, ignores release.
  {
    ModifierTracker t;
    t.key(KEY_CAPSLOCK, kDown);
    expect(t.mask() == kModCaps, "caps press turns the lock on");
    t.key(KEY_CAPSLOCK, kUp);
    expect(t.mask() == kModCaps, "caps release does not toggle");
    t.key(KEY_CAPSLOCK, kDown);
    expect(t.mask() == 0, "a second caps press turns the lock off");
  }

  // A non-modifier key never changes the mask.
  {
    ModifierTracker t;
    t.key(KEY_LEFTSHIFT, kDown);
    t.key(KEY_A, kDown);
    expect(t.mask() == kModShift, "a letter down is inert");
    t.key(KEY_A, kUp);
    expect(t.mask() == kModShift, "a letter up is inert");
  }

  if (g_failures) {
    std::fprintf(stderr, "input-modifiers: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("input-modifiers: all checks passed\n");
  return 0;
}
