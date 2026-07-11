// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The westeros-gl Contributors
//
// Parent-death exit-code contract: fork a minimal mock compositor (offers just
// wl_compositor + xdg_wm_base, enough for WstGLInit), connect to it, kill it,
// and confirm the provider reports PARENT_EOF. Self-contained -- it makes its
// own parent, so it needs no desktop session (only an XDG_RUNTIME_DIR for the
// socket; skips otherwise).
#include "wstgl-wayland.h"

extern "C" {
#include <wayland-server-core.h>
extern const struct wl_interface wl_compositor_interface;
extern const struct wl_interface xdg_wm_base_interface;
}

#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define WSTGL_TEST_SKIP 77

namespace {

void BindCompositor(wl_client* cl, void* /*d*/, uint32_t v, uint32_t id) {
  wl_resource_create(cl, &wl_compositor_interface, static_cast<int>(v), id);
}
void BindXdg(wl_client* cl, void* /*d*/, uint32_t v, uint32_t id) {
  wl_resource_create(cl, &xdg_wm_base_interface, static_cast<int>(v), id);
}

// Child: run a mock display until killed. Writes the socket name (or "" on
// failure) to the pipe so the parent can connect.
[[noreturn]] void RunMock(int wfd) {
  wl_display* d = wl_display_create();
  const char* name = d ? wl_display_add_socket_auto(d) : nullptr;
  const char* out = name ? name : "";
  ssize_t r = write(wfd, out, std::strlen(out) + 1);
  (void)r;
  close(wfd);
  if (name) {
    wl_global_create(d, &wl_compositor_interface, 4, nullptr, BindCompositor);
    wl_global_create(d, &xdg_wm_base_interface, 1, nullptr, BindXdg);
    wl_display_run(d);
  }
  _exit(0);
}

}  // namespace

int main() {
  int pfd[2];
  if (pipe(pfd) != 0)
    return WSTGL_TEST_SKIP;
  const pid_t pid = fork();
  if (pid < 0)
    return WSTGL_TEST_SKIP;
  if (pid == 0) {
    close(pfd[0]);
    RunMock(pfd[1]);
  }
  close(pfd[1]);
  char name[64] = {0};
  const ssize_t got = read(pfd[0], name, sizeof name - 1);
  close(pfd[0]);
  if (got <= 1 || name[0] == '\0') {
    std::fprintf(stderr, "SKIP: mock parent has no socket (no XDG_RUNTIME_DIR?)\n");
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
    return WSTGL_TEST_SKIP;
  }

  setenv("WSTGL_PARENT_DISPLAY", name, 1);
  WstGLCtx* c = WstGLInit();
  if (!c) {
    std::fprintf(stderr, "SKIP: could not init against the mock parent\n");
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
    return WSTGL_TEST_SKIP;
  }

  // Kill the parent; the provider's dispatch thread should see EOF.
  kill(pid, SIGKILL);
  waitpid(pid, nullptr, 0);

  WstGLShutdownReason reason = WSTGL_SHUTDOWN_NONE;
  for (int i = 0; i < 200 && reason == WSTGL_SHUTDOWN_NONE; ++i) {
    reason = WstGLGetShutdownReason(nullptr);
    usleep(25 * 1000);
  }
  std::fprintf(stderr, "parent-eof: shutdown reason = %d\n", reason);
  WstGLTerm(c);

  if (reason != WSTGL_SHUTDOWN_PARENT_EOF) {
    std::fprintf(stderr, "FAIL: expected PARENT_EOF (2)\n");
    return 1;
  }
  std::printf("parent-eof: parent death reported as PARENT_EOF\n");
  return 0;
}
