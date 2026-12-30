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

#include "core/buffer.h"
#include "core/core_types.h"
#include "core/output.h"
#include "core/scene.h"
#include "core/session.h"
#include "props.h"
#include <gbm.h>
#include <libliftoff.h>
#include <wayland-server-core.h>
#include <wayland-util.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

struct vt_drm_backend_master_state_t;
struct vt_drm_backend_state_t;
struct vt_drm_output_state_t;

struct vt_drm_fb_layout_t {
  uint64_t modifier;
  uint32_t width, height, format, num_planes;
  uint32_t strides[4], offsets[4];
};

struct vt_drm_framebuffer_t {
  uint32_t                  id;
  struct vt_drm_fb_layout_t layout;

  struct vt_buffer_t *buf;

  /* The buffer attachment or GBM BO owns the KMS resources. */
  bool cached;

  struct gbm_bo      *_gbm_bo;
  struct gbm_surface *_gbm_surface;
};

struct vt_drm_plane_t {
  uint32_t id, type;
  uint32_t id_crtc_init;
  uint32_t possible_crtcs;

  uint32_t props[VT_DRM_PLANE__COUNT];

  struct wl_array formats;

  struct vt_output_cursor_size_t *cursor_sizes;
  size_t                          n_cursor_sizes;

  struct liftoff_plane *liftoff_plane;
  struct vt_drm_crtc_t *liftoff_crtc;
};

struct vt_drm_crtc_t {
  uint32_t id;
  uint32_t index;

  uint32_t props[VT_DRM_CRTC__COUNT];

  struct vt_drm_plane_t *plane_cursor;
  struct vt_drm_plane_t *plane_primary;

  /* per CRTC: liftoff writes every plane of its device into each request,
   * a shared device would drag other CRTCs into per-output commits */
  struct liftoff_device *liftoff_dev;

  bool in_use;
};

enum {
  VT_DRM_CAP_ATOMIC_MODESET = 0,
  VT_DRM_CAP_ADDFB2_MODIFIERS,
  VT_DRM_CAP_MONOTONIC_TIMESTAMP,
  VT_DRM_CAP_TEARING_PAGE_FLIPS,
  VT_DRM_CAP__COUNT,
};

enum vt_drm_layer_role_t {
  VT_DRM_LAYER_DIRECT,

  VT_DRM_LAYER_COMPOSITED,

  VT_DRM_LAYER_COMPOSITED_SCENE,
};

/* allocation decisions; frame resources belong to vt_drm_layer_state_t. */
struct vt_drm_layer_plan_t {
  struct vt_box_t           src, dst;
  struct liftoff_layer     *liftoff_layer;
  enum vt_drm_layer_role_t  role;
  bool                      is_background;
  bool                      composition_above, composition_below;
  struct vt_drm_fb_layout_t fb_layout;
};

struct vt_drm_layer_state_t {
  struct vt_drm_framebuffer_t       fb;
  bool                              has_fb;
  bool                              retired;
  bool                              position_changed;
  size_t                            plan_index;
  struct vt_output_render_buffer_t *pool_buffer;

  struct vt_box_t src;
  struct vt_box_t dst;

  int acquire_fence_fd;

  uint64_t zpos;

  struct vt_surface_t    *surface;
  struct vt_buffer_use_t *use;

  bool is_background;

  enum vt_drm_layer_role_t role;
  struct liftoff_layer    *liftoff_layer;
};

struct vt_drm_kms_commit_t {
  struct vt_drm_output_state_t *output;

  struct wl_array layers;

  bool active;
  bool modeset;
  bool test_only, cursor_only;
  bool async;
  bool event_pending;
  bool used_plane_plan, plane_plan_rejected;

  int      out_fence_fd;
  uint32_t content_type;
  bool     content_type_set;

  bool                          cursor_submitted;
  struct vt_drm_cursor_image_t *cursor_image;
  int32_t                       cursor_x;
  int32_t                       cursor_y;
  bool                          cursor_visible;
};

struct vt_drm_kms_impl_t {
  const char *name;
  bool        atomic;

  bool (*commit)(struct vt_drm_backend_state_t *drm,
                 struct vt_drm_kms_commit_t    *commit);

  bool (*disable)(struct vt_drm_backend_state_t *drm,
                  struct vt_drm_output_state_t  *output);
};

struct vt_drm_backend_state_t {
  int                drm_fd, render_fd;
  drmEventContext    evctx;
  struct gbm_device *gbm_dev;

  struct wl_list outputs;
  struct wl_list framebuffer_attachments;

  struct vt_compositor_t *comp;
  struct gbm_device      *native_handle;

  struct wl_list link;

  struct vt_backend_t *backend;

  struct vt_drm_backend_state_t *main_drm;

  struct vt_device_t *dev;

  struct wl_event_source *event_source;

  const struct vt_drm_kms_impl_t *impl;

  uint64_t cursor_w, cursor_h;

