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

#include "pointer_constraints.h"
#include "pointer-constraints-unstable-v1-server-protocol.h"
#include "src/core/content_update.h"
#include "src/core/core_types.h"
#include "src/core/scene.h"
#include "src/core/surface.h"

#include <math.h>
#include <stdlib.h>
#include <wayland-server.h>

struct vt_pointer_constraint_t {
  struct wl_resource  *res;
  struct vt_surface_t *surf;
  struct vt_seat_t    *seat;
  struct wl_list       snapshots;
  pixman_region32_t    region, pending_region, effective_region;
  uint32_t             lifetime;
  bool                 lock, spent, region_set, region_pending;
  bool                 pending_region_set, hint_set, hint_pending;
  double               hint_x, hint_y, pending_hint_x, pending_hint_y;
};

struct vt_pointer_constraint_state_t {
  struct vt_pointer_constraint_t *constraint;
  struct wl_list                  link;
  pixman_region32_t               region;
  bool                            region_set, region_changed, hint_changed;
  double                          hint_x, hint_y;
};

static void _constraint_destroy(struct wl_client   *client,
                                struct wl_resource *res);

static bool _constraint_contains(pixman_region32_t *region, double x, double y);

static void
_constraint_update_region(struct vt_pointer_constraint_t *constraint);

static void _constraint_deactivate(struct vt_pointer_constraint_t *constraint,
                                   bool                            notify);

static void _constraint_detach(struct vt_pointer_constraint_t *constraint,
                               bool                            notify);

static void _constraint_unbind(struct wl_resource *res);

static void _constraint_set_region(struct wl_client   *client,
                                   struct wl_resource *res,
                                   struct wl_resource *region_resource);

static void _constraint_set_hint(struct wl_client   *client,
                                 struct wl_resource *res, wl_fixed_t x,
                                 wl_fixed_t y);

static void _constraint_create(struct wl_client   *client,
                               struct wl_resource *res, uint32_t id,
                               struct wl_resource *surface,
                               struct wl_resource *pointer,
                               struct wl_resource *region, uint32_t lifetime,
                               bool lock);

static void _constraint_lock(struct wl_client *client, struct wl_resource *res,
                             uint32_t id, struct wl_resource *surface,
                             struct wl_resource *pointer,
                             struct wl_resource *region, uint32_t lifetime);

static void _constraint_confine(struct wl_client   *client,
                                struct wl_resource *res, uint32_t id,
                                struct wl_resource *surface,
                                struct wl_resource *pointer,
                                struct wl_resource *region, uint32_t lifetime);

static void _constraint_bind(struct wl_client *client, void *data,
                             uint32_t version, uint32_t id);

static bool _constraint_axis_interval(double value, double delta, int32_t low,
                                      int32_t high, double *enter,
                                      double *exit);

static void _constraint_confine_motion(pixman_region32_t *region, double from_x,
                                       double from_y, double *to_x,
                                       double *to_y);

static const struct zwp_pointer_constraints_v1_interface manager_impl = {
    .destroy = _constraint_destroy,
    .lock_pointer = _constraint_lock,
    .confine_pointer = _constraint_confine,
};

static const struct zwp_locked_pointer_v1_interface lock_impl = {
    .destroy = _constraint_destroy,
    .set_cursor_position_hint = _constraint_set_hint,
    .set_region = _constraint_set_region,
};

static const struct zwp_confined_pointer_v1_interface confine_impl = {
    .destroy = _constraint_destroy,
    .set_region = _constraint_set_region,
};

