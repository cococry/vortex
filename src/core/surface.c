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

#include "surface.h"
#include "src/core/buffer.h"
#include "src/core/content_update.h"
#include "src/core/core_types.h"
#include "src/core/profiling.h"
#include "src/core/scene.h"
#include "src/core/surface_addon.h"
#include "src/core/util.h"
#include "src/protocols/presentation.h"
#include "src/protocols/surface_outputs.h"
#include "src/protocols/surface_release.h"
#include "src/protocols/vt_surface.h"
#include "src/protocols/wl_data_device.h"
#include "src/protocols/wl_subcompositor.h"
#include <string.h>
#include <wayland-server-protocol.h>
#include <wayland-util.h>

#define _SUBSYS_NAME "SURFACE"

bool vt_surface_init(struct vt_surface_t *surf) {
  if (!surf)
    return false;

  vt_surface_pending_state_init(&surf->pending);
  vt_surface_pending_state_defaults(&surf->pending);
  vt_surface_applied_state_init(&surf->applied);
  vt_surface_applied_state_defaults(&surf->applied);

  wl_list_init(&surf->content_updates);
  wl_list_init(&surf->subsurface.childs);
  wl_list_init(&surf->subsurface.stacking);
  wl_list_init(&surf->addons);

  wl_list_init(&surf->link);
  wl_list_init(&surf->output_memberships);
  wl_list_init(&surf->outputs_tracked_link);
  wl_list_init(&surf->outputs_dirty_link);
  wl_list_init(&surf->frame_callbacks);
  wl_list_init(&surf->presentation_feedbacks);
  wl_list_init(&surf->fifo.link);

  surf->role.impl = NULL;

  surf->scene_node = NULL;

  surf->proto_state.linux_dmabuf_v1 = NULL;

  surf->damaged = false;
  surf->mapped = false;

  return true;
}

void vt_surface_set_mapped(struct vt_surface_t *surf, bool mapped) {
  VT_PROFILE_SCOPE();

  if (!surf || !surf->comp || surf->mapped == mapped)
    return;

  bool damage_scene =
      surf->scene_node && !vt_surface_has_role(surf, VT_SURFACE_ROLE_CURSOR) &&
      !vt_surface_has_role(surf, VT_SURFACE_ROLE_VT_BACKGROUND) &&
      !vt_surface_has_role(surf, VT_SURFACE_ROLE_VT_SHELL_OUTPUT);

  if (damage_scene && vt_surface_effectively_mapped(surf))
    vt_scene_node_damage_whole(surf->comp, surf->scene_node);
  surf->mapped = mapped;
  vt_scene_node_schedule_surface_outputs(surf->scene_node);
  vt_scene_invalidate_visibility(surf->comp);

  struct vt_window_manager_t *wm = &surf->comp->wm;
  /* clear references while the surface still has its role */

  if (!mapped) {
    if (surf->comp->seat)
      vt_proto_wl_data_device_surface_unavailable(surf->comp->seat, surf);

    vt_window_manager_surface_unavailable(wm, surf);
  }

  if (vt_surface_role_is_active(surf) && surf->role.impl->mapping_changed) {
    surf->role.impl->mapping_changed(surf, mapped);
  }

  if (!mapped)
    vt_proto_vt_surface_update(surf, false, true, NULL);
  vt_window_manager_repick_pointer(wm);

  if (damage_scene && vt_surface_effectively_mapped(surf))
    vt_scene_node_damage_whole(surf->comp, surf->scene_node);
}

bool vt_surface_apply_buffer_use(struct vt_surface_t    *surf,
                                 struct vt_buffer_use_t *new_use) {
  VT_PROFILE_SCOPE();

  if (!surf)
    return false;

  struct vt_buffer_use_t *old = surf->current_buf_use;
  bool                    visibility_changed =
      !vt_buffer_scanout_layout_equal(old ? old->buf : NULL,
                                      new_use ? new_use->buf : NULL) ||
      (old && old->release && vt_buffer_release_needs_fence(old->release)) !=
          (new_use && new_use->release &&
           vt_buffer_release_needs_fence(new_use->release));

  surf->current_buf_use = new_use;

  if (visibility_changed)
    vt_scene_invalidate_visibility(surf->comp);

  if (old) {
    vt_buffer_use_unref(&old);
  }

  return true;
}

void vt_surface_apply_pending_frame_callbacks(
    struct vt_surface_t *surf, struct vt_surface_state_pending_t *state) {
  VT_PROFILE_SCOPE();

  if (wl_list_empty(&state->frame_callbacks))
    return;

  wl_list_insert_list(surf->frame_callbacks.prev, &state->frame_callbacks);

  wl_list_init(&state->frame_callbacks);
}

