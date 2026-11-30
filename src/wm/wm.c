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

static struct vt_surface_t *_popup_parent(struct vt_surface_t *surf) {
  if (!vt_surface_has_role(surf, VT_SURFACE_ROLE_XDG_POPUP))
    return NULL;

  struct vt_xdg_surface_t *xdg = surf->role.data;
  if (!xdg || !xdg->popup || !xdg->popup->parent_xdg_surf)
    return NULL;

  return xdg->popup->parent_xdg_surf->surf;
}

static struct vt_xdg_toplevel_t *
_toplevel_at_surface(struct vt_surface_t *surf) {
  while (surf && surf->role.impl) {
    switch (surf->role.impl->type) {
    case VT_SURFACE_ROLE_SUBSURFACE: {
      struct vt_subsurface_t *sub = surf->role.data;
      surf = sub ? sub->parent : NULL;
      break;
    }
    case VT_SURFACE_ROLE_XDG_POPUP:
      surf = _popup_parent(surf);
      break;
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

static struct vt_surface_t *_window_surface(struct vt_window_t *win) {
  if (!win || !win->node || win->node->type != VT_SCENE_NODE_SURFACE)
    return NULL;
  return win->node->surf;
}

static struct vt_surface_t *
_mapped_window_surface(struct vt_window_manager_t *wm,
                       struct vt_window_t         *win) {
  if (!win || win->wm != wm)
    return NULL;
  struct vt_surface_t *surf = _window_surface(win);
  return surf && surf->res && vt_surface_effectively_mapped(surf) ? surf : NULL;
}

static void _set_keyboard_focus(struct vt_window_manager_t *wm,
                                struct vt_window_t         *win,
                                struct vt_surface_t        *surf) {
  if (win != wm->focused_window) {
    struct vt_xdg_toplevel_t *old =
        _toplevel_at_surface(_window_surface(wm->focused_window));
    struct vt_xdg_toplevel_t *next = _toplevel_at_surface(_window_surface(win));

    if (old)
      vt_proto_xdg_toplevel_set_state_activated(old, false);
    if (next)
      vt_proto_xdg_toplevel_set_state_activated(next, true);
  }

  if (win) {
    wl_list_remove(&win->focus_link);
    wl_list_insert(&wm->focus_history, &win->focus_link);
  }
  wm->focused_window = win;
  wm->keyboard_focus = surf;
  vt_seat_set_keyboard_focus(wm->comp->seat, surf);
}

bool vt_window_manager_focus_window(struct vt_window_manager_t *wm,
                                    struct vt_window_t         *win) {
  if (!wm->comp)
    return false;

  struct vt_surface_t *surf = _mapped_window_surface(wm, win);
  if (win && !surf)
    return false;

  _set_keyboard_focus(wm, win, surf);
  return true;
}

static void _focus_recent_window(struct vt_window_manager_t *wm) {
  struct vt_window_t *win;
  wl_list_for_each(win, &wm->focus_history, focus_link) {
    if (vt_window_manager_focus_window(wm, win))
      return;
  }
  vt_window_manager_focus_window(wm, NULL);
}

void vt_window_manager_surface_mapped(struct vt_window_manager_t *wm,
                                      struct vt_surface_t        *surf) {
  if (!vt_surface_has_role(surf, VT_SURFACE_ROLE_XDG_TOPLEVEL))
    return;

  struct vt_xdg_toplevel_t *top = _toplevel_at_surface(surf);
  if (top && top->window)
    vt_window_manager_focus_window(wm, top->window);
}

static struct vt_surface_t *_focus_parent(struct vt_surface_t *surf) {
  if (vt_surface_has_role(surf, VT_SURFACE_ROLE_XDG_POPUP))
    return _popup_parent(surf);

  struct vt_xdg_toplevel_t *top = _toplevel_at_surface(surf);
  if (!top || !top->parent || !top->parent->xdg_surf)
    return NULL;

  return top->parent->xdg_surf->surf;
}

void vt_window_manager_surface_unavailable(struct vt_window_manager_t *wm,
                                           struct vt_surface_t        *surf) {
  if (!wm->comp)
    return;

  if (vt_surface_has_role(surf, VT_SURFACE_ROLE_XDG_TOPLEVEL)) {
    struct vt_xdg_toplevel_t *top = _toplevel_at_surface(surf);
    if (top && top->window) {
      wl_list_remove(&top->window->focus_link);
      wl_list_init(&top->window->focus_link);
    }
  }

  struct vt_surface_t *focus = wm->keyboard_focus;
  while (focus && focus != surf)
    focus = _popup_parent(focus);
  if (!focus)
    return;

  for (struct vt_surface_t *parent = _focus_parent(surf); parent;
       parent = _focus_parent(parent)) {
    struct vt_xdg_toplevel_t *top = _toplevel_at_surface(parent);
    if (parent->res && vt_surface_effectively_mapped(parent) && top &&
        _mapped_window_surface(wm, top->window)) {
      _set_keyboard_focus(wm, top->window, parent);
      return;
    }
  }

  _focus_recent_window(wm);
}

void vt_window_manager_focus_grabbed_popup(struct vt_window_manager_t *wm,
                                           struct vt_surface_t        *surf) {
  struct vt_xdg_toplevel_t *top = _toplevel_at_surface(_popup_parent(surf));
  if (top && surf->res && _mapped_window_surface(wm, top->window))
    _set_keyboard_focus(wm, top->window, surf);
}

void vt_window_manager_repick_pointer(struct vt_window_manager_t *wm) {
  if (!wm->comp)
    return;

  struct vt_seat_t    *seat = wm->comp->seat;
  struct vt_surface_t *surf = NULL;
  if (seat->pointer_inside)
    surf =
        vt_scene_surface_at(wm->comp->scene, seat->pointer_x, seat->pointer_y);

  const struct vt_box_t *bounds =
      surf ? vt_scene_node_get_global_bounds(surf->scene_node) : NULL;
  if (bounds) {
    vt_seat_set_pointer_focus(seat, surf, seat->pointer_x - bounds->x,
                              seat->pointer_y - bounds->y);
  } else {
    vt_seat_set_pointer_focus(seat, NULL, 0, 0);
  }
}

static void _handle_pointer_position(struct wl_listener *listener, void *data) {
  struct vt_window_manager_t *wm =
      wl_container_of(listener, wm, pointer_position);
  const struct vt_seat_pointer_position_event_t *event = data;
  struct vt_seat_t                              *seat = wm->comp->seat;
  struct vt_surface_t *previous = seat->ptr_focus.surf;
  vt_window_manager_repick_pointer(wm);

  struct vt_surface_t *current = seat->ptr_focus.surf;
  if (!event->moved || !current || current == previous ||
      vt_surface_has_role(wm->keyboard_focus, VT_SURFACE_ROLE_XDG_POPUP))
    return;

  /* focus the new window if the toplevel under the cursor changed */
  struct vt_xdg_toplevel_t *top = _toplevel_at_surface(current);
  if (top && top->window && top != _toplevel_at_surface(previous) &&
      top->window != wm->focused_window)
    vt_window_manager_focus_window(wm, top->window);
}

static void _handle_pointer_button(struct wl_listener *listener, void *data) {
  struct vt_window_manager_t *wm =
      wl_container_of(listener, wm, pointer_button);
  const struct vt_seat_pointer_button_event_t *event = data;
  if (!event->pressed)
    return;

  struct vt_xdg_toplevel_t *top = _toplevel_at_surface(event->surface);
  if (top && top->window && vt_window_manager_focus_window(wm, top->window))
    vt_window_manager_raise_window(wm, top->window);
}

/* initializes the window manager */
void vt_window_manager_init(struct vt_window_manager_t *wm,
                            struct vt_compositor_t     *comp) {
  assert(wm && comp);

  wm->comp = comp;
  wm->focused_window = NULL;
  wm->keyboard_focus = NULL;
  wl_list_init(&wm->windows);
  wl_list_init(&wm->focus_history);
  wm->pointer_button.notify = _handle_pointer_button;
  wl_signal_add(&comp->seat->pointer_button, &wm->pointer_button);
  wm->pointer_position.notify = _handle_pointer_position;
  wl_signal_add(&comp->seat->pointer_position, &wm->pointer_position);
}

void vt_window_manager_finish(struct vt_window_manager_t *wm) {
  wl_list_remove(&wm->pointer_button.link);
  wl_list_remove(&wm->pointer_position.link);
  wm->comp = NULL;
}

/* create a window with a given scene node as its scene subtree*/
struct vt_window_t *
vt_window_manager_create_window(struct vt_window_manager_t *wm,
                                struct vt_scene_node_t     *node) {
  assert(wm);

  struct vt_window_t *win = calloc(1, sizeof(*win));
  if (!win)
    return NULL;

  win->wm = wm;
  win->node = node;
  wl_list_insert(&wm->windows, &win->link);
  wl_list_init(&win->focus_link);

  return win;
}

/* destroys a window and unlinks it from the window manager's list of windows */
void vt_window_manager_destroy_window(struct vt_window_t *win) {
  assert(win);

  wl_list_remove(&win->link);
  wl_list_remove(&win->focus_link);
  if (win->wm->focused_window == win)
    _focus_recent_window(win->wm);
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
                                    struct vt_window_t         *win) {
  assert(wm && win);
  if (win->wm != wm || !win->node)
    return;

  struct vt_surface_t      *surf = _window_surface(win);
  struct vt_xdg_toplevel_t *top =
      surf && surf->mapped ? _toplevel_at_surface(surf) : NULL;

  if (top && top->window == win)
    _raise_transient_family(top, NULL);
  else
    vt_scene_node_raise_to_top(win->node);
}
