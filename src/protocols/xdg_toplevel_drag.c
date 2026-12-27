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

#include "xdg_toplevel_drag.h"
#include "src/core/scene.h"
#include "src/core/surface.h"
#include "src/wm/wm.h"
#include "wl_data_device.h"
#include "xdg-toplevel-drag-v1-server-protocol.h"
#include "xdg_shell.h"

#include <math.h>
#include <stdlib.h>
#include <wayland-server.h>

struct vt_xdg_toplevel_drag_t {
  struct vt_data_source_t  *source;
  struct vt_xdg_toplevel_t *top;
  int64_t                   offset_x, offset_y;
  int32_t                   initial_x, initial_y;
  bool                      moved, ended;
};

static void _toplevel_drag_manager_destroy(struct wl_client   *client,
                                           struct wl_resource *res);

static void _toplevel_drag_destroy(struct wl_client   *client,
                                   struct wl_resource *res);

static void _toplevel_drag_unbind(struct wl_resource *res);

static void _toplevel_drag_attach(struct wl_client   *client,
                                  struct wl_resource *res,
                                  struct wl_resource *toplevel, int32_t x,
                                  int32_t y);

static void _toplevel_drag_get(struct wl_client   *client,
                               struct wl_resource *res, uint32_t id,
                               struct wl_resource *data_source);

static void _toplevel_drag_bind(struct wl_client *client, void *data,
                                uint32_t version, uint32_t id);

static const struct xdg_toplevel_drag_v1_interface drag_impl = {
    .destroy = _toplevel_drag_destroy,
    .attach = _toplevel_drag_attach,
};

static const struct xdg_toplevel_drag_manager_v1_interface manager_impl = {
    .destroy = _toplevel_drag_manager_destroy,
    .get_xdg_toplevel_drag = _toplevel_drag_get,
};

static void _toplevel_drag_manager_destroy(struct wl_client   *client,
                                           struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _toplevel_drag_destroy(struct wl_client   *client,
                                   struct wl_resource *res) {
  (void)client;
  struct vt_xdg_toplevel_drag_t *drag = wl_resource_get_user_data(res);

  if (!drag->ended) {
    wl_resource_post_error(res, XDG_TOPLEVEL_DRAG_V1_ERROR_ONGOING_DRAG,
                           "toplevel drag has not ended");
    return;
  }

  wl_resource_destroy(res);
}

static void _toplevel_drag_unbind(struct wl_resource *res) {
  struct vt_xdg_toplevel_drag_t *drag = wl_resource_get_user_data(res);

  if (drag->top)
    vt_proto_xdg_toplevel_drag_detach(drag->top);

  if (drag->source)
    drag->source->toplevel_drag = NULL;

  free(drag);
}

static void _toplevel_drag_attach(struct wl_client   *client,
                                  struct wl_resource *res,
                                  struct wl_resource *toplevel, int32_t x,
                                  int32_t y) {
  (void)client;
  struct vt_xdg_toplevel_drag_t *drag = wl_resource_get_user_data(res);

  if (drag->ended)
    return;

  struct vt_xdg_toplevel_t *top = wl_resource_get_user_data(toplevel);

  if (drag->top || (top && top->drag)) {
    wl_resource_post_error(res, XDG_TOPLEVEL_DRAG_V1_ERROR_TOPLEVEL_ATTACHED,
                           "a toplevel is already attached to a drag");
    return;
  }

  if (!top || !top->window)
    return;

  drag->top = top;
  top->drag = drag;
  drag->offset_x = x;
  drag->offset_y = y;

  struct vt_seat_t *seat = drag->source->seat;

  if (seat && seat->drag.source == drag->source)
    vt_proto_wl_data_device_drag_motion(seat, vt_util_get_time_msec());
}

static void _toplevel_drag_get(struct wl_client   *client,
                               struct wl_resource *res, uint32_t id,
                               struct wl_resource *data_source) {
  struct vt_data_source_t *source = wl_resource_get_user_data(data_source);

  if (!source || source->seat || source->toplevel_drag) {
    wl_resource_post_error(res,
                           XDG_TOPLEVEL_DRAG_MANAGER_V1_ERROR_INVALID_SOURCE,
                           "data source has already been used");
    return;
  }

  struct vt_xdg_toplevel_drag_t *drag = calloc(1, sizeof(*drag));

  if (!drag) {
    wl_resource_post_no_memory(res);
    return;
  }

  struct wl_resource *resource =
      wl_resource_create(client, &xdg_toplevel_drag_v1_interface,
                         wl_resource_get_version(res), id);

  if (!resource) {
    free(drag);
    wl_resource_post_no_memory(res);
    return;
  }

  drag->source = source;
  source->toplevel_drag = drag;
  wl_resource_set_implementation(resource, &drag_impl, drag,
                                 _toplevel_drag_unbind);
}

static void _toplevel_drag_bind(struct wl_client *client, void *data,
                                uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &xdg_toplevel_drag_manager_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

bool vt_proto_xdg_toplevel_drag_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &xdg_toplevel_drag_manager_v1_interface,
                          1, NULL, _toplevel_drag_bind) != NULL;
}

