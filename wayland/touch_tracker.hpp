// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// touch_tracker.hpp -- Pure wl_touch -> per-frame touch-set assembly for the
// Wayland nested backend. wl_touch delivers down/motion/up as separate events
// grouped by a frame; WstCompositorTouchEvent instead wants a per-frame delta
// where each active touch is tagged starting, moved, or stopping. This tracks
// the active points and, on each frame, emits the ones with activity. No Wayland
// or Westeros dependencies, so it unit tests standalone.
#ifndef WSTGL_TOUCH_TRACKER_HPP_
#define WSTGL_TOUCH_TRACKER_HPP_

#include <vector>

namespace wstgl {

// Per-frame activity flags (must match WSTGL_TOUCH_* in wstgl-wayland.h).
enum : int {
  kTouchStarting = 1,  // touch-down this frame
  kTouchMoved = 2,     // moved this frame
  kTouchStopping = 4,  // touch-up this frame
};

struct TouchPointOut {
  int id;
  int x;
  int y;
  int flags;
};

class TouchTracker {
 public:
  void down(int id, int x, int y) {
    if (Point* p = find(id)) {  // stale id: treat as a fresh down
      p->x = x;
      p->y = y;
      p->starting = true;
      p->stopping = false;
      return;
    }
    points_.push_back(Point{id, x, y, true, false, false});
  }

  void motion(int id, int x, int y) {
    if (Point* p = find(id)) {
      p->x = x;
      p->y = y;
      p->moved = true;
    }
  }

  void up(int id) {
    if (Point* p = find(id))
      p->stopping = true;
  }

  // A cancelled sequence maps to a touch-up for every active point.
  void cancel() {
    for (Point& p : points_)
      p.stopping = true;
  }

  // Write the points with activity this frame to out[] (up to max) and return the
  // count. Clears the per-frame flags and drops the lifted points afterwards, so
  // a still-held touch produces nothing until it next moves or lifts.
  int frame(TouchPointOut* out, int max) {
    int n = 0;
    for (const Point& p : points_) {
      if ((p.starting || p.moved || p.stopping) && n < max) {
        const int flags = (p.starting ? kTouchStarting : 0) |
                          (p.moved ? kTouchMoved : 0) |
                          (p.stopping ? kTouchStopping : 0);
        out[n++] = TouchPointOut{p.id, p.x, p.y, flags};
      }
    }
    std::vector<Point> keep;
    keep.reserve(points_.size());
    for (Point& p : points_) {
      if (p.stopping)
        continue;  // lifted -- drop it
      p.starting = false;
      p.moved = false;
      keep.push_back(p);
    }
    points_.swap(keep);
    return n;
  }

  // Number of active touch points (for tests / diagnostics).
  int activeCount() const { return static_cast<int>(points_.size()); }

 private:
  struct Point {
    int id;
    int x;
    int y;
    bool starting;
    bool moved;
    bool stopping;
  };
  Point* find(int id) {
    for (Point& p : points_)
      if (p.id == id)
        return &p;
    return nullptr;
  }
  std::vector<Point> points_;
};

}  // namespace wstgl

#endif  // WSTGL_TOUCH_TRACKER_HPP_