static void _constraint_destroy(struct wl_client   *client,
                                struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static bool _constraint_contains(pixman_region32_t *region, double x,
                                 double y) {
  return x >= INT32_MIN && y >= INT32_MIN && x < INT32_MAX && y < INT32_MAX &&
         pixman_region32_contains_point(region, (int32_t)floor(x),
                                        (int32_t)floor(y), NULL);
}

static void
_constraint_update_region(struct vt_pointer_constraint_t *constraint) {
  struct vt_surface_t *surf = constraint->surf;
  pixman_region32_t   *effective = &constraint->effective_region;
  pixman_region32_clear(effective);

  if (!surf || surf->applied.width <= 0 || surf->applied.height <= 0)
    return;

  pixman_region32_union_rect(effective, effective, 0, 0, surf->applied.width,
                             surf->applied.height);

  if (!surf->applied.input_region_infinite)
    pixman_region32_intersect(effective, effective,
                              &surf->applied.input_region);

  if (constraint->region_set)
    pixman_region32_intersect(effective, effective, &constraint->region);
}

static void _constraint_deactivate(struct vt_pointer_constraint_t *constraint,
                                   bool                            notify) {
  if (constraint->seat->pointer_constraint != constraint)
    return;

  constraint->seat->pointer_constraint = NULL;

  if (constraint->lifetime == ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT) {
    constraint->spent = true;

    if (constraint->surf)
      constraint->surf->pointer_constraint = NULL;

    constraint->surf = NULL;
  }

  if (!notify)
    return;

  if (constraint->lock)
    zwp_locked_pointer_v1_send_unlocked(constraint->res);
  else
    zwp_confined_pointer_v1_send_unconfined(constraint->res);
}

static void _constraint_detach(struct vt_pointer_constraint_t *constraint,
                               bool                            notify) {
  _constraint_deactivate(constraint, notify);

  if (constraint->surf && constraint->surf->pointer_constraint == constraint)
    constraint->surf->pointer_constraint = NULL;

  constraint->surf = NULL;
  struct vt_pointer_constraint_state_t *snapshot, *tmp;

  wl_list_for_each_safe(snapshot, tmp, &constraint->snapshots, link) {
    snapshot->constraint = NULL;
    wl_list_remove(&snapshot->link);
    wl_list_init(&snapshot->link);
  }
}

static void _constraint_unbind(struct wl_resource *res) {
  struct vt_pointer_constraint_t *constraint = wl_resource_get_user_data(res);

  if (!constraint)
    return;

  struct vt_surface_t *surf = constraint->surf;
  struct vt_seat_t    *seat = constraint->seat;
  bool warp = seat->pointer_constraint == constraint && constraint->lock &&
              constraint->hint_set && seat->ptr_focus.surf == surf &&
              _constraint_contains(&constraint->effective_region,
                                   constraint->hint_x, constraint->hint_y);
  _constraint_detach(constraint, false);

  if (warp) {
    const struct vt_box_t *box =
        vt_scene_node_get_global_bounds(surf->scene_node);
    vt_seat_pointer_warp(seat, box->x + constraint->hint_x,
                         box->y + constraint->hint_y);
  }

  pixman_region32_fini(&constraint->effective_region);
  pixman_region32_fini(&constraint->pending_region);
  pixman_region32_fini(&constraint->region);
  free(constraint);
}

static void _constraint_set_region(struct wl_client   *client,
                                   struct wl_resource *res,
                                   struct wl_resource *region_resource) {
  (void)client;
  struct vt_pointer_constraint_t *constraint = wl_resource_get_user_data(res);

  if (!constraint || constraint->spent || !constraint->surf)
    return;

  struct vt_region_t *region =
      region_resource ? wl_resource_get_user_data(region_resource) : NULL;
  constraint->region_pending = true;
  constraint->pending_region_set = region != NULL;

  if (region)
    pixman_region32_copy(&constraint->pending_region, &region->region);
}

static void _constraint_set_hint(struct wl_client   *client,
                                 struct wl_resource *res, wl_fixed_t x,
                                 wl_fixed_t y) {
  (void)client;
  struct vt_pointer_constraint_t *constraint = wl_resource_get_user_data(res);

  if (!constraint || constraint->spent || !constraint->surf)
    return;

  constraint->pending_hint_x = wl_fixed_to_double(x);
  constraint->pending_hint_y = wl_fixed_to_double(y);
  constraint->hint_pending = true;
}

static void _constraint_create(struct wl_client   *client,
                               struct wl_resource *res, uint32_t id,
                               struct wl_resource *surface,
                               struct wl_resource *pointer,
                               struct wl_resource *region, uint32_t lifetime,
                               bool lock) {
  struct vt_surface_t *surf = wl_resource_get_user_data(surface);
  struct vt_pointer_t *ptr = wl_resource_get_user_data(pointer);

  if (surf && ptr && surf->pointer_constraint) {
    wl_resource_post_error(res,
                           ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,
                           "surface already has a pointer constraint");
    return;
  }

  struct wl_resource *con =
      wl_resource_create(client,
                         lock ? &zwp_locked_pointer_v1_interface
                              : &zwp_confined_pointer_v1_interface,
                         wl_resource_get_version(res), id);

  if (!con) {
    wl_resource_post_no_memory(res);
    return;
  }

  const void *impl =
      lock ? (const void *)&lock_impl : (const void *)&confine_impl;

  if (!surf || !ptr ||
      (lifetime != ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT &&
       lifetime != ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT)) {
    wl_resource_set_implementation(con, impl, NULL, NULL);
    return;
  }

  struct vt_pointer_constraint_t *constraint = calloc(1, sizeof(*constraint));

  if (!constraint) {
    wl_resource_post_no_memory(res);
    return;
  }

  constraint->res = con;
  constraint->surf = surf;
  constraint->seat = ptr->seat;
  constraint->lifetime = lifetime;
  constraint->lock = lock;
  wl_list_init(&constraint->snapshots);
  pixman_region32_init(&constraint->region);
  pixman_region32_init(&constraint->pending_region);
  pixman_region32_init(&constraint->effective_region);
  struct vt_region_t *initial =
      region ? wl_resource_get_user_data(region) : NULL;

  if (initial) {
    pixman_region32_copy(&constraint->region, &initial->region);
    constraint->region_set = true;
  }

  wl_resource_set_implementation(con, impl, constraint, _constraint_unbind);
  surf->pointer_constraint = constraint;
  _constraint_update_region(constraint);
  vt_proto_pointer_constraints_update(ptr->seat);
}

static void _constraint_lock(struct wl_client *client, struct wl_resource *res,
                             uint32_t id, struct wl_resource *surface,
                             struct wl_resource *pointer,
                             struct wl_resource *region, uint32_t lifetime) {
  _constraint_create(client, res, id, surface, pointer, region, lifetime, true);
}

static void _constraint_confine(struct wl_client   *client,
                                struct wl_resource *res, uint32_t id,
                                struct wl_resource *surface,
                                struct wl_resource *pointer,
                                struct wl_resource *region, uint32_t lifetime) {
  _constraint_create(client, res, id, surface, pointer, region, lifetime,
                     false);
}

static void _constraint_bind(struct wl_client *client, void *data,
                             uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &zwp_pointer_constraints_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

static bool _constraint_axis_interval(double value, double delta, int32_t low,
                                      int32_t high, double *enter,
                                      double *exit) {
  if (delta == 0)
    return value >= low && value < high;

  double first = (low - value) / delta;
  double last = (high - value) / delta;
  *enter = VT_MAX(*enter, VT_MIN(first, last));
  *exit = VT_MIN(*exit, VT_MAX(first, last));
  return *enter <= *exit;
}

static void _constraint_confine_motion(pixman_region32_t *region, double from_x,
                                       double from_y, double *to_x,
                                       double *to_y) {
  double dx = *to_x - from_x;
  double dy = *to_y - from_y;

  if (dx == 0 && dy == 0)
    return;

  int             count;
  pixman_box32_t *rects = pixman_region32_rectangles(region, &count);
  /* pixman sorts the rectangles into horizontal bands */
  double covered = 0;
  int    row = dy < 0 ? -1 : 1;

  for (int first = row > 0 ? 0 : count - 1;
       first >= 0 && first < count && covered < 1;) {
    int last = first;

    while (last + row >= 0 && last + row < count &&
           rects[last + row].y1 == rects[first].y1) {
      last += row;
    }

    int start = VT_MIN(first, last), end = VT_MAX(first, last);
    int column = dx < 0 ? -1 : 1;

    for (int i = column > 0 ? start : end; i >= start && i <= end;
         i += column) {
      double enter = 0, exit = 1;

      if (_constraint_axis_interval(from_x, dx, rects[i].x1, rects[i].x2,
                                    &enter, &exit) &&
          _constraint_axis_interval(from_y, dy, rects[i].y1, rects[i].y2,
                                    &enter, &exit) &&
          enter <= covered && exit > covered)
        covered = exit;
    }

    first = last + row;
  }

  if (covered == 1 && _constraint_contains(region, *to_x, *to_y))
    return;

  /* a bottom or right edge is exclusive and events round to wl_fixed */
  double margin = (1.0 / 128.0) / VT_MAX(fabs(dx), fabs(dy));
  covered = VT_MAX(0, covered - margin);
  *to_x = from_x + dx * covered;
  *to_y = from_y + dy * covered;
}

bool vt_proto_pointer_constraints_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &zwp_pointer_constraints_v1_interface,
                          1, NULL, _constraint_bind) != NULL;
}

