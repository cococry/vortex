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

#pragma once

#include "../core/buffer.h"
#include "../protocols/linux_dmabuf.h"
#include "../protocols/linux_explicit_sync.h"
#include "../protocols/viewporter.h"
#include "scene.h"
#include <wayland-server.h>
#define VT_MAX_FRAME_CBS 8

#include "core_types.h"
#include <stdint.h>

struct vt_frame_cb_pool {
  struct wl_resource *cbs[VT_MAX_FRAME_CBS];
  uint32_t            n_cbs;
};

struct vt_surface_state_applied_t {
  pixman_region32_t input_region;
  bool              input_region_infinite;

  pixman_region32_t opaque_region;

  int32_t              buffer_transform;
  int32_t              buffer_scale;
  struct vt_viewport_t viewport;

  int32_t width;
  int32_t height;
  bool    tearing_async;

  pixman_region32_t damage;
  uint32_t          alpha_factor;
  uint8_t           content_type;
};

struct vt_surface_state_pending_t {
  bool              input_region_changed;
  pixman_region32_t input_region;
  bool              input_region_infinite;

  bool              opaque_region_changed;
  pixman_region32_t opaque_region;

  bool    buffer_transform_changed;
  int32_t buffer_transform;

  bool                 buffer_scale_changed;
  int32_t              buffer_scale;
  struct vt_viewport_t viewport;

  bool                buffer_attached;
  struct vt_buffer_t *buf;

  pixman_region32_t damage_surface;
  pixman_region32_t damage_buffer;

  bool    offset_set;
  int32_t offset_x;
  int32_t offset_y;

  struct wl_list frame_callbacks;
  struct wl_list release_callbacks;
  struct wl_list presentation_feedbacks;

  uint64_t commit_sec;
  uint32_t commit_nsec;
  bool     commit_timestamp_set;
  bool     fifo_set_barrier, fifo_wait_barrier;
  bool     tearing_async;

  struct vt_buffer_release_t *buffer_release;
  uint32_t                    alpha_factor;
  uint8_t                     content_type;
};

enum vt_surface_type_t {
  VT_SURFACE_TYPE_NORMAL = 0,
  VT_SURFACE_TYPE_CURSOR = 1,
};

struct vt_linux_dmabuf_v1_surface_t;

enum vt_surface_role_type_t {
  VT_SURFACE_ROLE_NONE = 0,

  VT_SURFACE_ROLE_CURSOR,
  VT_SURFACE_ROLE_DRAG_ICON,

  VT_SURFACE_ROLE_SUBSURFACE,

  VT_SURFACE_ROLE_XDG_TOPLEVEL,
  VT_SURFACE_ROLE_XDG_POPUP,

  VT_SURFACE_ROLE_LAYER_SURFACE,
  VT_SURFACE_ROLE_SESSION_LOCK,

  VT_SURFACE_ROLE_XWAYLAND,

  VT_SURFACE_ROLE_VT_BACKGROUND,
  VT_SURFACE_ROLE_VT_SHELL_OUTPUT,
};

struct vt_content_update_t;

struct vt_surface_role_impl_t {
  enum vt_surface_role_type_t type;
  bool                        no_object;

  bool (*validate_commit)(struct vt_surface_t *surface);

  bool (*commit)(struct vt_surface_t *surface, struct vt_content_update_t *cu);
  bool (*apply)(struct vt_surface_t *surface, struct vt_content_update_t *cu);

  void (*mapping_changed)(struct vt_surface_t *surface, bool mapped);
};

struct vt_surface_role_t {
  const struct vt_surface_role_impl_t *impl;
  void                                *data;
};

struct vt_surface_frame_callback_t {
  struct wl_resource *res;
  struct wl_list      link;
};

struct vt_surface_t {
  struct wl_resource     *res;
  struct vt_compositor_t *comp;

  struct vt_surface_role_t role;

  struct wl_resource *viewport;
  struct wl_resource *commit_timer;
  struct wl_resource *tearing_control;
  struct wl_resource *alpha_modifier;
  struct wl_resource *content_type;
  struct {
    struct wl_resource     *res;
    struct wl_event_source *fallback;
    struct wl_list          link;
  } fifo;
  uint32_t committed_buffer_width, committed_buffer_height;

