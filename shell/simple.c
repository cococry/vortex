/*
 * Copyright (c) 2026 Luca Machiedo
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#define _GNU_SOURCE

#include <linux/input-event-codes.h>
#include <vortex-client/vortex.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

struct shell_t {
  struct vt_state_t  *state;
  struct vt_window_t *target;
  bool                dirty, pending, quit;
};

static volatile sig_atomic_t stopping;

static void _focus(struct shell_t *shell, struct vt_window_t *window,
                   bool raise);
static void _restore_focus(struct shell_t *shell, struct vt_window_t *skip);
static void _added(struct vt_window_t *window, void *data);
static void _closed(struct vt_window_t *window, void *data);
static void _hover(struct vt_window_t *window, void *data);
static void _button(struct vt_window_t *window, uint32_t serial,
                    uint32_t button, bool pressed, void *data);
static void _activate(struct vt_window_t *window, void *data);
static void _mode(struct vt_window_t *window, enum vt_window_mode_t mode,
                  struct wl_output *output, void *data);
static void _minimize(struct vt_window_t *window, void *data);
static void _interact(struct vt_window_t *window, uint32_t serial,
                      uint32_t edges, void *data);
static void _done(uint32_t serial, void *data);
static void _drag(enum vt_binding_event_t          event,
                  const struct vt_pointer_event_t *pointer, void *data);
static void _resize(enum vt_binding_event_t          event,
                    const struct vt_pointer_event_t *pointer, void *data);
static void _close(enum vt_binding_event_t event, void *data);
static void _terminal(enum vt_binding_event_t event, void *data);
static void _quit(enum vt_binding_event_t event, void *data);
static bool _setup(struct shell_t *shell);
static void _signal(int sig);
static bool _run(struct shell_t *shell);
static const char *_server_path(char *path, size_t size);

static void _focus(struct shell_t *shell, struct vt_window_t *window,
                   bool raise) {
  if (raise)
    vt_window_raise(window);

  vt_focus(shell->state, window);
  shell->target = window;
  shell->dirty = true;
}

static void _restore_focus(struct shell_t *shell, struct vt_window_t *skip) {
  /* the window we're minimizing is still in the history until the next commit
   */
  struct vt_window_t *recent = NULL;

  while ((recent = vt_get_recent_window(shell->state, recent))) {
    if (recent != skip && !vt_window_is_minimized(recent)) {
      _focus(shell, recent, false);
      return;
    }
  }

  _focus(shell, NULL, false);
}

static void _added(struct vt_window_t *window, void *data) {
  if (!vt_window_is_minimized(window))
    _focus(data, window, false);
}

static void _closed(struct vt_window_t *window, void *data) {
  struct shell_t *shell = data;

  if (shell->target == window || !shell->target)
    _restore_focus(shell, window);
}

static void _hover(struct vt_window_t *window, void *data) {
  struct shell_t *shell = data;

  if (window && window != shell->target)
    _focus(shell, window, false);
}

static void _button(struct vt_window_t *window, uint32_t serial,
                    uint32_t button, bool pressed, void *data) {
  (void)serial;
  (void)button;

  if (pressed)
    _focus(data, window, true);
}

static void _activate(struct vt_window_t *window, void *data) {
  if (vt_window_is_minimized(window))
    vt_window_set_minimized(window, false);

  _focus(data, window, true);
}

static void _mode(struct vt_window_t *window, enum vt_window_mode_t mode,
                  struct wl_output *output, void *data) {
  struct shell_t *shell = data;
  vt_window_set_mode(window, mode, output);
  shell->dirty = true;
}

static void _minimize(struct vt_window_t *window, void *data) {
  struct shell_t *shell = data;
  vt_window_set_minimized(window, true);
  shell->dirty = true;

  if (shell->target == window)
    _restore_focus(shell, window);
}

static void _interact(struct vt_window_t *window, uint32_t serial,
                      uint32_t edges, void *data) {
  if (!window || vt_window_get_mode(window) != VT_WINDOW_NORMAL)
    return;

  /* once the server has the press serial it can handle the whole drag */
  _focus(data, window, true);
  vt_window_begin_interaction(window, serial, edges);
}

static void _done(uint32_t serial, void *data) {
  struct shell_t *shell = data;

  if (!serial)
    return;

  shell->pending = false;
  /* a newer focus request may already be waiting for this ack */

  if (!shell->dirty)
    shell->target = vt_get_focused_window(shell->state);
}

static void _drag(enum vt_binding_event_t          event,
                  const struct vt_pointer_event_t *pointer, void *data) {
  if (event == VT_BINDING_PRESSED)
    _interact(pointer->window, pointer->serial, 0, data);
}

static void _resize(enum vt_binding_event_t          event,
                    const struct vt_pointer_event_t *pointer, void *data) {
  if (event == VT_BINDING_PRESSED)
    _interact(pointer->window, pointer->serial,
              VT_RESIZE_BOTTOM | VT_RESIZE_RIGHT, data);
}

