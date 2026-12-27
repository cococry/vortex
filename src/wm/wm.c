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
#include "core/output.h"
#include "core/scene.h"
#include "core/surface.h"
#include "input/wl_seat.h"
#include "protocols/vt_shell.h"
#include "protocols/vt_window_list.h"
#include "protocols/wl_data_device.h"
#include "protocols/wl_subcompositor.h"
#include "protocols/xdg_shell.h"
#include "xdg-shell-protocol.h"
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <wayland-util.h>

static struct vt_surface_t *_wm_popup_parent(struct vt_surface_t *surf);

static struct vt_xdg_toplevel_t *
_wm_toplevel_at_surface(struct vt_surface_t *surf);

static struct vt_surface_t *_wm_window_surface(struct vt_window_t *win);

static struct vt_surface_t *
_wm_mapped_window_surface(struct vt_window_manager_t *wm,
                          struct vt_window_t         *win);

static void _wm_set_keyboard_focus(struct vt_window_manager_t *wm,
                                   struct vt_window_t         *win,
                                   struct vt_surface_t        *surf);

static int32_t _wm_resize_dimension(int64_t size, int32_t min, int32_t max);

static void _wm_send_resize(struct vt_window_manager_t *wm, bool resizing);

static void _wm_schedule_resize(struct vt_window_manager_t *wm);

static int _wm_resize_timer(void *data);

static void _wm_update_interaction(struct vt_window_manager_t *wm);

static bool _wm_start_interaction(struct vt_window_manager_t *wm,
                                  struct vt_xdg_toplevel_t   *top,
                                  uint32_t button, uint32_t edges);

static void _wm_clear_interaction(struct vt_window_manager_t *wm);

static void _wm_finish_interaction(struct vt_window_manager_t *wm);

static void _wm_handle_pointer_position(struct wl_listener *listener,
                                        void               *data);

static void _wm_handle_pointer_button(struct wl_listener *listener, void *data);

static void _wm_raise_transient_branch(struct vt_xdg_toplevel_t *top,
                                       struct vt_xdg_toplevel_t *skip_child);

static void _wm_raise_transient_family(struct vt_xdg_toplevel_t *top,
                                       struct vt_xdg_toplevel_t *skip_child);

static struct vt_surface_t *_wm_popup_parent(struct vt_surface_t *surf) {
  if (!vt_surface_has_role(surf, VT_SURFACE_ROLE_XDG_POPUP))
    return NULL;

  struct vt_xdg_surface_t *xdg = surf->role.data;

  if (!xdg || !xdg->popup || !xdg->popup->parent_xdg_surf)
    return NULL;

  return xdg->popup->parent_xdg_surf->surf;
}

