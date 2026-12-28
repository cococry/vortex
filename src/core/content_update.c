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

#include "content_update.h"
#include "profiling.h"
#include "src/core/compositor.h"
#include "src/core/core_types.h"
#include "src/core/surface.h"
#include "src/core/util.h"
#include "src/protocols/commit_timing.h"
#include "src/protocols/fifo.h"
#include "src/protocols/idle_notify.h"
#include "src/protocols/pointer_constraints.h"
#include "src/protocols/presentation.h"
#include "src/protocols/surface_outputs.h"
#include "src/protocols/surface_release.h"
#include "src/protocols/vt_surface.h"
#include "src/protocols/wl_subcompositor.h"
#include "src/render/renderer.h"
#include <wayland-util.h>

#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define _SUBSYS_NAME "CONTENT-UPDATE"

static void
_content_update_dependency_destroy(struct vt_content_update_dependency_t *edge);

static bool _content_update_prepare_buffer(struct vt_content_update_t *cu);

static bool _content_update_is_ready(const struct vt_content_update_t *cu);

static bool _content_update_is_candidate(const struct vt_content_update_t *cu);

static bool
_content_update_prepare_dag_recursive(struct vt_content_update_t *cu);

static bool _content_update_apply_surface_state(struct vt_content_update_t *cu);

static bool _content_update_apply_one(struct vt_content_update_t *cu);

static bool _content_update_apply_dag_recursive(struct vt_content_update_t *cu);

static void _content_update_collect_applied_dag(struct vt_content_update_t *cu,
                                                struct wl_list *list);

static void
_content_update_retire_applied_dag(struct vt_content_update_t *root);

static void
_content_update_collect_dependant_surfaces(struct vt_content_update_t *cu,
                                           struct wl_array            *surfs);

static void _content_update_flush_surface(struct vt_surface_t *surf);

static void _content_update_resume(struct vt_content_update_t *cu);

static void _content_update_dependency_destroy(
    struct vt_content_update_dependency_t *edge) {
  VT_PROFILE_SCOPE();

  if (!edge)
    return;

  wl_list_remove(&edge->dependency_link);
  wl_list_remove(&edge->dependant_link);

  free(edge);
}

static bool _content_update_prepare_buffer(struct vt_content_update_t *cu) {
  VT_PROFILE_SCOPE();
  assert(cu && cu->surf && cu->surf->comp && cu->surf->comp->renderer);

  if (!cu->state.buffer_attached)
    return true;

  /* wl_surface.attach(NULL) */
  if (!cu->buffer_use)
    return true;

  assert(cu->buffer_use->buf);

  /* TODO: For correctness, we should make sure that that this buffer is
   * importable. If the renderer import fails after DAG applying, the atomic
   * apply path would fail, which should not happen. */
  /*
   * if (r->impl.import_buffer &&
      !r->impl.import_buffer(r, cu->buffer_use->buf, &cu->state.damage_surface))
    return false;
    */

  return true;
}

static bool _content_update_is_ready(const struct vt_content_update_t *cu) {
  VT_PROFILE_SCOPE();

  if (!cu)
    return false;

  if (!wl_list_empty(&cu->constraints))
    return false;

  if (cu->state.fifo_wait_barrier && cu->type != VT_CU_SYNC &&
      cu->surf->fifo.fallback)
    return false;

  const struct vt_content_update_dependency_t *edge;

  wl_list_for_each(edge, &cu->dependencies, dependency_link) {
    if (!_content_update_is_ready(edge->dependency))
      return false;
  }

  return true;
}

static bool _content_update_is_candidate(const struct vt_content_update_t *cu) {
  VT_PROFILE_SCOPE();

  if (!cu)
    return false;

  if (cu->type != VT_CU_DESYNC || wl_list_empty(&cu->surf->content_updates))
    return false;

  // anything queued ahead is unapplied (sync, or held by a constraint), and
  // applying past it would show frames out of order
  const struct vt_content_update_t *head =
      wl_container_of(cu->surf->content_updates.next, head, queue_link);
  return head == cu;
}

static bool
_content_update_prepare_dag_recursive(struct vt_content_update_t *cu) {
  VT_PROFILE_SCOPE();

  if (!cu || !cu->surf)
    return false;

  if (cu->prepared)
    return true;

  struct vt_content_update_dependency_t *edge;

  wl_list_for_each(edge, &cu->dependencies, dependency_link) {
    if (!_content_update_prepare_dag_recursive(edge->dependency))
      return false;
  }

  /* If a content update fails any part of preperation, it must not be applied.
   */
  if (!_content_update_prepare_buffer(cu))
    return false;

  cu->prepared = true;

  return true;
}

