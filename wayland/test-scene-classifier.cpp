// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// T-U13 -- SceneClassifier predicate and hysteresis (plan.md 3.6). Pure logic,
// no compositor needed.
#include "scene_classifier.hpp"

#include <cstdio>

namespace {

using wstgl::SceneClassifier;
using wstgl::SceneSnapshot;
using wstgl::Tier;
using wstgl::qualifiesTier2;

int g_failures = 0;
void expect(bool cond, const char* what) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
  }
}

// A snapshot that fully satisfies the Tier 2 predicate.
SceneSnapshot qualifying() {
  SceneSnapshot s;
  s.visibleSurfaceCount = 1;
  s.soleSurfaceIsDmabuf = true;
  s.formatScanoutEligible = true;
  s.opaque = true;
  s.untransformed = true;
  s.geometryMatchesOutput = true;
  s.tier1Active = false;
  return s;
}

void testPredicate() {
  expect(qualifiesTier2(qualifying()), "a fully-qualifying scene passes");

  // Each condition, violated in turn, must disqualify.
  { auto s = qualifying(); s.visibleSurfaceCount = 2; expect(!qualifiesTier2(s), "two surfaces disqualify"); }
  { auto s = qualifying(); s.visibleSurfaceCount = 0; expect(!qualifiesTier2(s), "zero surfaces disqualify"); }
  { auto s = qualifying(); s.soleSurfaceIsDmabuf = false; expect(!qualifiesTier2(s), "non-dmabuf buffer disqualifies"); }
  { auto s = qualifying(); s.formatScanoutEligible = false; expect(!qualifiesTier2(s), "non-scanout format disqualifies"); }
  { auto s = qualifying(); s.opaque = false; expect(!qualifiesTier2(s), "translucency disqualifies"); }
  { auto s = qualifying(); s.untransformed = false; expect(!qualifiesTier2(s), "a transform disqualifies"); }
  { auto s = qualifying(); s.geometryMatchesOutput = false; expect(!qualifiesTier2(s), "geometry mismatch disqualifies"); }
  { auto s = qualifying(); s.tier1Active = true; expect(!qualifiesTier2(s), "an active hole punch disqualifies"); }
}

void testHysteresis() {
  // Promotion requires exactly promoteFrames consecutive qualifying frames.
  SceneClassifier c(3);
  expect(c.classify(qualifying()) == Tier::Composite, "frame 1: not yet promoted");
  expect(c.classify(qualifying()) == Tier::Composite, "frame 2: not yet promoted");
  expect(c.classify(qualifying()) == Tier::Passthrough, "frame 3: promoted");
  expect(c.classify(qualifying()) == Tier::Passthrough, "frame 4: stays promoted");

  // A single disqualifying frame demotes immediately...
  SceneSnapshot bad = qualifying();
  bad.opaque = false;
  expect(c.classify(bad) == Tier::Composite, "disqualifying frame demotes at once");

  // ...and the promotion counter resets (must re-earn all 3 frames).
  expect(c.classify(qualifying()) == Tier::Composite, "re-promote frame 1");
  expect(c.classify(qualifying()) == Tier::Composite, "re-promote frame 2");
  expect(c.classify(qualifying()) == Tier::Passthrough, "re-promote frame 3");

  // An interrupted streak restarts the count.
  SceneClassifier c2(3);
  c2.classify(qualifying());
  c2.classify(qualifying());
  c2.classify(bad);  // breaks the streak at 2
  expect(c2.classify(qualifying()) == Tier::Composite, "interrupted streak: frame 1");
  expect(c2.classify(qualifying()) == Tier::Composite, "interrupted streak: frame 2");
  expect(c2.classify(qualifying()) == Tier::Passthrough, "interrupted streak: frame 3");

  // A promote threshold of 1 promotes on the first qualifying frame.
  SceneClassifier c1(1);
  expect(c1.classify(qualifying()) == Tier::Passthrough, "promoteFrames=1 promotes immediately");
}

}  // namespace

int main() {
  testPredicate();
  testHysteresis();
  if (g_failures == 0)
    std::printf("scene-classifier: predicate and hysteresis OK\n");
  return g_failures ? 1 : 0;
}