void vt_surface_pending_state_init(struct vt_surface_state_pending_t *state) {
  VT_PROFILE_SCOPE();

  if (!state)
    return;

  memset(state, 0, sizeof(*state));

  pixman_region32_init(&state->input_region);
  pixman_region32_init(&state->opaque_region);

  pixman_region32_init(&state->damage_surface);
  pixman_region32_init(&state->damage_buffer);

  wl_list_init(&state->frame_callbacks);
  wl_list_init(&state->release_callbacks);
  wl_list_init(&state->presentation_feedbacks);
}

void vt_surface_pending_state_defaults(
    struct vt_surface_state_pending_t *state) {
  VT_PROFILE_SCOPE();

  if (!state)
    return;

  state->buffer_scale = 1;
  state->buffer_transform = WL_OUTPUT_TRANSFORM_NORMAL;

  state->alpha_factor = UINT32_MAX;
  state->input_region_infinite = true;
}

void vt_surface_applied_state_init(struct vt_surface_state_applied_t *state) {
  VT_PROFILE_SCOPE();

  if (!state)
    return;

  memset(state, 0, sizeof(*state));

  pixman_region32_init(&state->input_region);
  pixman_region32_init(&state->opaque_region);

  pixman_region32_init(&state->damage);
}

void vt_surface_applied_state_defaults(
    struct vt_surface_state_applied_t *state) {
  if (!state)
    return;

  state->buffer_scale = 1;
  state->buffer_transform = WL_OUTPUT_TRANSFORM_NORMAL;

  state->alpha_factor = UINT32_MAX;
  state->input_region_infinite = true;
}

void vt_surface_pending_state_move(struct vt_surface_state_pending_t *dst,
                                   struct vt_surface_state_pending_t *src) {
  VT_PROFILE_SCOPE();

  if (!dst || !src || dst == src)
    return;

  vt_surface_pending_state_init(dst);
  vt_surface_pending_state_defaults(dst);

  dst->input_region_changed = src->input_region_changed;
  dst->input_region_infinite = src->input_region_infinite;
  pixman_region32_copy(&dst->input_region, &src->input_region);

  dst->opaque_region_changed = src->opaque_region_changed;
  pixman_region32_copy(&dst->opaque_region, &src->opaque_region);

  dst->buffer_transform = src->buffer_transform;
  dst->buffer_transform_changed = src->buffer_transform_changed;

  dst->buffer_scale = src->buffer_scale;
  dst->buffer_scale_changed = src->buffer_scale_changed;
  dst->viewport = src->viewport;
  dst->alpha_factor = src->alpha_factor;
  dst->content_type = src->content_type;
  dst->tearing_async = src->tearing_async;
  dst->commit_timestamp_set = src->commit_timestamp_set;
  dst->commit_sec = src->commit_sec;
  dst->commit_nsec = src->commit_nsec;
  src->commit_timestamp_set = false;
  dst->fifo_set_barrier = src->fifo_set_barrier;
  dst->fifo_wait_barrier = src->fifo_wait_barrier;
  src->fifo_set_barrier = false;
  src->fifo_wait_barrier = false;

  dst->buffer_attached = src->buffer_attached;

  dst->buf = src->buf;
  src->buf = NULL;

  dst->buffer_release = src->buffer_release;
  src->buffer_release = NULL;

  pixman_region32_copy(&dst->damage_surface, &src->damage_surface);
  pixman_region32_copy(&dst->damage_buffer, &src->damage_buffer);

  dst->offset_set = src->offset_set;
  dst->offset_x = src->offset_x;
  dst->offset_y = src->offset_y;

  wl_list_insert_list(&dst->frame_callbacks, &src->frame_callbacks);
  wl_list_init(&src->frame_callbacks);
  wl_list_insert_list(&dst->release_callbacks, &src->release_callbacks);
  wl_list_init(&src->release_callbacks);
  wl_list_insert_list(&dst->presentation_feedbacks,
                      &src->presentation_feedbacks);
  wl_list_init(&src->presentation_feedbacks);

  src->input_region_changed = false;
  src->input_region_infinite = false;
  pixman_region32_clear(&src->input_region);

  src->opaque_region_changed = false;
  pixman_region32_clear(&src->opaque_region);

  src->buffer_transform_changed = false;
  src->buffer_scale_changed = false;

  src->buffer_attached = false;

  pixman_region32_clear(&src->damage_surface);
  pixman_region32_clear(&src->damage_buffer);

  src->offset_set = false;
  src->offset_x = 0;
  src->offset_y = 0;

  src->buffer_release = NULL;
}