bool vt_proto_pointer_constraints_commit(struct vt_content_update_t *cu) {
  struct vt_pointer_constraint_t *constraint = cu->surf->pointer_constraint;

  if (!constraint || (!constraint->region_pending && !constraint->hint_pending))
    return true;

  struct vt_pointer_constraint_state_t *snapshot = calloc(1, sizeof(*snapshot));

  if (!snapshot) {
    wl_resource_post_no_memory(cu->surf->res);
    return false;
  }

  snapshot->constraint = constraint;
  snapshot->region_changed = constraint->region_pending;
  snapshot->region_set = constraint->pending_region_set;
  pixman_region32_init(&snapshot->region);

  if (snapshot->region_changed && snapshot->region_set)
    pixman_region32_copy(&snapshot->region, &constraint->pending_region);

  snapshot->hint_changed = constraint->hint_pending;
  snapshot->hint_x = constraint->pending_hint_x;
  snapshot->hint_y = constraint->pending_hint_y;
  constraint->region_pending = false;
  constraint->hint_pending = false;

  wl_list_insert(&constraint->snapshots, &snapshot->link);
  cu->pointer_constraint = snapshot;

  return true;
}

void vt_proto_pointer_constraints_apply(struct vt_content_update_t *cu) {
  struct vt_pointer_constraint_t *constraint = cu->surf->pointer_constraint;

  if (!constraint)
    return;

  struct vt_pointer_constraint_state_t *snapshot = cu->pointer_constraint;
  bool changed = cu->state.input_region_changed || cu->state.buffer_attached ||
                 cu->state.buffer_scale_changed ||
                 cu->state.buffer_transform_changed || cu->viewport_changed;

  if (snapshot && snapshot->constraint == constraint) {
    if (snapshot->region_changed) {
      constraint->region_set = snapshot->region_set;
      pixman_region32_copy(&constraint->region, &snapshot->region);
      changed = true;
    }

    if (snapshot->hint_changed) {
      constraint->hint_set = true;
      constraint->hint_x = snapshot->hint_x;
      constraint->hint_y = snapshot->hint_y;
    }
  }

  if (changed) {
    _constraint_update_region(constraint);
    vt_proto_pointer_constraints_update(constraint->seat);
  }
}