static struct vt_xdg_toplevel_t *
_wm_toplevel_at_surface(struct vt_surface_t *surf) {
  while (surf && surf->role.impl) {
    switch (surf->role.impl->type) {
    case VT_SURFACE_ROLE_SUBSURFACE: {
      struct vt_subsurface_t *sub = surf->role.data;
      surf = sub ? sub->parent : NULL;
      break;
    }
    case VT_SURFACE_ROLE_XDG_POPUP:
      surf = _wm_popup_parent(surf);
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

static struct vt_surface_t *_wm_window_surface(struct vt_window_t *win) {
  if (!win || !win->node || win->node->type != VT_SCENE_NODE_SURFACE)
    return NULL;
  return win->node->surf;
}

static struct vt_surface_t *
_wm_mapped_window_surface(struct vt_window_manager_t *wm,
                          struct vt_window_t         *win) {
  if (!win || win->wm != wm)
    return NULL;
  struct vt_surface_t *surf = _wm_window_surface(win);
  return surf && surf->res && vt_surface_effectively_mapped(surf) ? surf : NULL;
}

static void _wm_set_keyboard_focus(struct vt_window_manager_t *wm,
                                   struct vt_window_t         *win,
                                   struct vt_surface_t        *surf) {
  bool changed = win != wm->focused_window;

  if (changed) {
    struct vt_xdg_toplevel_t *old =
        _wm_toplevel_at_surface(_wm_window_surface(wm->focused_window));
    struct vt_xdg_toplevel_t *next =
        _wm_toplevel_at_surface(_wm_window_surface(win));

    if (old)
      vt_proto_xdg_toplevel_set_state_activated(old, false);

    if (next)
      vt_proto_xdg_toplevel_set_state_activated(next, true);
  }

  wm->focused_window = win;
  wm->keyboard_focus = surf;
  vt_seat_set_keyboard_focus(wm->comp->seat, surf);

  if (changed) {
    vt_proto_vt_shell_focus(wm);
    vt_proto_vt_window_list_focus(wm);
  }
}

static int32_t _wm_resize_dimension(int64_t size, int32_t min, int32_t max) {
  min = VT_MAX(1, min);
  max = max ? VT_MAX(min, max) : INT32_MAX;
  return VT_MIN(VT_MAX(size, min), max);
}

static void _wm_send_resize(struct vt_window_manager_t *wm, bool resizing) {
  struct vt_window_interaction_t *grab = &wm->interaction;
  struct vt_xdg_toplevel_t       *top =
      _wm_toplevel_at_surface(_wm_mapped_window_surface(wm, grab->window));

  if (!top)
    return;

  struct vt_window_resize_t resize = grab->resize;
  resize.revision++;
  resize.resizing = resizing;

  if (!vt_proto_xdg_toplevel_configure_resize(top, &resize))
    return;

  grab->resize.revision = resize.revision;
  grab->sent_width = resize.width;
  grab->sent_height = resize.height;
  grab->last_resize_msec = vt_util_get_time_msec();
}

static void _wm_schedule_resize(struct vt_window_manager_t *wm) {
  struct vt_window_interaction_t *grab = &wm->interaction;

  if (grab->resize_scheduled || (grab->resize.width == grab->sent_width &&
                                 grab->resize.height == grab->sent_height))
    return;

  /* let the client catch up if it already has two sizes to work through */
  uint32_t pending = grab->resize.revision - grab->applied_resize_revision;

  if (pending >= (wm->resize_timer ? 2u : 1u))
    return;

  if (wm->resize_timer && grab->sent_width) {
    uint32_t now = vt_util_get_time_msec();
    uint32_t elapsed = now - grab->last_resize_msec;

    if (elapsed < grab->resize_interval_msec) {
      grab->resize_scheduled =
          wl_event_source_timer_update(
              wm->resize_timer, grab->resize_interval_msec - elapsed) == 0;

      if (grab->resize_scheduled || pending)
        return;
    }
  }

  _wm_send_resize(wm, true);
}

static int _wm_resize_timer(void *data) {
  struct vt_window_manager_t *wm = data;
  wm->interaction.resize_scheduled = false;

  if (wm->interaction.window && wm->interaction.resize.edges)
    _wm_schedule_resize(wm);

  return 0;
}

static void _wm_update_interaction(struct vt_window_manager_t *wm) {
  struct vt_window_interaction_t *grab = &wm->interaction;
  struct vt_seat_t               *seat = wm->comp->seat;
  int64_t dx = llround(seat->pointer_x - grab->pointer_x);
  int64_t dy = llround(seat->pointer_y - grab->pointer_y);

  struct vt_xdg_toplevel_t *top =
      _wm_toplevel_at_surface(_wm_window_surface(grab->window));
  struct vt_window_resize_t *resize = &grab->resize;

  if (!resize->edges) {
    const struct vt_xdg_window_geom_t *geom = &top->xdg_surf->geom;
    vt_window_manager_position_window(grab->window,
                                      grab->start.x + dx - geom->x,
                                      grab->start.y + dy - geom->y);
    return;
  }

  int64_t width = grab->start.width;
  int64_t height = grab->start.height;

  if (resize->edges & (VT_WINDOW_RESIZE_LEFT | VT_WINDOW_RESIZE_RIGHT)) {
    width += resize->edges & VT_WINDOW_RESIZE_LEFT ? -dx : dx;
    width = _wm_resize_dimension(width, top->min_width, top->max_width);
  }

  if (resize->edges & (VT_WINDOW_RESIZE_TOP | VT_WINDOW_RESIZE_BOTTOM)) {
    height += resize->edges & VT_WINDOW_RESIZE_TOP ? -dy : dy;
    height = _wm_resize_dimension(height, top->min_height, top->max_height);
  }

  if (!grab->sent_width && width == grab->start.width &&
      height == grab->start.height)
    return;

  resize->width = width;
  resize->height = height;
  _wm_schedule_resize(wm);
}

static bool _wm_start_interaction(struct vt_window_manager_t *wm,
                                  struct vt_xdg_toplevel_t   *top,
                                  uint32_t button, uint32_t edges) {
  if (top->fullscreen || top->maximized || top->applied_fullscreen ||
      top->applied_maximized || top->have_restore_geom ||
      vt_surface_has_role(wm->keyboard_focus, VT_SURFACE_ROLE_XDG_POPUP) ||
      !_wm_mapped_window_surface(wm, top->window))
    return false;

  struct vt_window_t    *win = top->window;
  const struct vt_box_t *bounds = vt_scene_node_get_global_bounds(win->node);
  const struct vt_xdg_window_geom_t *geom = &top->xdg_surf->geom;

  struct vt_box_t start = {
      .x = bounds->x + geom->x,
      .y = bounds->y + geom->y,
      .width = geom->w ? (int32_t)geom->w : bounds->width,
      .height = geom->h ? (int32_t)geom->h : bounds->height,
  };

  if (start.width <= 0 || start.height <= 0)
    return false;

  struct vt_seat_t *seat = wm->comp->seat;
  win->queued_width = 0;
  win->geometry_generation++;
  wm->interaction = (struct vt_window_interaction_t){
      .window = win,
      .button = button,
      .start = start,
      .pointer_x = seat->pointer_x,
      .pointer_y = seat->pointer_y,
  };

  vt_seat_set_pointer_focus(seat, NULL, 0, 0);

  if (edges) {
    const struct vt_output_t *output =
        vt_scene_node_primary_output(wm->comp, win->node);
    float refresh =
        output && output->refresh_rate > 0 ? output->refresh_rate : 60.0f;
    wm->interaction.resize_interval_msec = (uint32_t)ceilf(1000.0f / refresh);
    wm->interaction.resize = (struct vt_window_resize_t){
        .generation = win->geometry_generation,
        .edges = edges,
        .width = start.width,
        .height = start.height,
        .anchor_x = (int64_t)start.x +
                    (edges & VT_WINDOW_RESIZE_LEFT ? start.width : 0),
        .anchor_y = (int64_t)start.y +
                    (edges & VT_WINDOW_RESIZE_TOP ? start.height : 0),
    };
  }

  return true;
}

static void _wm_clear_interaction(struct vt_window_manager_t *wm) {
  if (wm->interaction.resize_scheduled)
    wl_event_source_timer_update(wm->resize_timer, 0);

  wm->interaction = (struct vt_window_interaction_t){0};
}

static void _wm_finish_interaction(struct vt_window_manager_t *wm) {
  if (wm->interaction.sent_width)
    _wm_send_resize(wm, false);

  vt_proto_vt_shell_interaction_finished(wm->interaction.window);
  _wm_clear_interaction(wm);
  vt_window_manager_repick_pointer(wm);
}

static void _wm_handle_pointer_position(struct wl_listener *listener,
                                        void               *data) {
  struct vt_window_manager_t *wm =
      wl_container_of(listener, wm, pointer_position);
  const struct vt_seat_pointer_position_event_t *event = data;
  struct vt_seat_t                              *seat = wm->comp->seat;

  if (wm->interaction.window) {
    if (!seat->pointer_inside)
      _wm_finish_interaction(wm);
    else if (event->moved)
      _wm_update_interaction(wm);

    return;
  }

  vt_window_manager_repick_pointer(wm);
}

static void _wm_handle_pointer_button(struct wl_listener *listener,
                                      void               *data) {
  struct vt_window_manager_t *wm =
      wl_container_of(listener, wm, pointer_button);
  struct vt_seat_pointer_button_event_t *event = data;

  if (wm->shell && vt_proto_vt_shell_binding(wm, event))
    event->handled = true;

  if (wm->interaction.window) {
    event->handled = true;

    if (!event->pressed && event->button == wm->interaction.button)
      _wm_finish_interaction(wm);

    return;
  }

  if (wm->shell && !event->handled && !wm->comp->session_lock.active) {
    struct vt_xdg_toplevel_t *top = _wm_toplevel_at_surface(event->surface);

    if (top && top->window && top->window->shell) {
      event->serial = wl_display_next_serial(wm->comp->wl.dsp);
      vt_proto_vt_shell_button(top->window, event->serial, event->button,
                               event->pressed);
    }
  }

  if (!event->pressed || event->handled)
    return;

  if (wm->comp->session_lock.active && event->surface)
    vt_seat_set_keyboard_focus(wm->comp->seat, event->surface);
}

static void _wm_raise_transient_branch(struct vt_xdg_toplevel_t *top,
                                       struct vt_xdg_toplevel_t *skip_child) {
  if (!top->window)
    return;

  vt_scene_node_raise_to_top(top->window->node);

  struct vt_xdg_toplevel_t *child;

  wl_list_for_each_reverse(child, &top->childs, link) {
    if (child != skip_child)
      _wm_raise_transient_branch(child, NULL);
  }
}

/* raise the parents and siblings before the selected branch */
static void _wm_raise_transient_family(struct vt_xdg_toplevel_t *top,
                                       struct vt_xdg_toplevel_t *skip_child) {
  if (top->parent)
    _wm_raise_transient_family(top->parent, top);
  _wm_raise_transient_branch(top, skip_child);
}

/* ======================== */
/* ====== PUBLIC API ====== */
/* ======================== */

void vt_window_manager_init(struct vt_window_manager_t *wm,
                            struct vt_compositor_t     *comp) {
  assert(wm && comp);

  wm->comp = comp;
  wm->shell = NULL;
  wm->focused_window = NULL;
  wm->keyboard_focus = NULL;
  wm->interaction = (struct vt_window_interaction_t){0};
  wm->resize_timer =
      wl_event_loop_add_timer(comp->wl.evloop, _wm_resize_timer, wm);
  wl_list_init(&wm->windows);
  wl_list_init(&wm->window_lists);
  wl_list_init(&wm->streams);
  wm->pointer_button.notify = _wm_handle_pointer_button;
  wl_signal_add(&comp->seat->pointer_button, &wm->pointer_button);
  wm->pointer_position.notify = _wm_handle_pointer_position;
  wl_signal_add(&comp->seat->pointer_position, &wm->pointer_position);
}

void vt_window_manager_finish(struct vt_window_manager_t *wm) {
  if (wm->resize_timer)
    wl_event_source_remove(wm->resize_timer);

  wl_list_remove(&wm->pointer_button.link);
  wl_list_remove(&wm->pointer_position.link);
  wm->comp = NULL;
}

bool vt_window_manager_focus_window(struct vt_window_manager_t *wm,
                                    struct vt_window_t         *win) {
  if (!wm->comp || (win && wm->comp->session_lock.active))
    return false;

  struct vt_surface_t *surf = _wm_mapped_window_surface(wm, win);

  if (win && !surf)
    return false;

  _wm_set_keyboard_focus(wm, win, surf);
  return true;
}

bool vt_window_manager_close_window(struct vt_window_manager_t *wm,
                                    struct vt_window_t         *win) {
  if (!wm || !wm->comp || wm->comp->session_lock.active)
    return false;

  struct vt_xdg_toplevel_t *top =
      _wm_toplevel_at_surface(_wm_mapped_window_surface(wm, win));

  if (!top || top->window != win || !top->xdg_toplevel_res)
    return false;

  xdg_toplevel_send_close(top->xdg_toplevel_res);
  return true;
}

void vt_window_manager_surface_unavailable(struct vt_window_manager_t *wm,
                                           struct vt_surface_t        *surf) {
  if (!wm->comp)
    return;

  if (vt_surface_has_role(surf, VT_SURFACE_ROLE_XDG_TOPLEVEL)) {
    struct vt_xdg_toplevel_t *top = _wm_toplevel_at_surface(surf);

    if (top && top->window) {
      struct vt_seat_t *seat = wm->comp->seat;

      if (seat && _wm_toplevel_at_surface(seat->implicit_grab.origin) == top)
        seat->implicit_grab.origin = NULL;

      if (seat && _wm_toplevel_at_surface(seat->drag.origin) == top)
        vt_proto_wl_data_device_drag_cancel(seat);

      vt_window_manager_cancel_window_interaction(top->window);
    }
  }

  struct vt_surface_t *focus = wm->keyboard_focus;

  while (focus && focus != surf)
    focus = _wm_popup_parent(focus);

  if (!focus)
    return;

  vt_window_manager_focus_window(wm, NULL);
}

void vt_window_manager_focus_grabbed_popup(struct vt_window_manager_t *wm,
                                           struct vt_surface_t        *surf) {
  struct vt_xdg_toplevel_t *top =
      _wm_toplevel_at_surface(_wm_popup_parent(surf));

  if (top && surf->res && _wm_mapped_window_surface(wm, top->window))
    _wm_set_keyboard_focus(wm, top->window, surf);
}

struct vt_window_t *
vt_window_manager_pointer_window(struct vt_window_manager_t *wm) {
  struct vt_seat_t *seat = wm->comp->seat;

  if (!seat->pointer_inside)
    return NULL;

  /* a grab can keep pointer focus on a different window */
  struct vt_surface_t *surf = seat->ptr_focus.surf;

  if (seat->implicit_grab.origin || seat->drag.origin || wm->interaction.window)
    surf =
        vt_scene_surface_at(wm->comp->scene, seat->pointer_x, seat->pointer_y);

  struct vt_xdg_toplevel_t *top = _wm_toplevel_at_surface(surf);
  return top ? top->window : NULL;
}

void vt_window_manager_repick_pointer(struct vt_window_manager_t *wm) {
  if (!wm->comp || wm->interaction.window)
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

  if (wm->shell) {
    struct vt_xdg_toplevel_t *top =
        _wm_toplevel_at_surface(seat->ptr_focus.surf);
    vt_proto_vt_shell_pointer(wm, top ? top->window : NULL);
    vt_proto_vt_shell_motion(wm, vt_util_get_time_msec(), false);
  }
}

struct vt_window_t *
vt_window_manager_create_window(struct vt_window_manager_t *wm,
                                struct vt_scene_node_t     *node) {
  assert(wm);

  struct vt_window_t *win = calloc(1, sizeof(*win));

  if (!win)
    return NULL;

  win->wm = wm;
  win->node = node;
  wl_list_init(&win->observers);
  wl_list_insert(&wm->windows, &win->link);

  return win;
}

void vt_window_manager_destroy_window(struct vt_window_t *win) {
  assert(win);

  if (win->wm->interaction.window == win)
    vt_window_manager_cancel_window_interaction(win);

  vt_proto_vt_window_list_close(win);
  wl_list_remove(&win->link);

  if (win->wm->focused_window == win)
    vt_window_manager_focus_window(win->wm, NULL);
  free(win);
}

void vt_window_manager_raise_window(struct vt_window_manager_t *wm,
                                    struct vt_window_t         *win) {
  assert(wm && win);

  if (win->wm != wm || !win->node)
    return;

  struct vt_surface_t      *surf = _wm_window_surface(win);
  struct vt_xdg_toplevel_t *top =
      surf && surf->mapped ? _wm_toplevel_at_surface(surf) : NULL;

  if (top && top->window == win)
    _wm_raise_transient_family(top, NULL);
  else
    vt_scene_node_raise_to_top(win->node);
}

struct vt_box_t vt_window_manager_get_geometry(struct vt_xdg_toplevel_t *top) {
  const struct vt_box_t *bounds =
      vt_scene_node_get_global_bounds(top->window->node);
  const struct vt_xdg_window_geom_t *geom = &top->xdg_surf->geom;
  return (struct vt_box_t){
      .x = VT_MIN(INT32_MAX, (int64_t)bounds->x + geom->x),
      .y = VT_MIN(INT32_MAX, (int64_t)bounds->y + geom->y),
      .width = geom->w ? (int32_t)geom->w : bounds->width,
      .height = geom->h ? (int32_t)geom->h : bounds->height,
  };
}

void vt_window_manager_position_window(struct vt_window_t *win, int64_t x,
                                       int64_t y) {
  const struct vt_box_t *parent =
      vt_scene_node_get_global_bounds(win->node->parent);

  if (parent) {
    x -= parent->x;
    y -= parent->y;
  }

  vt_scene_node_set_position(win->node, VT_MAX(INT32_MIN, VT_MIN(x, INT32_MAX)),
                             VT_MAX(INT32_MIN, VT_MIN(y, INT32_MAX)));
}

void vt_window_manager_set_size(struct vt_xdg_toplevel_t *top, int32_t width,
                                int32_t height) {
  struct vt_window_t *win = top->window;

  if (win->wm->interaction.window == win)
    return;

  width = _wm_resize_dimension(width, top->min_width, top->max_width);
  height = _wm_resize_dimension(height, top->min_height, top->max_height);

  if (top->have_restore_geom) {
    top->restore_geom.w = width;
    top->restore_geom.h = height;
    vt_proto_xdg_toplevel_configure(top);
    return;
  }

  /* keep just the latest target until the client commits its current size */
  if (top->resize.generation &&
      top->resize.generation == win->geometry_generation &&
      !top->resize.edges) {
    win->queued_width =
        width == top->resize.width && height == top->resize.height ? 0 : width;
    win->queued_height = height;
    return;
  }

  win->geometry_generation++;
  struct vt_window_resize_t resize = {
      .generation = win->geometry_generation,
      .width = width,
      .height = height,
  };
  vt_proto_xdg_toplevel_configure_resize(top, &resize);
}

void vt_window_manager_begin_interaction(struct vt_window_manager_t *wm,
                                         struct vt_xdg_toplevel_t   *top,
                                         struct vt_seat_t           *seat,
                                         uint32_t serial, uint32_t edges) {
  if (!top || !top->window || !seat || seat != wm->comp->seat ||
      !seat->pointer_inside || wm->interaction.window || seat->drag.origin ||
      wm->comp->session_lock.active)
    return;

  uint32_t button;

  if (seat->implicit_grab.origin) {
    if (seat->implicit_grab.serial != serial ||
        _wm_toplevel_at_surface(seat->implicit_grab.origin) != top)
      return;

    struct wl_resource *origin = seat->implicit_grab.origin->res;

    if (!origin || wl_resource_get_client(origin) !=
                       wl_resource_get_client(top->xdg_toplevel_res))
      return;

    button = seat->implicit_grab.button;
  } else if (!vt_proto_vt_shell_binding_button(top->window, serial, &button)) {
    return;
  }

  if (_wm_start_interaction(wm, top, button, edges)) {
    seat->implicit_grab.origin = NULL;
    vt_seat_set_pointer_focus(seat, NULL, 0, 0);
  }
}

bool vt_window_manager_apply_resize(struct vt_window_t              *win,
                                    const struct vt_window_resize_t *resize,
                                    const struct vt_box_t           *geometry) {
  if (!win || resize->generation != win->geometry_generation ||
      geometry->width <= 0 || geometry->height <= 0)
    return false;

  /* a size-only configure must not undo a move made while it was in flight */
  if (!resize->edges) {
    struct vt_xdg_toplevel_t *top =
        _wm_toplevel_at_surface(_wm_window_surface(win));

    if (top && win->queued_width) {
      int32_t width = win->queued_width;
      win->queued_width = 0;
      top->resize = (struct vt_window_resize_t){0};
      vt_window_manager_set_size(top, width, win->queued_height);
    }

    return false;
  }

  int64_t x = resize->anchor_x - geometry->x;
  int64_t y = resize->anchor_y - geometry->y;

  if (resize->edges & VT_WINDOW_RESIZE_LEFT)
    x -= geometry->width;

  if (resize->edges & VT_WINDOW_RESIZE_TOP)
    y -= geometry->height;

  vt_window_manager_position_window(win, x, y);

  struct vt_window_interaction_t *grab = &win->wm->interaction;
  uint32_t applied = resize->revision - grab->applied_resize_revision;
  uint32_t pending = grab->resize.revision - grab->applied_resize_revision;

  if (grab->window == win && applied && applied <= pending) {
    /* committing the latest size also retires any sizes the client skipped */
    grab->applied_resize_revision = resize->revision;
    _wm_schedule_resize(win->wm);
  }

  return true;
}

void vt_window_manager_cancel_window_interaction(struct vt_window_t *win) {
  if (!win)
    return;

  win->queued_width = 0;

  if (win->wm->interaction.window == win)
    _wm_finish_interaction(win->wm);

  win->geometry_generation++;
}