void vt_surface_pending_state_fini(struct vt_surface_state_pending_t *state) {
  VT_PROFILE_SCOPE();

  if (!state)
    return;

  if (state->buf)
    vt_buffer_unref(&state->buf);

  if (state->buffer_release)
    vt_buffer_release_unref(&state->buffer_release);

  vt_proto_surface_release_clear(&state->release_callbacks);
  vt_proto_presentation_discard(&state->presentation_feedbacks);

  struct vt_surface_frame_callback_t *frame_cb, *frame_tmp;

  wl_list_for_each_safe(frame_cb, frame_tmp, &state->frame_callbacks, link) {

    if (frame_cb->res)
      wl_resource_destroy(frame_cb->res);
  }

  pixman_region32_fini(&state->input_region);
  pixman_region32_fini(&state->opaque_region);

  pixman_region32_fini(&state->damage_surface);
  pixman_region32_fini(&state->damage_buffer);
}

void vt_surface_applied_state_fini(struct vt_surface_state_applied_t *state) {
  if (!state)
    return;

  pixman_region32_fini(&state->input_region);
  pixman_region32_fini(&state->opaque_region);

  pixman_region32_fini(&state->damage);
}

bool vt_surface_validate_commit(struct vt_surface_t *surf) {
  VT_PROFILE_SCOPE();

  if (!surf)
    return false;

  if (vt_surface_role_is_active(surf) && surf->role.impl->validate_commit) {
    if (!surf->role.impl->validate_commit(surf))
      return false;
  }

  const struct vt_surface_addon_t *it;

  wl_list_for_each(it, &surf->addons, link) {
    if (it->impl.validate_commit) {
      if (!it->impl.validate_commit(surf)) {
        return false;
      }
    }
  }

  return true;
}

bool vt_surface_effectively_synchronized(struct vt_surface_t *surf) {
  VT_PROFILE_SCOPE();

  if (!surf)
    return false;

  while (surf) {
    if (!surf->role.impl ||
        !vt_surface_has_role(surf, VT_SURFACE_ROLE_SUBSURFACE))
      return false;

    const struct vt_subsurface_t *sub = surf->role.data;

    if (!sub || !sub->parent)
      return false;

    if (sub->synchronized)
      return true;

    surf = sub->parent;
  }
  return false;
}

bool vt_surface_effectively_mapped(struct vt_surface_t *surf) {
  VT_PROFILE_SCOPE();

  if (!surf || !surf->mapped)
    return false;

  while (vt_surface_has_role(surf, VT_SURFACE_ROLE_SUBSURFACE)) {
    struct vt_subsurface_t *sub = surf->role.data;

    if (!sub)
      return false;

    surf = sub->parent;

    if (!surf || !surf->mapped)
      return false;
  }

  if (surf->scene_node && surf->scene_node->hidden)
    return false;

  return !vt_surface_has_role(surf, VT_SURFACE_ROLE_DRAG_ICON) ||
         surf->role.data;
}

static bool _content_update_enqueue(struct vt_content_update_t *cu) {
  VT_PROFILE_SCOPE();

  if (!cu || !cu->surf || cu->queued)
    return false;

  struct vt_surface_t *surf = cu->surf;

  if (!wl_list_empty(&surf->content_updates)) {
    struct vt_content_update_t *prev =
        wl_container_of(surf->content_updates.prev, prev, queue_link);

    if (!vt_content_update_add_dependency(cu, prev)) {
      return false;
    }
  }

  wl_list_insert(cu->surf->content_updates.prev, &cu->queue_link);
  cu->queued = true;

  return true;
}

static bool
_content_update_add_child_dependencies(struct vt_content_update_t *cu) {
  VT_PROFILE_SCOPE();

  if (!cu || !cu->surf)
    return false;

  struct vt_surface_t *surf = cu->surf;

  struct vt_subsurface_t *sub;

  wl_list_for_each(sub, &surf->subsurface.childs, link) {
    struct vt_surface_t *child = sub->surf;

    if (!child)
      continue;

    struct vt_content_update_t *last_scu = vt_surface_last_scu(child);

    if (!last_scu)
      continue;

    if (vt_content_update_reaches(cu, last_scu))
      continue;

    vt_content_update_add_dependency(cu, last_scu);
  }

  return true;
}