static bool
_content_update_apply_surface_state(struct vt_content_update_t *cu) {
  VT_PROFILE_SCOPE();
  /* Content update application must assert a valid prepared content update. All
   * failures here must not be permitted. */
  assert(cu && cu->surf);

  struct vt_surface_t               *surf = cu->surf;
  struct vt_surface_state_pending_t *pending = &cu->state;

  if (pending->buffer_attached) {
    bool applied = vt_surface_apply_buffer_use(surf, cu->buffer_use);
    assert(applied);

    if (!applied)
      return false;

    cu->buffer_use = NULL;
  }

  vt_surface_apply_pending_frame_callbacks(surf, pending);

  if (pending->buffer_scale_changed)
    surf->applied.buffer_scale = pending->buffer_scale;

  if (pending->buffer_transform_changed)
    surf->applied.buffer_transform = pending->buffer_transform;

  surf->applied.width = cu->width;
  surf->applied.height = cu->height;
  surf->applied.viewport = pending->viewport;
  surf->applied.alpha_factor = pending->alpha_factor;
  surf->applied.content_type = pending->content_type;
  surf->applied.tearing_async = pending->tearing_async;

  if (pending->input_region_changed) {
    pixman_region32_copy(&surf->applied.input_region, &pending->input_region);

    surf->applied.input_region_infinite = pending->input_region_infinite;
  }

  if (pending->opaque_region_changed) {
    pixman_region32_copy(&surf->applied.opaque_region, &pending->opaque_region);
    vt_proto_idle_notify_visibility_changed(surf->comp->seat);
  }

  /* keep this commit separate from the renderer's accumulated damage */
  struct vt_buffer_t *buf = vt_surface_get_buffer(surf);

  if (buf) {
    /* clip surface-damage to buffer size and convert surface coordinates to
     * buffer coordinates by applying scale and reversing the transform.*/
    pixman_region32_t clipped;
    pixman_region32_init(&clipped);
    pixman_region32_intersect_rect(&clipped, &pending->damage_surface, 0, 0,
                                   surf->applied.width, surf->applied.height);
    int             count;
    pixman_box32_t *rects = pixman_region32_rectangles(&clipped, &count);

    if (count && vt_surface_has_buffer_mapping(surf)) {
      int pad =
          surf->applied.viewport.width || surf->applied.viewport.dst_width;

      for (int i = 0; i < count; i++) {
        struct vt_box_t box = {rects[i].x1, rects[i].y1,
                               rects[i].x2 - rects[i].x1,
                               rects[i].y2 - rects[i].y1};
        double          coords[4];
        vt_surface_buffer_rect(surf, &box, coords);
        int32_t x1 = VT_MAX(0, floor(VT_MIN(coords[0], coords[2])) - pad);
        int32_t y1 = VT_MAX(0, floor(VT_MIN(coords[1], coords[3])) - pad);
        int32_t x2 =
            VT_MIN(buf->width, ceil(VT_MAX(coords[0], coords[2])) + pad);
        int32_t y2 =
            VT_MIN(buf->height, ceil(VT_MAX(coords[1], coords[3])) + pad);
        pixman_region32_union_rect(&pending->damage_buffer,
                                   &pending->damage_buffer, x1, y1, x2 - x1,
                                   y2 - y1);
      }
    } else {
      pixman_region32_union(&pending->damage_buffer, &pending->damage_buffer,
                            &clipped);
    }

    pixman_region32_fini(&clipped);
    pixman_region32_intersect_rect(&pending->damage_buffer,
                                   &pending->damage_buffer, 0, 0, buf->width,
                                   buf->height);
    /* the renderer can still need older pixels, but a shell needs only
     * the damage from this commit to decide whether to wake up */
    pixman_region32_union(&surf->applied.damage, &surf->applied.damage,
                          &pending->damage_buffer);
  } else {
    pixman_region32_clear(&surf->applied.damage);
  }

  return true;
}

