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

#include <vortex-client/render.h>
#include <wayland-client.h>

#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <errno.h>
#include <limits.h>
#include <math.h>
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
  struct desktop     *desktop;
  bool                dirty, pending, quit;
};

struct output {
  struct wl_list          link;
  struct vt_output_t     *handle;
  uint32_t                width, height;
  struct rn_damage_rect_t rects[64];
  size_t                  count;
  uint32_t                serial;
  bool                    active, redraw;
};

struct window {
  struct wl_list      link, views;
  struct vt_window_t *handle;
};

struct view {
  struct wl_list           link;
  struct vt_surface_t     *surface;
  struct vt_render_image_t texture;
  struct rn_rect_t         rect;
  uint32_t                 order;
  bool                     visible, requested, retained;
};

struct desktop {
  struct vt_render_shell_t *renderer;
  struct wl_list            outputs, windows;
  bool                      failed;
};

static bool _prepare_frame(struct vt_render_t *renderer, bool repair_known,
                           void *data);
static bool _draw(struct rn_state_t *rn, void *data);
static void _stop_renderer(struct desktop *desktop, bool retry);

static bool _prepare_frame(struct vt_render_t *renderer, bool repair_known,
                           void *data) {
  struct desktop    *desktop = data;
  struct rn_state_t *rn = vt_render_get_state(renderer);
  struct window     *window;

  wl_list_for_each(window, &desktop->windows, link) {
    struct view *view;

    wl_list_for_each(view, &window->views, link) {
      if (!view->visible ||
          (repair_known && !rn_damage_intersects(rn, view->rect)))
        continue;

      if (vt_render_import(renderer, vt_surface_get_buffer(view->surface),
                           &view->texture) != RN_OK)
        return false;
    }
  }

  return true;
}

static bool desktop_init(struct shell_t *shell) {
  struct desktop *desktop = calloc(1, sizeof(*desktop));

  if (!desktop)
    return false;
  shell->desktop = desktop;
  wl_list_init(&desktop->outputs);
  wl_list_init(&desktop->windows);
  desktop->renderer = vt_render_shell_init(shell->state);
  return true;
}

static void desktop_add(struct shell_t *shell, struct vt_window_t *handle) {
  struct window *window = calloc(1, sizeof(*window));

  if (!window) {
    shell->desktop->failed = true;
    return;
  }
  window->handle = handle;
  wl_list_init(&window->views);
  wl_list_insert(shell->desktop->windows.prev, &window->link);
  vt_window_set_data(handle, window);
}

static void desktop_raise(struct shell_t *shell, struct vt_window_t *handle) {
  struct window *window = vt_window_get_data(handle);

  if (window) {
    wl_list_remove(&window->link);
    wl_list_insert(shell->desktop->windows.prev, &window->link);
  }
}

static void remove_view(struct view *view) {
  vt_render_release(&view->texture);
  wl_list_remove(&view->link);
  free(view);
}

static void desktop_remove(struct vt_window_t *handle) {
  struct window *window = vt_window_get_data(handle);

  if (!window)
    return;
  struct view *view, *next;

  wl_list_for_each_safe(view, next, &window->views, link) remove_view(view);
  wl_list_remove(&window->link);
  vt_window_set_data(handle, NULL);
  free(window);
}

static void desktop_surface_changed(struct vt_window_t  *handle,
                                    struct vt_surface_t *surface, bool closed,
                                    void *data) {
  struct shell_t *shell = data;
  struct window  *window = vt_window_get_data(handle);

  if (!window)
    return;

  struct view *view = NULL, *item;

  wl_list_for_each(item, &window->views, link) {
    if (item->surface == surface) {
      view = item;
      break;
    }
  }

  if (closed) {
    if (view)
      remove_view(view);
    return;
  }

  uint32_t order = vt_surface_get_order(surface);

  if (!view) {
    view = calloc(1, sizeof(*view));

    if (!view) {
      shell->desktop->failed = true;
      return;
    }
    view->surface = surface;
  } else {
    struct vt_buffer_t *buffer = vt_surface_get_buffer(surface);

    if (buffer && buffer != view->texture.buffer) {
      view->retained = view->requested;
      view->requested = false;
    }

    if (!view->visible && view->texture.buffer != buffer)
      vt_render_release(&view->texture);

    if (view->order == order)
      return;
    wl_list_remove(&view->link);
  }

  view->order = order;
  struct wl_list *position = &window->views;

  wl_list_for_each(item, &window->views, link) {
    if (item->order > order)
      break;
    position = &item->link;
  }
  wl_list_insert(position, &view->link);
}