  struct vt_surface_state_pending_t pending;
  struct vt_surface_state_applied_t applied;

  struct vt_buffer_use_t *current_buf_use;

  // frames to stay composited after a late acquire fence
  uint32_t scanout_backoff;

  struct wl_list content_updates;

  struct vt_scene_node_t *scene_node;

  struct wl_list                  addons;
  struct vt_pointer_constraint_t *pointer_constraint;
  struct vt_keyboard_inhibitor_t *shortcuts_inhibitor;

  struct {
    struct vt_linux_dmabuf_v1_surface_state_t        *linux_dmabuf_v1;
    struct vt_linux_explicit_sync_v1_surface_state_t *linux_explicit_sync_v1;
    struct vt_linux_drm_syncobj_v1_surface_state_t   *linux_drm_syncobj_v1;
  } proto_state;

  struct wl_list link;
  struct wl_list output_memberships, outputs_tracked_link, outputs_dirty_link;
  int32_t        preferred_buffer_scale;
  uint32_t       preferred_scale_120;
  struct wl_resource *fractional_scale;

  bool damaged;
  bool mapped;

  struct {
    struct wl_list childs;
    struct wl_list stacking;
  } subsurface;

  struct wl_list frame_callbacks;
  struct wl_list presentation_feedbacks;
};

bool vt_surface_init(struct vt_surface_t *surf);

void vt_surface_set_mapped(struct vt_surface_t *surf, bool mapped);

bool vt_surface_apply_buffer_use(struct vt_surface_t    *surf,
                                 struct vt_buffer_use_t *new_use);

void vt_surface_apply_pending_frame_callbacks(
    struct vt_surface_t *surf, struct vt_surface_state_pending_t *state);

void vt_surface_pending_state_init(struct vt_surface_state_pending_t *state);

void vt_surface_pending_state_defaults(
    struct vt_surface_state_pending_t *state);

void vt_surface_applied_state_init(struct vt_surface_state_applied_t *state);

void vt_surface_applied_state_defaults(
    struct vt_surface_state_applied_t *state);

void vt_surface_pending_state_move(struct vt_surface_state_pending_t *dst,
                                   struct vt_surface_state_pending_t *src);

void vt_surface_pending_state_fini(struct vt_surface_state_pending_t *state);
void vt_surface_applied_state_fini(struct vt_surface_state_applied_t *state);

bool vt_surface_validate_commit(struct vt_surface_t *surf);

bool vt_surface_effectively_synchronized(struct vt_surface_t *surf);

bool vt_surface_effectively_mapped(struct vt_surface_t *surf);

bool vt_surface_emit_content_update(struct vt_surface_t *surf);

struct vt_content_update_t *vt_surface_last_scu(struct vt_surface_t *surf);

void vt_surface_set_pending_buffer_release(struct vt_surface_t        *surf,
                                           struct vt_buffer_release_t *release);

void vt_surface_frame_done(struct vt_surface_t *surf, uint32_t frame_time_msec);

static inline float vt_surface_alpha(const struct vt_surface_t *surf) {
  return surf->applied.alpha_factor * (1.0f / UINT32_MAX);
}

bool vt_surface_has_buffer_mapping(const struct vt_surface_t *surf);

struct vt_box_t;

void vt_surface_buffer_rect(const struct vt_surface_t *surf,
                            const struct vt_box_t *src, double coords[4]);

bool vt_surface_texture_uv(const struct vt_surface_t *surf,
                           const struct vt_box_t *src, float uv[4]);

void vt_surface_source_pixels(const struct vt_surface_t *surf, double *x,
                              double *y, double *width, double *height);

bool vt_surface_set_role(struct vt_surface_t                 *surf,
                         const struct vt_surface_role_impl_t *impl, void *data);

/* A permanent role may outlive its associated object. */
static inline bool vt_surface_role_is_active(const struct vt_surface_t *surf) {
  return surf->role.impl && (surf->role.data || surf->role.impl->no_object);
}

bool vt_surface_has_role(struct vt_surface_t        *surf,
                         enum vt_surface_role_type_t type);

struct vt_buffer_t *vt_surface_get_buffer(const struct vt_surface_t *surf);