static bool _content_update_apply_one(struct vt_content_update_t *cu) {
  VT_PROFILE_SCOPE();
  bool valid_params = cu && cu->surf;
  assert(valid_params);

  if (!valid_params)
    return false;

  struct vt_surface_t *surf = cu->surf;

  cu->viewport_changed = memcmp(&surf->applied.viewport, &cu->state.viewport,
                                sizeof(surf->applied.viewport)) != 0;
  cu->alpha_changed = surf->applied.alpha_factor != cu->state.alpha_factor;
  bool opaque_changed = cu->state.opaque_region_changed &&
                        !pixman_region32_equal(&surf->applied.opaque_region,
                                               &cu->state.opaque_region);
  bool content_type_changed =
      surf->applied.content_type != cu->state.content_type;
  struct vt_box_t old_bounds = {0};
  bool            was_mapped = vt_surface_effectively_mapped(surf);

  if (surf->scene_node)
    old_bounds = *vt_scene_node_get_global_bounds(surf->scene_node);

  bool applied = _content_update_apply_surface_state(cu);
  assert(applied);

  if (!applied)
    return false;

  if (cu->viewport_changed) {
    struct vt_buffer_t *buffer = vt_surface_get_buffer(surf);

    if (buffer)
      pixman_region32_union_rect(&surf->applied.damage, &surf->applied.damage,
                                 0, 0, buffer->width, buffer->height);
  }

  /* xdg window geometry includes subsurfaces at their committed positions */
  vt_subsurface_apply_stacking(cu);

  if (vt_surface_role_is_active(surf) && surf->role.impl->apply) {
    bool role_applied = surf->role.impl->apply(surf, cu);
    assert(role_applied);

    if (!role_applied)
      return false;
  }

  vt_proto_presentation_discard(&surf->presentation_feedbacks);
  wl_list_insert_list(&surf->presentation_feedbacks,
                      &cu->state.presentation_feedbacks);
  wl_list_init(&cu->state.presentation_feedbacks);

  vt_scene_node_mark_geometry_dirty(surf->scene_node);

  vt_surface_set_mapped(surf, surf->current_buf_use != NULL);

  if (surf->pointer_constraint)
    vt_proto_pointer_constraints_apply(cu);

  if (surf->proto_state.linux_dmabuf_v1)
    vt_proto_linux_dmabuf_v1_update_surface_feedback(surf);

  if (surf->scene_node && !vt_surface_has_role(surf, VT_SURFACE_ROLE_CURSOR) &&
      !vt_surface_has_role(surf, VT_SURFACE_ROLE_VT_SHELL_OUTPUT)) {
    struct vt_box_t bounds = *vt_scene_node_get_global_bounds(surf->scene_node);
    bool            mapped = vt_surface_effectively_mapped(surf);
    bool geometry_changed = memcmp(&old_bounds, &bounds, sizeof(bounds)) != 0;

    if (geometry_changed)
      vt_proto_surface_outputs_schedule(surf);

    if (geometry_changed || cu->viewport_changed ||
        cu->state.buffer_transform_changed || cu->state.buffer_scale_changed ||
        cu->alpha_changed || opaque_changed)
      vt_scene_invalidate_visibility(surf->comp);

    if (was_mapped != mapped || geometry_changed || cu->viewport_changed ||
        cu->state.buffer_transform_changed || cu->state.buffer_scale_changed) {
      if (was_mapped)
        vt_scene_damage_box(surf->comp, &old_bounds);

      if (mapped)
        vt_scene_node_damage_whole(surf->comp, surf->scene_node);
    } else if (mapped) {
      if (cu->alpha_changed || opaque_changed) {
        pixman_region32_t damage;
        pixman_region32_init_rect(&damage, 0, 0, bounds.width, bounds.height);
        vt_scene_node_damage_region(surf->comp, surf->scene_node, &damage);
        pixman_region32_fini(&damage);
      } else {
        vt_scene_node_damage_buffer(surf->comp, surf->scene_node,
                                    &cu->state.damage_buffer);
      }
    }
    /* A callback-only commit still needs presentation pacing, without
     * inventing pixel damage on unrelated outputs. */

    if (mapped && !pixman_region32_not_empty(&surf->applied.damage) &&
        (content_type_changed || !wl_list_empty(&surf->frame_callbacks))) {
      struct vt_output_t *output =
          vt_scene_node_primary_output(surf->comp, surf->scene_node);

      if (output && !output->shell_surface &&
          !vt_scene_surface_occluded_on_output(surf, output))
        vt_comp_schedule_repaint(surf->comp, output);
    }
  }

  if (!wl_list_empty(&surf->comp->wm.streams)) {
    bool pixels = cu->state.buffer_attached || cu->viewport_changed ||
                  opaque_changed || cu->state.buffer_transform_changed ||
                  cu->state.buffer_scale_changed || cu->alpha_changed ||
                  pixman_region32_not_empty(&cu->state.damage_surface) ||
                  pixman_region32_not_empty(&cu->state.damage_buffer);
    bool refresh =
        !was_mapped || !wl_list_empty(&surf->subsurface.stacking) ||
        !surf->scene_node ||
        memcmp(&old_bounds, vt_scene_node_get_global_bounds(surf->scene_node),
               sizeof(old_bounds)) != 0;

    if (pixels || refresh || !wl_list_empty(&surf->frame_callbacks))
      vt_proto_vt_surface_update(surf, pixels, refresh,
                                 &cu->state.damage_buffer);
  }

  if (cu->state.fifo_set_barrier)
    vt_proto_fifo_apply(surf);

  if (!wl_list_empty(&surf->presentation_feedbacks)) {
    if (!vt_surface_effectively_mapped(surf)) {
      vt_proto_presentation_discard(&surf->presentation_feedbacks);
    } else if (!pixman_region32_not_empty(&surf->applied.damage)) {
      if (vt_surface_has_role(surf, VT_SURFACE_ROLE_CURSOR)) {
        struct vt_seat_t *seat = surf->comp->seat;

        if (seat && seat->cursor_box_valid &&
            seat->cursor_output_surface == surf)
          vt_scene_damage_box(surf->comp, &seat->cursor_box);
      } else {
        struct vt_output_t *output =
            vt_scene_node_primary_output(surf->comp, surf->scene_node);

        if (output && !output->shell_surface &&
            !vt_scene_surface_occluded_on_output(surf, output)) {
          const struct vt_box_t *box =
              vt_scene_node_get_global_bounds(surf->scene_node);
          int32_t x = VT_MAX(box->x, output->x) - output->x;
          int32_t y = VT_MAX(box->y, output->y) - output->y;
          vt_output_damage_logical(output, (struct vt_box_t){x, y, 1, 1});
          vt_comp_schedule_repaint(surf->comp, output);
        }
      }
    }
  }

  return true;
}