static void _close(enum vt_binding_event_t event, void *data) {
  struct shell_t *shell = data;

  if (event == VT_BINDING_PRESSED && shell->target) {
    vt_window_close(shell->target);
    shell->dirty = true;
  }
}

static void _terminal(enum vt_binding_event_t event, void *data) {
  struct shell_t *shell = data;

  if (event != VT_BINDING_PRESSED)
    return;

  pid_t pid = fork();

  if (pid < 0) {
    perror("vortex: fork");
    return;
  }

  if (pid > 0)
    return;

  /* the server may itself be running inside another Wayland session */
  sigset_t mask;
  sigemptyset(&mask);
  sigprocmask(SIG_SETMASK, &mask, NULL);
  unsetenv("WAYLAND_SOCKET");

  if (setenv("WAYLAND_DISPLAY", vt_get_socket_name(shell->state), 1) == 0)
    execlp("sh", "sh", "-c", "exec ${TERMINAL:-weston-terminal}", (char *)NULL);

  perror("vortex: terminal");
  _exit(1);
}

static void _quit(enum vt_binding_event_t event, void *data) {
  struct shell_t *shell = data;

  if (event == VT_BINDING_PRESSED)
    shell->quit = true;
}

static bool _setup(struct shell_t *shell) {
  const struct vt_listener_t listener = {
      .window_added = _added,
      .window_closed = _closed,
      .pointer_focus_changed = _hover,
      .button = _button,
      .activate_requested = _activate,
      .mode_requested = _mode,
      .minimize_requested = _minimize,
      .interaction_requested = _interact,
      .done = _done,
  };

  struct vt_state_t *state = shell->state;
  shell->dirty = true; /* the first commit enables the pointer bindings */
  return vt_set_listener(state, &listener, shell) &&
         vt_bind_key(state, XKB_KEY_Escape, VT_MOD_ALT, _quit, shell) &&
         vt_bind_key(state, XKB_KEY_e, VT_MOD_ALT, _terminal, shell) &&
         vt_bind_key(state, XKB_KEY_q, VT_MOD_ALT, _close, shell) &&
         vt_bind_pointer(state, BTN_LEFT, VT_MOD_ALT, _drag, shell) &&
         vt_bind_pointer(state, BTN_RIGHT, VT_MOD_ALT, _resize, shell);
}

static void _signal(int sig) {
  if (sig == SIGCHLD) {
    int saved = errno;

    while (waitpid(-1, NULL, WNOHANG) > 0) {
    }

    errno = saved;
    return;
  }

  stopping = 1;
}

static bool _run(struct shell_t *shell) {
  struct sigaction action = {.sa_handler = _signal};

  if (sigaction(SIGINT, &action, NULL) < 0 ||
      sigaction(SIGTERM, &action, NULL) < 0 ||
      sigaction(SIGCHLD, &action, NULL) < 0)
    return false;

  /* let ppoll unblock signals atomically so we can't sleep through a quit */
  sigset_t mask, previous;
  sigemptyset(&mask);
  sigaddset(&mask, SIGINT);
  sigaddset(&mask, SIGTERM);

  if (sigprocmask(SIG_BLOCK, &mask, &previous) < 0)
    return false;

  while (!stopping && !shell->quit) {
    if (vt_poll(shell->state) < 0)
      return false;

    if (shell->quit)
      break;

    /* bundle everything from this dispatch and keep just one commit in flight
     */
    if (shell->dirty && !shell->pending) {
      if (!vt_commit(shell->state))
        return false;

      shell->dirty = false;
      shell->pending = true;
      continue;
    }

    struct pollfd fd = {.fd = vt_get_fd(shell->state),
                        .events = vt_get_poll_events(shell->state)};

    if (ppoll(&fd, 1, NULL, &previous) < 0 && errno != EINTR)
      return false;
  }

  return true;
}

static const char *_server_path(char *path, size_t size) {
  ssize_t len = readlink("/proc/self/exe", path, size - 1);

  if (len > 0 && (size_t)len < size - 1) {
    path[len] = '\0';
    char *name = strrchr(path, '/') + 1;

    if (size - (name - path) >= sizeof("vortex-server")) {
      strcpy(name, "vortex-server");

      if (access(path, X_OK) == 0)
        return path;
    }
  }

  return "vortex-server";
}

int main(int argc, char **argv) {
  char        path[PATH_MAX];
  const char *server = _server_path(path, sizeof(path));

  for (int i = 1; i < argc; i++) {
    /* help and version exit before the server can send its socket name */
    if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help") ||
        !strcmp(argv[i], "-v") || !strcmp(argv[i], "--version")) {
      execvp(server, argv);
      perror("vortex: server");
      return 1;
    }
  }

  struct vt_init_options_t options = {
      .server_path = server,
      .server_args = (const char *const *)(argv + 1),
  };
  struct shell_t shell = {.state = vt_state_init(&options)};

  if (!shell.state) {
    perror("vortex: server");
    return 1;
  }

  bool ok = _setup(&shell) && _run(&shell);

  if (!ok)
    perror("vortex: shell");

  vt_state_fini(shell.state);
  return ok ? 0 : 1;
}