static struct output *find_output(struct desktop     *desktop,
                                  struct vt_output_t *handle) {
  struct output *output;

  wl_list_for_each(output, &desktop->outputs, link) {
    if (output->handle == handle)
      return output;
  }
  return NULL;
}

static void desktop_output_configured(struct vt_output_t *handle, void *data) {
  struct desktop *desktop = ((struct shell_t *)data)->desktop;
  struct output  *output = find_output(desktop, handle);

  if (!output) {
    output = calloc(1, sizeof(*output));

    if (!output) {
      desktop->failed = true;
      return;
    }

    output->handle = handle;
    wl_list_insert(&desktop->outputs, &output->link);
  }

  vt_output_get_size(handle, &output->width, &output->height);
  output->serial = 0;
  output->redraw = true;
}

static void desktop_output_removed(struct vt_output_t *handle, void *data) {
  struct desktop *desktop = ((struct shell_t *)data)->desktop;
  struct output  *output = find_output(desktop, handle);

  if (output) {
    wl_list_remove(&output->link);
    free(output);
  }
}

static void desktop_damage(struct vt_output_t *handle, uint32_t serial,
                           const struct vt_geometry_t *rects, size_t count,
                           void *data) {
  struct desktop *desktop = ((struct shell_t *)data)->desktop;
  struct output  *output = find_output(desktop, handle);

  if (!output || !output->active)
    return;

  output->serial = serial;
  output->count = count <= 64 ? count : 0;

  for (size_t i = 0; i < output->count; i++)
    output->rects[i] = (struct rn_damage_rect_t){
        rects[i].x, rects[i].y, rects[i].width, rects[i].height};
}

static bool fullscreen(struct desktop *desktop, struct vt_geometry_t screen) {
  struct window *window;

  wl_list_for_each(window, &desktop->windows, link) {
    if (vt_window_is_minimized(window->handle) ||
        vt_window_get_mode(window->handle) != VT_WINDOW_FULLSCREEN)
      continue;
    struct vt_geometry_t box = vt_window_get_geometry(window->handle);

    if (box.x < (int64_t)screen.x + screen.width &&
        (int64_t)box.x + box.width > screen.x &&
        box.y < (int64_t)screen.y + screen.height &&
        (int64_t)box.y + box.height > screen.y)
      return true;
  }
  return false;
}

static struct rn_rect_t destination(struct output       *target,
                                    struct vt_geometry_t screen,
                                    struct vt_geometry_t window,
                                    struct vt_geometry_t surface) {
  double sx = (double)target->width / screen.width;
  double sy = (double)target->height / screen.height;
  double x = (double)window.x + surface.x - screen.x;
  double y = (double)window.y + surface.y - screen.y;
  double left = round(x * sx), top = round(y * sy);
  return (struct rn_rect_t){left, top, round((x + surface.width) * sx) - left,
                            round((y + surface.height) * sy) - top};
}

static struct rn_image_t mapped_image(struct view                *view,
                                      struct vt_surface_mapping_t map) {
  struct rn_image_t image = view->texture.image;
  float x1 = map.x, y1 = map.y, x2 = map.x + map.width, y2 = map.y + map.height;
  float w = image.width, h = image.height;
  image.swap_uv_axes = map.transform & 1;

  if (map.transform & WL_OUTPUT_TRANSFORM_FLIPPED) {
    float width = image.swap_uv_axes ? h : w;
    x1 = width - x1;
    x2 = width - x2;
  }

  for (int i = 0; i < 2; i++) {
    float x = i ? x2 : x1, y = i ? y2 : y1;

    switch (map.transform & 3) {
    case WL_OUTPUT_TRANSFORM_90:
      image.uv[2 * i] = y / w;
      image.uv[2 * i + 1] = 1 - x / h;
      break;
    case WL_OUTPUT_TRANSFORM_180:
      image.uv[2 * i] = 1 - x / w;
      image.uv[2 * i + 1] = 1 - y / h;
      break;
    case WL_OUTPUT_TRANSFORM_270:
      image.uv[2 * i] = 1 - y / w;
      image.uv[2 * i + 1] = x / h;
      break;
    default:
      image.uv[2 * i] = x / w;
      image.uv[2 * i + 1] = y / h;
      break;
    }
  }
  return image;
}