static bool
_content_update_apply_dag_recursive(struct vt_content_update_t *cu) {
  VT_PROFILE_SCOPE();
  bool valid_params = cu != NULL;
  assert(valid_params);

  if (!valid_params)
    return false;

  if (cu->applied)
    return true;

  struct vt_content_update_dependency_t *edge;

  wl_list_for_each(edge, &cu->dependencies, dependency_link) {
    if (!_content_update_apply_dag_recursive(edge->dependency))
      return false;
  }

  bool applied = _content_update_apply_one(cu);
  assert(applied);

  if (!applied)
    return false;

  cu->applied = true;

  return true;
}

static void _content_update_collect_applied_dag(struct vt_content_update_t *cu,
                                                struct wl_list *list) {
  VT_PROFILE_SCOPE();

  if (!cu || !cu->applied)
    return;

  if (!wl_list_empty(&cu->retire_link))
    return;

  wl_list_insert(list, &cu->retire_link);

  struct vt_content_update_dependency_t *edge;

  wl_list_for_each(edge, &cu->dependencies, dependency_link) {
    _content_update_collect_applied_dag(edge->dependency, list);
  }
}

static void
_content_update_retire_applied_dag(struct vt_content_update_t *root) {
  VT_PROFILE_SCOPE();
  struct wl_list applied;
  wl_list_init(&applied);
  _content_update_collect_applied_dag(root, &applied);

  struct vt_content_update_t *retired, *tmp;

  wl_list_for_each_safe(retired, tmp, &applied, retire_link) {
    wl_list_remove(&retired->retire_link);
    wl_list_init(&retired->retire_link);

    vt_content_update_destroy(retired);
  }
}

static void
_content_update_collect_dependant_surfaces(struct vt_content_update_t *cu,
                                           struct wl_array            *surfs) {
  VT_PROFILE_SCOPE();
  struct vt_content_update_dependency_t *edge;

  wl_list_for_each(edge, &cu->dependants, dependant_link) {
    struct vt_surface_t **slot = wl_array_add(surfs, sizeof(*slot));

    if (slot)
      *slot = edge->cu->surf;
    _content_update_collect_dependant_surfaces(edge->cu, surfs);
  }
}

