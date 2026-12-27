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

#include "surface_outputs.h"
#include "fractional_scale.h"
#include "src/core/core_types.h"
#include "src/core/scene.h"
#include "src/core/surface.h"

#include <stdlib.h>
#include <wayland-server.h>

struct vt_surface_output_t {
  struct vt_surface_t *surf;
  struct vt_output_t  *output;
  struct wl_list       surface_link, output_link;
};

static const struct vt_box_t *
_surface_outputs_bounds(struct vt_surface_t *surf);

static uint64_t _surface_outputs_overlap(const struct vt_box_t    *box,
                                         const struct vt_output_t *output);

static void _surface_outputs_send_membership(struct vt_surface_output_t *entry,
                                             bool entered);

static void
_surface_outputs_remove_membership(struct vt_surface_output_t *entry,
                                   bool                        notify);

static void _surface_outputs_update(struct vt_surface_t *surf);

static void _surface_outputs_dispatch(void *data);

static const struct vt_box_t *
_surface_outputs_bounds(struct vt_surface_t *surf) {
  if (!vt_surface_effectively_mapped(surf))
    return NULL;

  if (vt_surface_has_role(surf, VT_SURFACE_ROLE_CURSOR)) {
    struct vt_seat_t *seat = surf->comp->seat;
    return seat && seat->cursor_box_valid && seat->cursor_output_surface == surf
               ? &seat->cursor_box
               : NULL;
  }

  return surf->scene_node ? vt_scene_node_get_global_bounds(surf->scene_node)
                          : NULL;
}

static uint64_t _surface_outputs_overlap(const struct vt_box_t    *box,
                                         const struct vt_output_t *output) {
  if (!box || !output->proto.global || box->width <= 0 || box->height <= 0)
    return 0;

  int64_t left = VT_MAX(box->x, output->x);
  int64_t top = VT_MAX(box->y, output->y);
  int64_t right = VT_MIN((int64_t)box->x + box->width,
                         (int64_t)output->x + output->logical_width);
  int64_t bottom = VT_MIN((int64_t)box->y + box->height,
                          (int64_t)output->y + output->logical_height);

  if (right <= left || bottom <= top)
    return 0;

  return (uint64_t)(right - left) * (bottom - top);
}

static void _surface_outputs_send_membership(struct vt_surface_output_t *entry,
                                             bool entered) {
  struct wl_resource *surf_res = entry->surf->res;
  struct wl_client   *client = wl_resource_get_client(surf_res);
  struct wl_resource *res;
  wl_resource_for_each(res, &entry->output->proto.resources) {
    if (wl_resource_get_client(res) != client)
      continue;

    if (entered)
      wl_surface_send_enter(surf_res, res);
    else
      wl_surface_send_leave(surf_res, res);
  }
}

static void
_surface_outputs_remove_membership(struct vt_surface_output_t *entry,
                                   bool                        notify) {
  if (notify)
    _surface_outputs_send_membership(entry, false);

  wl_list_remove(&entry->surface_link);
  wl_list_remove(&entry->output_link);
  free(entry);
}

static void _surface_outputs_update(struct vt_surface_t *surf) {
  const struct vt_box_t      *box = _surface_outputs_bounds(surf);
  struct vt_surface_output_t *entry, *tmp;

  wl_list_for_each_safe(entry, tmp, &surf->output_memberships, surface_link) {
    if (!_surface_outputs_overlap(box, entry->output))
      _surface_outputs_remove_membership(entry, true);
  }

  if (!box)
    return;

  int32_t             preferred_scale = 1;
  uint32_t            preferred_scale_120 = 120;
  uint64_t            best_area = 0;
  struct vt_output_t *output;

  wl_list_for_each(output, &surf->comp->outputs, link_global) {
    uint64_t area = _surface_outputs_overlap(box, output);

    if (!area)
      continue;

    if (area > best_area) {
      best_area = area;
      preferred_scale = VT_MAX(1, output->current_scale);
      preferred_scale_120 = output->scale_120;
    }

    bool had_entry = false;

    wl_list_for_each(entry, &surf->output_memberships, surface_link) {
      if (entry->output == output) {
        had_entry = true;
        break;
      }
    }

    if (had_entry)
      continue;

    entry = malloc(sizeof(*entry));

    if (!entry) {
      wl_resource_post_no_memory(surf->res);
      return;
    }

    entry->surf = surf;
    entry->output = output;
    wl_list_insert(&surf->output_memberships, &entry->surface_link);
    wl_list_insert(&output->proto.surface_memberships, &entry->output_link);
    _surface_outputs_send_membership(entry, true);
  }

  if (best_area)
    vt_proto_fractional_scale_set_preferred(surf, preferred_scale_120);

  if (best_area && preferred_scale != surf->preferred_buffer_scale) {
    surf->preferred_buffer_scale = preferred_scale;

    if (wl_resource_get_version(surf->res) >=
        WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION)
      wl_surface_send_preferred_buffer_scale(surf->res, preferred_scale);
  }
}