static bool layout(struct desktop *desktop, struct output *target,
                   struct vt_geometry_t screen, bool *queued) {
  bool           ready = true;
  struct window *window;

  wl_list_for_each(window, &desktop->windows, link) {
    struct vt_geometry_t box = vt_window_get_geometry(window->handle);
    bool                 minimized = vt_window_is_minimized(window->handle);
    struct view         *view;

    wl_list_for_each(view, &window->views, link) {
      struct rn_rect_t rect = destination(
          target, screen, box, vt_surface_get_geometry(view->surface));
      view->rect = rect;
      view->visible = !minimized && rect.width > 0 && rect.height > 0 &&
                      rect.x < target->width && rect.y < target->height &&
                      rect.x + rect.width > 0 && rect.y + rect.height > 0;

      if (!view->visible || vt_surface_get_buffer(view->surface))
        continue;
      ready = false;

      if (!view->requested) {
        view->requested = vt_surface_request_buffer(view->surface);
        *queued |= view->requested;
      }
    }
  }
  return ready;
}

static struct view *covering_view(struct desktop *desktop, struct rn_state_t *rn) {
  struct rn_damage_rect_t rect;

  if (!rn_get_frame_damage_rect(rn, 0, &rect))
    return NULL;

  double left = rect.x, top = rect.y;
  double right = left + rect.width, bottom = top + rect.height;

  for (size_t i = 1; rn_get_frame_damage_rect(rn, i, &rect); ++i) {
    left = fmin(left, rect.x);
    top = fmin(top, rect.y);
    right = fmax(right, (double)rect.x + rect.width);
    bottom = fmax(bottom, (double)rect.y + rect.height);
  }

  struct window *window;

  wl_list_for_each_reverse(window, &desktop->windows, link) {
    struct view *view;

    wl_list_for_each_reverse(view, &window->views, link) {
      if (view->visible && view->rect.x <= left && view->rect.y <= top &&
          view->rect.x + view->rect.width >= right &&
          view->rect.y + view->rect.height >= bottom &&
          vt_surface_is_opaque(view->surface) &&
          vt_surface_get_mapping(view->surface).alpha == UINT32_MAX)
        return view;
    }
  }
  return NULL;
}

static bool _draw(struct rn_state_t *rn, void *data) {
  struct desktop *desktop = data;
  const float  gray = 0x18 / 255.0f;
  struct view *first = covering_view(desktop, rn);
  bool         ok = first || rn_clear_color(
                         rn, (struct rn_color_t){gray, gray, gray, 1}) == RN_OK;
  struct window *window;

  wl_list_for_each(window, &desktop->windows, link) {
    struct view *view;

    wl_list_for_each(view, &window->views, link) {
      if (first && first != view)
        continue;
      first = NULL;

      if (!view->visible || !rn_damage_intersects(rn, view->rect))
        continue;
      struct vt_surface_mapping_t map = vt_surface_get_mapping(view->surface);
      struct rn_image_t           image = mapped_image(view, map);
      image.opaque |= vt_surface_is_opaque(view->surface);
      struct rn_color_t tint = {1, 1, 1, map.alpha / (float)UINT32_MAX};

      if (rn_draw_texture(rn, &image, view->rect, tint) != RN_OK)
        ok = false;
    }
  }

  return ok;
}

static void hand_back(struct output *output) {
  if (output->active)
    vt_output_present_damage(output->handle, NULL, 0, NULL, 0);
  output->active = false;
  output->serial = 0;
}

static void release_textures(struct desktop *desktop, bool all) {
  struct window *window;

  wl_list_for_each(window, &desktop->windows, link) {
    struct view *view;

    wl_list_for_each(view, &window->views, link) {
      struct vt_buffer_t            *buffer = view->texture.buffer;
      const struct vt_buffer_info_t *info = vt_buffer_get_info(buffer);

      if (!all && (!info || !info->dmabuf || view->retained))
        continue;

      if (!all && buffer == vt_surface_get_buffer(view->surface))
        vt_surface_drop_buffer(view->surface);

      if (!vt_render_release(&view->texture))
        desktop->failed = true;
    }
  }
}

static void _stop_renderer(struct desktop *desktop, bool retry) {
  release_textures(desktop, true);
  struct output *output;

  wl_list_for_each(output, &desktop->outputs, link)
    hand_back(output);

  if (retry && vt_render_shell_fallback(desktop->renderer)) {
    desktop->failed = false;
    return;
  }

  vt_render_shell_fini(desktop->renderer);
  desktop->renderer = NULL;
}