  struct wl_array crtcs;
  struct wl_array planes;

  bool caps[VT_DRM_CAP__COUNT];

  // VT_DRM_NO_DIRECT_SCANOUT: composite every surface
  bool no_direct_scanout;
  bool no_layer_plan_cache;

  struct wl_array sampling_formats;

  drmModeRes *res;
};

struct vt_drm_backend_master_state_t {
  struct wl_list          backends;
  int32_t                 vt_fd;
  struct vt_compositor_t *comp;

  struct wl_listener session_terminate_listener, seat_disable_listener,
      seat_enable_listener, drm_change_listener;

  struct vt_drm_backend_state_t *main_drm;
  uint32_t                       n_drm;
};

struct vt_drm_cursor_image_t {
  struct vt_drm_backend_state_t *drm;

  struct vt_drm_framebuffer_t fb;
  bool                        has_fb;

  struct gbm_bo *bo;

  struct vt_buffer_use_t *use;

  uint32_t width;
  uint32_t height;

  uint32_t refcount;
};

struct vt_drm_cursor_state_t {
  struct vt_drm_cursor_image_t *image;

  int32_t x;
  int32_t y;

  bool visible;
};

struct vt_drm_layer_plan_output_t {
  struct vt_box_t                   geometry;
  uint32_t                          format, refresh, transform;
  int32_t                           scale;
  enum vt_cursor_mode_t             cursor_mode;
  bool                              no_direct_scanout;
  struct vt_output_render_buffer_t *render_buffers;
  unsigned                          n_render_buffers;
  struct vt_drm_crtc_t             *crtc;
  drmModeModeInfo                   mode;
};

/* One entry per layer slot; no borrowed surface or buffer pointers. */
struct vt_drm_scanout_eligibility_t {
  uint32_t format;
  uint64_t modifier;
  bool     valid, has_dmabuf, eligible;
};

struct vt_drm_output_state_t {
  struct vt_output_t            *base;
  struct vt_drm_backend_state_t *drm_backend;
  struct vt_drm_crtc_t          *crtc;

  struct wl_array current_layers;
  struct wl_array pending_layers;
  struct wl_array frame_layers;
  /* Framebuffer candidates in back-to-front order. Liftoff pointers are
   * borrowed. */
  struct wl_array layer_plan;
  /* Renderer/plane intersection shared by feedback and layer testing. */
  struct wl_array                   scanout_formats;
  struct wl_array                   scanout_eligibility;
  struct vt_drm_crtc_t             *scanout_formats_crtc;
  bool                              scanout_formats_valid;
  uint64_t                          tested_layer_plan_generation;
  bool                              layer_plan_valid, layer_plan_retry;
  bool                              layer_plan_reused;
  bool                              force_composition;
  struct vt_drm_layer_plan_output_t layer_plan_output;
  drmModeAtomicReq                 *layer_plan_req;
  struct vt_drm_fb_layout_t         layer_plan_composition_layout;
  uint32_t                          layer_plan_req_flags;

  bool current_valid;
  bool pending_valid;

  int                     pending_out_fence_fd;
  struct wl_event_source *flip_probe_timer;
  uint32_t                flip_probe_start_ms;
  int                     flip_probe_writer_fd;

  bool     needs_modeset;
  bool     flip_inflight;
  bool     presentation_vsync;
  uint64_t presentation_sequence;

  // kernel flip timestamps, summarized at teardown
  struct {
    uint64_t last_us, worst_us;
    uint64_t frames, missed;
    uint64_t direct_layers, direct_fenced, mixed_frames;
    bool     busy;
  } frame_stats;
  bool modeset_bootstrapped;
  bool renderable_setup;

  /* The two private session lock slots are allocated on demand. */
  struct vt_output_render_buffer_t render_buffers[VT_OUTPUT_POOL_SIZE + 2];
  struct gbm_bo                   *render_bos[VT_OUTPUT_POOL_SIZE + 2];
  struct vt_drm_framebuffer_t      render_fbs[VT_OUTPUT_POOL_SIZE + 2];
  unsigned                         render_next;
  bool                             connector_seen;

  struct gbm_surface *gbm_surf;

  drmModeModeInfo mode;
  uint32_t        conn_id;
  uint32_t        conn_props[VT_DRM_CONNECTOR__COUNT];
  uint32_t        content_type;
  bool            content_type_unsupported;

  struct liftoff_output      *liftoff_output;
  struct liftoff_layer       *liftoff_composition_layer;
  struct vt_drm_framebuffer_t composition_test_fb;
  struct wl_array             liftoff_layers;

  bool needs_compositing;

  /* cursor->image is currently displayed */
  struct vt_drm_cursor_state_t cursor;
  /* kms_cursor_image is currently scanned out */
  struct vt_drm_cursor_image_t *kms_cursor_image;
  /* pending_cursor_image is currently pending */
  struct vt_drm_cursor_image_t *pending_cursor_image;
  bool                          have_pending_cursor_image;
};
