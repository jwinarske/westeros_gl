// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// scene_classifier.hpp -- Tier decision for the Wayland nested backend
// (plan.md 3.6). Pure logic, no Wayland or Westeros dependencies: the renderer
// module feeds it a per-frame SceneSnapshot and it returns the tier, applying
// promotion hysteresis and immediate demotion. Kept header-only so it can be
// unit-tested in isolation and compiled into the renderer module.
#ifndef WSTGL_SCENE_CLASSIFIER_HPP_
#define WSTGL_SCENE_CLASSIFIER_HPP_

namespace wstgl {

// Tier 1 (hole punch) is not decided here; the classifier chooses between the
// GL composite (Tier 0) and fullscreen dmabuf passthrough (Tier 2).
enum class Tier { Composite = 0, Passthrough = 2 };

// Everything the Tier 2 predicate needs about a composite frame's scene. The
// renderer module fills this from the surfaces it tracks.
struct SceneSnapshot {
  int visibleSurfaceCount = 0;      // committed, visible surfaces
  bool soleSurfaceIsDmabuf = false; // the single surface's buffer is an LDB dmabuf
  bool formatScanoutEligible = false;  // its format+modifier is in the FormatTable
  bool opaque = false;              // opaque region covers the surface, alpha == 1
  bool untransformed = false;       // no rotation / transform
  bool geometryMatchesOutput = false;  // surface == output, or viewport-scalable
  bool tier1Active = false;         // a wl_vpc hole-punch subsurface is active
};

// The Tier 2 predicate (plan.md 3.6): every condition must hold.
inline bool qualifiesTier2(const SceneSnapshot& s) {
  return s.visibleSurfaceCount == 1 && s.soleSurfaceIsDmabuf &&
         s.formatScanoutEligible && s.opaque && s.untransformed &&
         s.geometryMatchesOutput && !s.tier1Active;
}

// Applies hysteresis: promote to Tier 2 only after `promoteFrames` consecutive
// qualifying frames; demote to Tier 0 immediately on the first disqualifying
// frame (so a demote frame is composited in the same vsync, no gap).
class SceneClassifier {
 public:
  explicit SceneClassifier(int promoteFrames = 3)
      : promoteFrames_(promoteFrames < 1 ? 1 : promoteFrames) {}

  Tier classify(const SceneSnapshot& s) {
    if (qualifiesTier2(s)) {
      if (tier_ == Tier::Passthrough)
        return tier_;  // already promoted; stay
      if (++qualifying_ >= promoteFrames_) {
        tier_ = Tier::Passthrough;
        qualifying_ = 0;
      }
      return tier_;  // Composite until the promotion threshold is reached
    }
    qualifying_ = 0;  // any disqualifying frame demotes immediately
    tier_ = Tier::Composite;
    return tier_;
  }

  [[nodiscard]] Tier tier() const { return tier_; }
  [[nodiscard]] int promoteFrames() const { return promoteFrames_; }

 private:
  int promoteFrames_;
  int qualifying_ = 0;
  Tier tier_ = Tier::Composite;
};

}  // namespace wstgl

#endif  // WSTGL_SCENE_CLASSIFIER_HPP_