// applies queue heads in order until one is not ready yet
static void _content_update_flush_surface(struct vt_surface_t *surf) {
  VT_PROFILE_SCOPE();

  while (!wl_list_empty(&surf->content_updates)) {
    struct vt_content_update_t *head =
        wl_container_of(surf->content_updates.next, head, queue_link);
    uintptr_t before = (uintptr_t)surf->content_updates.next;

    if (!vt_content_update_apply_dag(head) ||
        (uintptr_t)surf->content_updates.next == before)
      return;
  }
}

static void _content_update_resume(struct vt_content_update_t *cu) {
  // applying retires updates, so gather the affected surfaces up front
  struct wl_array surfs;
  wl_array_init(&surfs);
  struct vt_surface_t **slot = wl_array_add(&surfs, sizeof(*slot));

  if (slot)
    *slot = cu->surf;
  _content_update_collect_dependant_surfaces(cu, &surfs);

  wl_array_for_each(slot, &surfs) { _content_update_flush_surface(*slot); }

  wl_array_release(&surfs);
}

struct vt_content_update_t *
vt_content_update_create(struct vt_surface_t               *surf,
                         struct vt_surface_state_pending_t *state,
                         enum vt_content_update_type_t      type) {
  VT_PROFILE_SCOPE();

  if (!surf || !state || !surf->comp)
    return NULL;

  struct vt_content_update_t *update = calloc(1, sizeof(*update));

  if (!update) {
    return NULL;
  }

  update->surf = surf;
  update->type = type;

  VT_TRACE(surf->comp->log,
           "Creating content update for surface %p with pending buffer=%p, "
           "buffer_release=%p, buffer_attached=%s",
           (void *)surf, (void *)state->buf, (void *)state->buffer_release,
           state->buffer_attached ? "true" : "false");

  vt_surface_pending_state_move(&update->state, state);

  update->acquire_fence_fd = -1;

  wl_list_init(&update->constraints);
  wl_list_init(&update->dependencies);
  wl_list_init(&update->dependants);
  wl_list_init(&update->queue_link);
  wl_list_init(&update->retire_link);

  return update;
}

bool vt_content_update_finish_create(struct vt_content_update_t *cu) {
  VT_PROFILE_SCOPE();
  assert(cu && cu->surf && cu->surf->comp && cu->surf->comp->renderer);

  struct vt_renderer_t *r = cu->surf->comp->renderer;

  if (cu->state.commit_timestamp_set && !vt_proto_commit_timing_constrain(cu)) {
    wl_resource_post_no_memory(cu->surf->res);
    return false;
  }

  if (cu->surf->pointer_constraint && !vt_proto_pointer_constraints_commit(cu))
    return false;

  if (cu->state.buffer_attached && cu->state.buf) {
    if (!vt_proto_surface_release_prepare(cu))
      return false;

    /* Transfers ownership of a potentially pending acquire_fence_fd to the
     * buffer use */
    cu->buffer_use = vt_buffer_use_create_take(
        cu->surf->comp, r, &cu->state.buf, &cu->state.buffer_release,
        &cu->acquire_fence_fd);

    if (!cu->buffer_use)
      return false;

    cu->buffer_use->acquire_source = cu->acquire_source;
    cu->acquire_source = NULL;
  }

  VT_TRACE(cu->surf->comp->log,
           "Finished creating content update cu=%p for "
           "surface=%p with "
           "buffer use=%p",
           (void *)cu, (void *)cu->surf, (void *)cu->buffer_use);

  return true;
}

void vt_content_update_destroy(struct vt_content_update_t *cu) {
  VT_PROFILE_SCOPE();

  if (!cu)
    return;

  if (cu->pointer_constraint)
    vt_proto_pointer_constraints_discard(cu);

  struct vt_content_update_dependency_t *it, *tmp;

  wl_list_for_each_safe(it, tmp, &cu->dependencies, dependency_link) {
    _content_update_dependency_destroy(it);
  }

  wl_list_for_each_safe(it, tmp, &cu->dependants, dependant_link) {
    _content_update_dependency_destroy(it);
  }

  struct vt_content_update_constraint_t *c, *c_tmp;

  wl_list_for_each_safe(c, c_tmp, &cu->constraints, link) {
    wl_list_remove(&c->link);
    wl_list_init(&c->link);
    c->destroy(c);
  }

  vt_surface_pending_state_fini(&cu->state);

  if (cu->queued) {
    wl_list_remove(&cu->queue_link);
  }

  if (cu->acquire_fence_fd >= 0) {
    close(cu->acquire_fence_fd);
    cu->acquire_fence_fd = -1;
  }

  if (cu->acquire_source)
    cu->acquire_source->destroy(cu->acquire_source);

  if (cu->buffer_use)
    vt_buffer_use_unref(&cu->buffer_use);

  free(cu->subsurface_stack);
  free(cu);
}