bool vt_surface_emit_content_update(struct vt_surface_t *surf) {
  VT_PROFILE_SCOPE();

  if (!surf)
    return false;

  uint32_t buffer_width = surf->committed_buffer_width;
  uint32_t buffer_height = surf->committed_buffer_height;

  if (surf->pending.buffer_attached) {
    struct vt_buffer_t *buffer = surf->pending.buf;
    buffer_width = buffer ? buffer->width : 0;
    buffer_height = buffer ? buffer->height : 0;
  }

  int32_t width, height;

  if (!vt_proto_viewporter_compute_size(surf, buffer_width, buffer_height,
                                        &width, &height))
    return false;

  bool effectively_sync = vt_surface_effectively_synchronized(surf);

  struct vt_content_update_t *cu = vt_content_update_create(
      surf, &surf->pending, effectively_sync ? VT_CU_SYNC : VT_CU_DESYNC);

  if (!cu) {
    VT_ERROR(surf->comp->log,
             "Failed to allocate content update for surface %p", (void *)surf);
    return false;
  }

  cu->width = width;
  cu->height = height;

  if (!vt_subsurface_capture_stacking(cu)) {
    VT_ERROR(surf->comp->log,
             "Failed to capture subsurface stacking list for content update %p "
             "(surface: %p)",
             (void *)cu, (void *)surf);
    goto fail;
  }

  /* Addons capture */
  struct vt_surface_addon_t *it;

  wl_list_for_each(it, &surf->addons, link) {
    if (it->impl.commit && !it->impl.commit(surf, cu)) {
      VT_ERROR(surf->comp->log,
               "Addon commit handler of addon \"%s\" (surface: %p) failed to "
               "execute.",
               it->impl.name, (void *)surf);
      goto fail;
    }
  }

  /* Role commit */
  if (vt_surface_role_is_active(surf) && surf->role.impl->commit &&
      !surf->role.impl->commit(surf, cu)) {
    VT_ERROR(surf->comp->log,
             "Role specific commit handler of surface: %p failed to "
             "execute.",
             (void *)surf);
    goto fail;
  }

  if (!vt_content_update_finish_create(cu)) {
    VT_ERROR(surf->comp->log,
             "Failed to create buffer use for content update %p", (void *)cu);
    goto fail;
  }

  if (!_content_update_enqueue(cu)) {
    VT_ERROR(surf->comp->log,
             "Failed to enqueue content update %p for surface %p", (void *)cu,
             (void *)surf);
    goto fail;
  }

  if (!_content_update_add_child_dependencies(cu)) {
    VT_ERROR(
        surf->comp->log,
        "Failed to add child dependencies for content update %p for surface %p",
        (void *)cu, (void *)surf);
    goto fail;
  }

  surf->committed_buffer_width = buffer_width;
  surf->committed_buffer_height = buffer_height;

  if (cu->type == VT_CU_SYNC)
    return true;

  // stays queued, resolving the constraint applies it in order
  if (vt_content_update_waits(cu))
    return true;

  if (!vt_content_update_apply_dag(cu)) {
    VT_ERROR(surf->comp->log,
             "Failed to apply DAG of content update %p for surface %p",
             (void *)cu, (void *)surf);
    goto fail;
  }

  return true;

fail:
  vt_content_update_destroy(cu);
  return false;
}

struct vt_content_update_t *vt_surface_last_scu(struct vt_surface_t *surf) {
  VT_PROFILE_SCOPE();

  if (!surf)
    return NULL;

  struct vt_content_update_t *cu;

  wl_list_for_each_reverse(cu, &surf->content_updates, queue_link) {
    if (cu->type == VT_CU_SYNC) {
      return cu;
    }
  }
  return NULL;
}

void vt_surface_set_pending_buffer_release(
    struct vt_surface_t *surf, struct vt_buffer_release_t *release) {
  VT_PROFILE_SCOPE();

  if (!surf)
    return;

  surf->pending.buffer_release = release;
}

void vt_surface_frame_done(struct vt_surface_t *surf,
                           uint32_t             frame_time_msec) {
  VT_PROFILE_SCOPE();

  if (!surf)
    return;

  struct vt_surface_frame_callback_t *cb, *tmp;

  wl_list_for_each_safe(cb, tmp, &surf->frame_callbacks, link) {
    wl_callback_send_done(cb->res, frame_time_msec);

    VT_TRACE(surf->comp->log, "Sent wl_callback done for surf=%p callback=%p",
             (void *)surf, (void *)cb);

    wl_resource_destroy(cb->res);
  }
}

bool vt_surface_has_buffer_mapping(const struct vt_surface_t *surf) {
  return surf->applied.viewport.width || surf->applied.viewport.dst_width ||
         surf->applied.buffer_scale != 1 ||
         surf->applied.buffer_transform != WL_OUTPUT_TRANSFORM_NORMAL;
}

