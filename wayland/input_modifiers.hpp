// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// input_modifiers.hpp -- Pure evdev-keycode -> WstKeyboard_modifiers tracking for
// the Wayland nested backend. No Wayland or Westeros dependencies, so it unit
// tests standalone. The derived mask uses the WstKeyboard_modifiers bit layout,
// which the runner forwards to WstCompositorKeyEvent unchanged.
#ifndef WSTGL_INPUT_MODIFIERS_HPP_
#define WSTGL_INPUT_MODIFIERS_HPP_

#include <cstdint>

#include <linux/input-event-codes.h>

namespace wstgl {

// WstKeyboard_modifiers bits (mirrored from westeros-compositor.h so this header
// stays dependency-free).
enum : uint32_t {
  kModShift = 1u << 0,
  kModAlt = 1u << 1,
  kModCtrl = 1u << 2,
  kModCaps = 1u << 3,
  kModMeta = 1u << 4,
};

// Tracks modifier state from evdev key transitions. Left and right keys of a pair
// are tracked independently, so releasing one while the other is held keeps the
// modifier active. Caps lock latches (toggles on each press). Working from
// keycodes is keymap-independent, unlike the wl_keyboard.modifiers mask whose bit
// meanings depend on the active layout.
class ModifierTracker {
 public:
  // Apply a key transition (pressed = down, else up).
  void key(uint32_t code, bool pressed) {
    switch (code) {
      case KEY_LEFTSHIFT:  set(kHeldLShift, pressed); break;
      case KEY_RIGHTSHIFT: set(kHeldRShift, pressed); break;
      case KEY_LEFTCTRL:   set(kHeldLCtrl, pressed);  break;
      case KEY_RIGHTCTRL:  set(kHeldRCtrl, pressed);  break;
      case KEY_LEFTALT:    set(kHeldLAlt, pressed);   break;
      case KEY_RIGHTALT:   set(kHeldRAlt, pressed);   break;
      case KEY_LEFTMETA:   set(kHeldLMeta, pressed);  break;
      case KEY_RIGHTMETA:  set(kHeldRMeta, pressed);  break;
      case KEY_CAPSLOCK:   if (pressed) caps_ = !caps_; break;
      default: break;
    }
  }

  // The WstKeyboard_modifiers mask for the current state.
  uint32_t mask() const {
    uint32_t m = 0;
    if (held_ & (kHeldLShift | kHeldRShift)) m |= kModShift;
    if (held_ & (kHeldLCtrl | kHeldRCtrl)) m |= kModCtrl;
    if (held_ & (kHeldLAlt | kHeldRAlt)) m |= kModAlt;
    if (held_ & (kHeldLMeta | kHeldRMeta)) m |= kModMeta;
    if (caps_) m |= kModCaps;
    return m;
  }

 private:
  enum : uint32_t {
    kHeldLShift = 1u << 0,
    kHeldRShift = 1u << 1,
    kHeldLCtrl = 1u << 2,
    kHeldRCtrl = 1u << 3,
    kHeldLAlt = 1u << 4,
    kHeldRAlt = 1u << 5,
    kHeldLMeta = 1u << 6,
    kHeldRMeta = 1u << 7,
  };
  void set(uint32_t bit, bool on) { held_ = on ? (held_ | bit) : (held_ & ~bit); }

  uint32_t held_ = 0;
  bool caps_ = false;
};

}  // namespace wstgl

#endif  // WSTGL_INPUT_MODIFIERS_HPP_
