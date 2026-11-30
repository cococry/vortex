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

#include "wm.h"
#include "core/scene.h"
#include "core/surface.h"
#include "input/wl_seat.h"
#include "protocols/wl_subcompositor.h"
#include "protocols/xdg_shell.h"
#include <assert.h>
#include <stdlib.h>
#include <wayland-util.h>

static struct vt_xdg_toplevel_t *_toplevel_at_surface(struct vt_surface_t *surf) {
  while (surf && surf->role.impl) {
    switch (surf->role.impl->type) {
    case VT_SURFACE_ROLE_SUBSURFACE: {
      struct vt_subsurface_t *sub = surf->role.data;
      surf = sub ? sub->parent : NULL;
      break;
    }
    case VT_SURFACE_ROLE_XDG_POPUP: {
      struct vt_xdg_surface_t *xdg = surf->role.data;
      if (!xdg || !xdg->popup || !xdg->popup->parent_xdg_surf)
        return NULL;
      surf = xdg->popup->parent_xdg_surf->surf;
      break;
    }
    case VT_SURFACE_ROLE_XDG_TOPLEVEL: {
      struct vt_xdg_surface_t *xdg = surf->role.data;
      return xdg ? xdg->toplevel : NULL;
    }
    default:
      return NULL;
    }
  }
  return NULL;
}

static void _handle_pointer_button(struct wl_listener *listener, void *data) {
  struct vt_window_manager_t *wm = wl_container_of(listener, wm, pointer_button);
  const struct vt_seat_pointer_button_event_t *event = data;
  if (!event->pressed)
    return;

  struct vt_xdg_toplevel_t *top = _toplevel_at_surface(event->surface);
  if (!top || !top->window || !top->xdg_surf->surf->mapped)
    return;

  vt_window_manager_raise_window(wm, top->window);
  vt_seat_set_keyboard_focus(wm->comp->seat, top->xdg_surf->surf);
}

/* initializes the window manager */
void vt_window_manager_init(struct vt_window_manager_t *wm,
                            struct vt_compositor_t     *comp) {
  assert(wm && comp);

  wm->comp = comp;
  wl_list_init(&wm->windows);
  wm->pointer_button.notify = _handle_pointer_button;
  wl_signal_add(&comp->seat->pointer_button, &wm->pointer_button);
}

void vt_window_manager_finish(struct vt_window_manager_t *wm) {
  wl_list_remove(&wm->pointer_button.link);
}

/* create a window with a given scene node as its scene subtree*/
struct vt_window_t *
vt_window_manager_create_window(struct vt_window_manager_t *wm,
                                struct vt_scene_node_t     *node) {
  assert(wm);

  struct vt_window_t* win = calloc(1, sizeof(*win));
  if (!win)
    return NULL;

  win->wm = wm;
  win->node = node;
  wl_list_insert(&wm->windows, &win->link);

  return win;
}


/* destroys a window and unlinks it from the window manager's list of windows */
void vt_window_manager_destroy_window(struct vt_window_t *win) {
  assert(win);

  wl_list_remove(&win->link);
  free(win);
}

static void _raise_transient_branch(struct vt_xdg_toplevel_t *top,
                                    struct vt_xdg_toplevel_t *skip_child) {
  if (!top->window)
    return;

  vt_scene_node_raise_to_top(top->window->node);

  struct vt_xdg_toplevel_t *child;
  wl_list_for_each_reverse(child, &top->childs, link) {
    if (child != skip_child)
      _raise_transient_branch(child, NULL);
  }
}

/* Raise ancestors and the other branches before the requested window. */
static void _raise_transient_family(struct vt_xdg_toplevel_t *top,
                                    struct vt_xdg_toplevel_t *skip_child) {
  if (top->parent)
    _raise_transient_family(top->parent, top);
  _raise_transient_branch(top, skip_child);
}

void vt_window_manager_raise_window(struct vt_window_manager_t *wm,
                                    struct vt_window_t        *win) {
  assert(wm && win);
  if (win->wm != wm || !win->node)
    return;

  struct vt_xdg_toplevel_t *top = NULL;
  if (win->node->type == VT_SCENE_NODE_SURFACE && win->node->surf &&
      win->node->surf->mapped)
    top = _toplevel_at_surface(win->node->surf);

  if (top && top->window == win)
    _raise_transient_family(top, NULL);
  else
    vt_scene_node_raise_to_top(win->node);
}