static void _surface_outputs_dispatch(void *data) {
  struct vt_compositor_t *comp = data;
  comp->surface_outputs_update = NULL;

  struct vt_surface_t *surf, *tmp;

  wl_list_for_each_safe(surf, tmp, &comp->surface_outputs_dirty,
                        outputs_dirty_link) {
    wl_list_remove(&surf->outputs_dirty_link);
    wl_list_init(&surf->outputs_dirty_link);
    _surface_outputs_update(surf);
  }
}

void vt_proto_surface_outputs_track(struct vt_surface_t *surf) {
  wl_list_insert(&surf->comp->surface_outputs_tracked,
                 &surf->outputs_tracked_link);
  surf->preferred_buffer_scale = 1;
  vt_proto_fractional_scale_set_preferred(surf, 120);

  int version = wl_resource_get_version(surf->res);

  if (version >= WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION)
    wl_surface_send_preferred_buffer_scale(surf->res, 1);

  if (version >= WL_SURFACE_PREFERRED_BUFFER_TRANSFORM_SINCE_VERSION)
    wl_surface_send_preferred_buffer_transform(surf->res,
                                               WL_OUTPUT_TRANSFORM_NORMAL);
}

void vt_proto_surface_outputs_schedule(struct vt_surface_t *surf) {
  if (!surf || !surf->res || !wl_list_empty(&surf->outputs_dirty_link))
    return;

  struct vt_compositor_t *comp = surf->comp;
  wl_list_insert(comp->surface_outputs_dirty.prev, &surf->outputs_dirty_link);

  if (!comp->surface_outputs_update) {
    comp->surface_outputs_update = wl_event_loop_add_idle(
        comp->wl.evloop, _surface_outputs_dispatch, comp);

    if (!comp->surface_outputs_update) {
      wl_list_remove(&surf->outputs_dirty_link);
      wl_list_init(&surf->outputs_dirty_link);
      wl_resource_post_no_memory(surf->res);
    }
  }
}

void vt_proto_surface_outputs_layout_changed(struct vt_compositor_t *comp) {
  struct vt_surface_t *surf;

  wl_list_for_each(surf, &comp->surface_outputs_tracked, outputs_tracked_link) {
    if (surf->mapped || !wl_list_empty(&surf->output_memberships))
      vt_proto_surface_outputs_schedule(surf);
  }
}

void vt_proto_surface_outputs_new_resource(struct vt_output_t *output,
                                           struct wl_resource *res) {
  struct wl_client           *client = wl_resource_get_client(res);
  struct vt_surface_output_t *entry;

  wl_list_for_each(entry, &output->proto.surface_memberships, output_link) {
    if (wl_resource_get_client(entry->surf->res) == client)
      wl_surface_send_enter(entry->surf->res, res);
  }
}

void vt_proto_surface_outputs_forget_output(struct vt_output_t *output) {
  struct vt_surface_output_t *entry, *tmp;

  wl_list_for_each_safe(entry, tmp, &output->proto.surface_memberships,
                        output_link) {
    vt_proto_surface_outputs_schedule(entry->surf);
    _surface_outputs_remove_membership(entry, true);
  }
}

void vt_proto_surface_outputs_forget_surface(struct vt_surface_t *surf) {
  struct vt_surface_output_t *entry, *tmp;

  wl_list_for_each_safe(entry, tmp, &surf->output_memberships, surface_link) {
    _surface_outputs_remove_membership(entry, false);
  }

  wl_list_remove(&surf->outputs_dirty_link);
  wl_list_remove(&surf->outputs_tracked_link);
}