bool vt_content_update_add_dependency(struct vt_content_update_t *cu,
                                      struct vt_content_update_t *dependency) {
  VT_PROFILE_SCOPE();

  if (!cu || !dependency || cu == dependency ||
      vt_content_update_reaches(dependency, cu))
    return false;

  struct vt_content_update_dependency_t *edge = calloc(1, sizeof(*edge));

  if (!edge) {
    return false;
  }

  edge->cu = cu;
  edge->dependency = dependency;

  wl_list_insert(&cu->dependencies, &edge->dependency_link);
  wl_list_insert(&dependency->dependants, &edge->dependant_link);

  return true;
}

bool vt_content_update_apply_dag(struct vt_content_update_t *root) {
  VT_PROFILE_SCOPE();

  if (!root || !root->surf || !root->surf->comp)
    return false;

  struct vt_compositor_t *comp = root->surf->comp;

  VT_TRACE(comp->log, "Content update apply DAG: root=%p type=%d", (void *)root,
           root->type);

  if (!_content_update_is_candidate(root)) {
    VT_TRACE(comp->log, "Content update apply DAG: root=%p NOT CANDIDATE",
             (void *)root);
    return true;
  }

  VT_TRACE(comp->log, "Content update apply DAG: root=%p is candidate",
           (void *)root);

  if (!_content_update_is_ready(root)) {
    VT_TRACE(comp->log, "Content update apply DAG: root=%p not ready",
             (void *)root);
    return true;
  }

  VT_TRACE(comp->log, "Content update DAG root=%p is ready", (void *)root);

  if (!_content_update_prepare_dag_recursive(root)) {
    VT_WARN(comp->log, "Content update apply DAG: root=%p prepare failed",
            (void *)root);
    return true;
  }

  VT_TRACE(comp->log, "Content update DAG: root=%p prepared", (void *)root);

  if (!_content_update_apply_dag_recursive(root)) {
    log_fatal(comp->log,
              "Content update DAG: root=%p apply failed with valid prepare",
              (void *)root);
    return false;
  }

  VT_TRACE(comp->log, "Content update apply DAG: root=%p applied, retiring",
           (void *)root);

  vt_window_manager_repick_pointer(&comp->wm);

  _content_update_retire_applied_dag(root);

  return true;
}

bool vt_content_update_waits(const struct vt_content_update_t *cu) {
  VT_PROFILE_SCOPE();
  assert(cu && cu->surf);

  const struct vt_content_update_t *it;

  wl_list_for_each(it, &cu->surf->content_updates, queue_link) {
    if (!_content_update_is_ready(it))
      return true;

    if (it == cu)
      break;
  }
  return false;
}

void vt_content_update_add_constraint(
    struct vt_content_update_t *cu, struct vt_content_update_constraint_t *c) {
  VT_PROFILE_SCOPE();
  assert(cu && c && c->destroy);
  wl_list_insert(&cu->constraints, &c->link);
}

void vt_content_update_resolve_constraint(
    struct vt_content_update_t *cu, struct vt_content_update_constraint_t *c) {
  VT_PROFILE_SCOPE();
  assert(cu && c);

  wl_list_remove(&c->link);
  wl_list_init(&c->link);
  _content_update_resume(cu);
}

void vt_content_update_resume_surface(struct vt_surface_t *surf) {
  if (wl_list_empty(&surf->content_updates))
    return;

  struct vt_content_update_t *head =
      wl_container_of(surf->content_updates.next, head, queue_link);
  _content_update_resume(head);
}

bool vt_content_update_reaches(struct vt_content_update_t *from,
                               struct vt_content_update_t *target) {
  VT_PROFILE_SCOPE();

  if (!from || !target)
    return false;

  if (from == target)
    return true;

  struct vt_content_update_dependency_t *it;

  wl_list_for_each(it, &from->dependencies, dependency_link) {
    if (vt_content_update_reaches(it->dependency, target))
      return true;
  }

  return false;
}
