// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// Placeholder westeros-desktop, built only when a Westeros compositor library
// is not available at configure time (-Dwesteros_root). The real runner in
// westeros-desktop.cpp links libwesteros_compositor; this keeps the runner target
// present so the build stays green without a Westeros tree.
#include <cstdio>

int main(int, char**) {
  std::fprintf(stderr,
      "westeros-desktop: built without Westeros; configure with -Dwesteros_root "
      "to build the real runner\n");
  return 0;
}
