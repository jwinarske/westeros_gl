// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// wl_touch -> per-frame WstTouchSet delta assembly. Pure logic, no compositor.
// Guards the tracker the provider uses to turn streamed touch events into the
// per-frame deltas WstCompositorTouchEvent expects.
#include "touch_tracker.hpp"

#include <cstdio>

namespace {

using wstgl::kTouchMoved;
using wstgl::kTouchStarting;
using wstgl::kTouchStopping;
using wstgl::TouchPointOut;
using wstgl::TouchTracker;

int g_failures = 0;
void expect(bool cond, const char* what) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
  }
}

}  // namespace

int main() {
  // A single tap: down in one frame, up in the next; nothing afterwards.
  {
    TouchTracker t;
    TouchPointOut o[8];
    t.down(1, 10, 20);
    int n = t.frame(o, 8);
    expect(n == 1 && o[0].id == 1 && o[0].x == 10 && o[0].y == 20 &&
               o[0].flags == kTouchStarting,
           "down emits one starting point");
    t.up(1);
    n = t.frame(o, 8);
    expect(n == 1 && o[0].id == 1 && o[0].flags == kTouchStopping,
           "up emits one stopping point");
    n = t.frame(o, 8);
    expect(n == 0 && t.activeCount() == 0, "lifted touch is gone");
  }

  // Down, then motion, then up -- each in its own frame.
  {
    TouchTracker t;
    TouchPointOut o[8];
    t.down(1, 0, 0);
    t.frame(o, 8);
    t.motion(1, 5, 7);
    int n = t.frame(o, 8);
    expect(n == 1 && o[0].flags == kTouchMoved && o[0].x == 5 && o[0].y == 7,
           "motion emits one moved point at the new position");
    t.up(1);
    n = t.frame(o, 8);
    expect(n == 1 && o[0].flags == kTouchStopping && o[0].x == 5 && o[0].y == 7,
           "up keeps the last position");
  }

  // A still-held touch produces nothing until it moves or lifts.
  {
    TouchTracker t;
    TouchPointOut o[8];
    t.down(1, 3, 3);
    t.frame(o, 8);
    const int n = t.frame(o, 8);
    expect(n == 0 && t.activeCount() == 1, "held-but-still touch emits nothing");
  }

  // Two fingers tracked independently.
  {
    TouchTracker t;
    TouchPointOut o[8];
    t.down(1, 0, 0);
    t.down(2, 100, 100);
    int n = t.frame(o, 8);
    expect(n == 2, "both downs emit");
    t.motion(1, 1, 1);
    n = t.frame(o, 8);
    expect(n == 1 && o[0].id == 1 && o[0].flags == kTouchMoved,
           "only the moved finger emits; the held one is silent");
    t.up(2);
    n = t.frame(o, 8);
    expect(n == 1 && o[0].id == 2 && o[0].flags == kTouchStopping,
           "the lifted finger emits, still one active");
    expect(t.activeCount() == 1, "one finger remains");
  }

  // Down and motion within the same frame: starting flag plus the moved position.
  {
    TouchTracker t;
    TouchPointOut o[8];
    t.down(1, 0, 0);
    t.motion(1, 9, 9);
    const int n = t.frame(o, 8);
    expect(n == 1 && (o[0].flags & kTouchStarting) && (o[0].flags & kTouchMoved) &&
               o[0].x == 9 && o[0].y == 9,
           "down+motion in one frame carries both flags at the new position");
  }

  // Cancel turns every active touch into a stopping point.
  {
    TouchTracker t;
    TouchPointOut o[8];
    t.down(1, 0, 0);
    t.down(2, 5, 5);
    t.frame(o, 8);  // consume the starts
    t.cancel();
    const int n = t.frame(o, 8);
    expect(n == 2 && (o[0].flags & kTouchStopping) && (o[1].flags & kTouchStopping),
           "cancel stops all points");
    expect(t.activeCount() == 0, "no points remain after cancel");
  }

  if (g_failures) {
    std::fprintf(stderr, "touch-tracker: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("touch-tracker: all checks passed\n");
  return 0;
}