void vt_proto_xdg_toplevel_drag_detach(struct vt_xdg_toplevel_t *top) {
  struct vt_xdg_toplevel_drag_t *drag = top->drag;

  if (!drag)
    return;

  drag->top = NULL;
  drag->moved = false;
  top->drag = NULL;
}

struct vt_scene_node_t *
vt_proto_xdg_toplevel_drag_move(struct vt_seat_t *seat) {
  struct vt_data_source_t       *source = seat->drag.source;
  struct vt_xdg_toplevel_drag_t *drag = source ? source->toplevel_drag : NULL;

  if (!drag || !drag->top || !drag->top->window)
    return NULL;

  struct vt_xdg_toplevel_t *top = drag->top;
  struct vt_window_t       *win = top->window;
  struct vt_surface_t      *surf = top->xdg_surf->surf;

  if (!seat->pointer_inside || !surf || !vt_surface_effectively_mapped(surf) ||
      top->fullscreen || top->maximized || top->applied_fullscreen ||
      top->applied_maximized)
    return win->node;

  const struct vt_xdg_window_geom_t *geom = &top->xdg_surf->geom;

  if (!drag->moved) {
    const struct vt_box_t *bounds = vt_scene_node_get_global_bounds(win->node);
    drag->initial_x = bounds->x;
    drag->initial_y = bounds->y;
    drag->moved = true;
    vt_window_manager_cancel_window_interaction(win);
    vt_window_manager_raise_window(win->wm, win);
  }

  vt_window_manager_position_window(
      win, llround(seat->pointer_x) - drag->offset_x - geom->x,
      llround(seat->pointer_y) - drag->offset_y - geom->y);
  return win->node;
}

bool vt_proto_xdg_toplevel_drag_end(struct vt_data_source_t *source,
                                    bool                     dropped) {
  struct vt_xdg_toplevel_drag_t *drag = source ? source->toplevel_drag : NULL;

  if (!drag || drag->ended)
    return false;

  bool placed = drag->top && drag->moved;

  if (placed && !dropped)
    vt_window_manager_position_window(drag->top->window, drag->initial_x,
                                      drag->initial_y);

  drag->ended = true;

  if (drag->top)
    vt_proto_xdg_toplevel_drag_detach(drag->top);

  return placed && dropped;
}

void vt_proto_xdg_toplevel_drag_source_destroy(
    struct vt_data_source_t *source) {
  if (!source->toplevel_drag)
    return;

  vt_proto_xdg_toplevel_drag_end(source, false);
  source->toplevel_drag->source = NULL;
  source->toplevel_drag = NULL;
}