static bool desktop_update(struct shell_t *shell) {
  struct desktop *desktop = shell->desktop;

  if (!desktop->renderer)
    return false;

  if (desktop->failed) {
    _stop_renderer(desktop, false);
    return true;
  }

  bool           submitted = false, active = false, queued = false;
  struct output *output;

  wl_list_for_each(output, &desktop->outputs, link) {
    struct vt_geometry_t screen = vt_output_get_geometry(output->handle);

    if (!output->width || !output->height || screen.width <= 0 ||
        screen.height <= 0 || fullscreen(desktop, screen)) {
      if (output->active) {
        hand_back(output);
        submitted = true;
      }
      continue;
    }

    active = true;

    if (output->active && !output->redraw && !output->serial)
      continue;

    if (!layout(desktop, output, screen, &queued))
      continue;

    const struct rn_damage_t damage = {output->rects, output->count};
    bool partial = output->active && !output->redraw && output->count;
    const struct vt_render_frame_t frame = {
        .serial = output->serial,
        .damage = partial ? &damage : NULL,
        .prepare = _prepare_frame,
        .draw = _draw,
        .data = desktop,
    };

    if (!vt_render_frame(desktop->renderer, output->handle, &frame)) {
      if (errno == EAGAIN)
        continue;

      _stop_renderer(desktop, true);

      if (!desktop->renderer)
        fprintf(stderr, "vortex: using built-in composition\n");

      return true;
    }

    output->serial = 0;
    output->redraw = false;
    output->active = true;
    submitted = true;
  }

  if (submitted)
    release_textures(desktop, !active);
  return submitted || queued;
}

static void desktop_fini(struct shell_t *shell) {
  struct desktop *desktop = shell->desktop;

  if (!desktop)
    return;
  struct window *window, *next;

  wl_list_for_each_safe(window, next, &desktop->windows, link)
      desktop_remove(window->handle);
  struct output *output, *tmp;

  wl_list_for_each_safe(output, tmp, &desktop->outputs, link)
      desktop_output_removed(output->handle, shell);
  vt_render_shell_fini(desktop->renderer);
  free(desktop);
}

static volatile sig_atomic_t stopping;

static void _focus(struct shell_t *shell, struct vt_window_t *window,
                   bool raise) {
  if (raise) {
    vt_window_raise(window);
    desktop_raise(shell, window);
  }

  vt_focus(shell->state, window);
  shell->target = window;
  shell->dirty = true;
}

static void _restore_focus(struct shell_t *shell, struct vt_window_t *skip) {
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
  desktop_add(data, window);

  if (!vt_window_is_minimized(window))
    _focus(data, window, false);
}

static void _closed(struct vt_window_t *window, void *data) {
  struct shell_t *shell = data;
  desktop_remove(window);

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

  _focus(data, window, true);
  vt_window_begin_interaction(window, serial, edges);
}

static void _done(uint32_t serial, void *data) {
  struct shell_t *shell = data;

  if (!serial)
    return;

  shell->pending = false;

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
      .surface_changed = desktop_surface_changed,
      .output_configured = desktop_output_configured,
      .output_removed = desktop_output_removed,
      .output_damage = desktop_damage,
  };

  struct vt_state_t *state = shell->state;
  shell->dirty = true;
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

  sigset_t mask, previous;
  sigemptyset(&mask);
  sigaddset(&mask, SIGINT);
  sigaddset(&mask, SIGTERM);

  if (sigprocmask(SIG_BLOCK, &mask, &previous) < 0)
    return false;

  bool dispatched = false;

  while (!stopping && !shell->quit) {
    if (!dispatched && vt_poll(shell->state) < 0)
      return false;

    if (shell->quit)
      break;

    bool presented = desktop_update(shell);

    if (shell->dirty && !shell->pending) {
      if (!vt_commit(shell->state))
        return false;

      shell->dirty = false;
      dispatched = false;
      shell->pending = true;
      continue;
    }

    if (presented || dispatched) {
      dispatched = false;
      continue;
    }

    struct pollfd fd = {.fd = vt_get_fd(shell->state),
                        .events = vt_get_poll_events(shell->state)};

    int ready = ppoll(&fd, 1, NULL, &previous);

    if (ready < 0 && errno != EINTR)
      return false;

    if (ready > 0 && (fd.revents & POLLIN) &&
        vt_render_shell_direct(shell->desktop->renderer)) {
      if (vt_dispatch(shell->state) < 0)
        return false;

      dispatched = true;
    }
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

  bool ok = desktop_init(&shell) && _setup(&shell) && _run(&shell);

  if (!ok)
    perror("vortex: shell");

  desktop_fini(&shell);
  vt_state_fini(shell.state);
  return ok ? 0 : 1;
}