void vt_proto_pointer_constraints_discard(struct vt_content_update_t *cu) {
  struct vt_pointer_constraint_state_t *snapshot = cu->pointer_constraint;

  if (!snapshot)
    return;

  wl_list_remove(&snapshot->link);
  pixman_region32_fini(&snapshot->region);
  free(snapshot);
}

void vt_proto_pointer_constraints_surface_destroy(struct vt_surface_t *surf) {
  if (surf->pointer_constraint)
    _constraint_detach(surf->pointer_constraint, true);
}

void vt_proto_pointer_constraints_update(struct vt_seat_t *seat) {
  struct vt_surface_t            *surf = seat->ptr_focus.surf;
  struct vt_pointer_constraint_t *constraint =
      surf ? surf->pointer_constraint : NULL;
  const struct vt_box_t *box =
      surf ? vt_scene_node_get_global_bounds(surf->scene_node) : NULL;

  if (constraint &&
      (!seat->pointer_inside || !box || !vt_surface_effectively_mapped(surf) ||
       !_constraint_contains(&constraint->effective_region,
                             seat->pointer_x - box->x,
                             seat->pointer_y - box->y)))
    constraint = NULL;

  if (constraint == seat->pointer_constraint)
    return;

  if (seat->pointer_constraint)
    _constraint_deactivate(seat->pointer_constraint, true);

  if (!constraint)
    return;

  seat->pointer_constraint = constraint;

  if (constraint->lock)
    zwp_locked_pointer_v1_send_locked(constraint->res);
  else
    zwp_confined_pointer_v1_send_confined(constraint->res);
}

bool vt_proto_pointer_constraints_motion(struct vt_seat_t *seat, double *x,
                                         double *y) {
  struct vt_pointer_constraint_t *constraint = seat->pointer_constraint;

  if (!constraint)
    return true;

  if (constraint->lock)
    return false;

  const struct vt_box_t *box =
      vt_scene_node_get_global_bounds(constraint->surf->scene_node);
  double to_x = *x - box->x, to_y = *y - box->y;
  _constraint_confine_motion(&constraint->effective_region,
                             seat->pointer_x - box->x, seat->pointer_y - box->y,
                             &to_x, &to_y);
  *x = box->x + to_x;
  *y = box->y + to_y;
  return true;
}