void vt_surface_source_pixels(const struct vt_surface_t *surf, double *x,
                              double *y, double *width, double *height) {
  const struct vt_viewport_t *viewport = &surf->applied.viewport;

  if (viewport->width) {
    double scale = surf->applied.buffer_scale / 256.0;
    *x = viewport->x * scale;
    *y = viewport->y * scale;
    *width = viewport->width * scale;
    *height = viewport->height * scale;
  } else {
    const struct vt_buffer_t *buffer = vt_surface_get_buffer(surf);
    bool                      swapped = surf->applied.buffer_transform & 1;
    *x = *y = 0;
    *width = swapped ? buffer->height : buffer->width;
    *height = swapped ? buffer->width : buffer->height;
  }
}

void vt_surface_buffer_rect(const struct vt_surface_t *surf,
                            const struct vt_box_t *src, double coords[4]) {
  const int32_t width = surf->applied.width, height = surf->applied.height;
  uint32_t      transform = surf->applied.buffer_transform;
  const struct vt_buffer_t *buffer = vt_surface_get_buffer(surf);
  double                    vx, vy, vw, vh;
  vt_surface_source_pixels(surf, &vx, &vy, &vw, &vh);
  double x[2] = {vx + src->x * (vw / width),
                 vx + (src->x + src->width) * (vw / width)};
  double y[2] = {vy + src->y * (vh / height),
                 vy + (src->y + src->height) * (vh / height)};

  for (int i = 0; i < 2; i++) {
    double bx = x[i], by = y[i];

    if (transform & WL_OUTPUT_TRANSFORM_FLIPPED)
      bx = ((transform & 1) ? buffer->height : buffer->width) - bx;

    switch (transform & 3) {
    case WL_OUTPUT_TRANSFORM_90:
      coords[2 * i] = by;
      coords[2 * i + 1] = buffer->height - bx;
      break;
    case WL_OUTPUT_TRANSFORM_180:
      coords[2 * i] = buffer->width - bx;
      coords[2 * i + 1] = buffer->height - by;
      break;
    case WL_OUTPUT_TRANSFORM_270:
      coords[2 * i] = buffer->width - by;
      coords[2 * i + 1] = bx;
      break;
    default:
      coords[2 * i] = bx;
      coords[2 * i + 1] = by;
      break;
    }
  }
}

bool vt_surface_texture_uv(const struct vt_surface_t *surf,
                           const struct vt_box_t *src, float uv[4]) {
  const int32_t width = surf->applied.width, height = surf->applied.height;
  uint32_t      transform = surf->applied.buffer_transform;

  if (!surf->applied.viewport.width &&
      transform == WL_OUTPUT_TRANSFORM_NORMAL) {
    uv[0] = (float)src->x / width;
    uv[1] = (float)src->y / height;
    uv[2] = (float)(src->x + src->width) / width;
    uv[3] = (float)(src->y + src->height) / height;
    return false;
  }

  const struct vt_buffer_t *buffer = vt_surface_get_buffer(surf);
  double                    coords[4];
  vt_surface_buffer_rect(surf, src, coords);
  uv[0] = coords[0] / buffer->width;
  uv[1] = coords[1] / buffer->height;
  uv[2] = coords[2] / buffer->width;
  uv[3] = coords[3] / buffer->height;

  return transform & 1;
}

bool vt_surface_set_role(struct vt_surface_t                 *surf,
                         const struct vt_surface_role_impl_t *impl,
                         void                                *data) {
  if (!surf || !impl)
    return false;

  /* Surface has never had a role. */
  if (!surf->role.impl) {
    surf->role.impl = impl;
    surf->role.data = data;
    vt_scene_invalidate_visibility(surf->comp);
    return true;
  }

  if (surf->role.impl->type == impl->type) {
    if (surf->role.data != data) {
      surf->role.data = data;
      vt_scene_invalidate_visibility(surf->comp);
    }

    return true;
  }

  /* A wl_surface can never change role. */
  return false;
}

bool vt_surface_has_role(struct vt_surface_t        *surf,
                         enum vt_surface_role_type_t type) {
  if (!surf)
    return false;
  return surf->role.impl && surf->role.impl->type == type;
}

struct vt_buffer_t *vt_surface_get_buffer(const struct vt_surface_t *surf) {
  VT_PROFILE_SCOPE();

  if (!surf)
    return NULL;
  return surf->current_buf_use ? surf->current_buf_use->buf : NULL;
}
