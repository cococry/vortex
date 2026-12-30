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

#include "buffer.h"
#include "protocols/vt_background.h"
#include "render/dmabuf_attr.h"
#include "scene.h"
#include "util.h"
#include <pixman.h>
#include <stdbool.h>

#define VT_OUTPUT_MAX_DAMAGE_RECTS 64
#define VT_OUTPUT_POOL_SIZE        3

struct vt_buffer_use_t;
struct vt_backend_t;
struct vt_surface_t;
struct vt_output_t;

enum vt_cursor_mode_t {
  VT_CURSOR_MODE_SOFTWARE,
  VT_CURSOR_MODE_HARDWARE,
};

struct vt_output_render_buffer_t {
  /* we borrow the backend's fds for the lifetime of the output targets. */
  struct vt_dmabuf_attr_t attr;
  /* we own this fd until reuse or teardown, with -1 for completed rendering. */
  int render_fence_fd;
  /* we reserve busy buffers through scanout and mark submitted renders ready.
   */
  bool busy, ready;

  /* The wl_buffer can outlive the output, and vice versa. */
  struct vt_output_t                 *output;
  struct vt_linux_dmabuf_v1_buffer_t *shell;
  /* Only a lent slot is writable by the shell. A change of writer
   * invalidates the previous renderer's damage history for this slot. */
  bool single_fd, lent, shell_drawn;

  uint32_t render_handle;
  void (*unregister)(struct vt_renderer_t             *r,
                     struct vt_output_render_buffer_t *buffer);
};

struct vt_output_implementation_t {
  struct vt_output_render_buffer_t *(*acquire_render_buffer)(
      struct vt_output_t *output, bool shell);
  void (*retire_render_buffers)(struct vt_output_t *output);
  void (*repaint_failed)(struct vt_output_t *output);
  bool (*update_cursor_image)(struct vt_output_t     *output,
                              struct vt_buffer_use_t *use);
  void (*move_cursor)(struct vt_output_t *output, int32_t x, int32_t y);
};

enum vt_output_mode_aspect_ratio_t {
  VT_MODE_PIC_AR_NONE = 0,    /* DRM_MODE_PICTURE_ASPECT_NONE */
  VT_MODE_PIC_AR_4_3 = 1,     /* DRM_MODE_PICTURE_ASPECT_4_3 */
  VT_MODE_PIC_AR_16_9 = 2,    /* DRM_MODE_PICTURE_ASPECT_16_9 */
  VT_MODE_PIC_AR_64_27 = 3,   /* DRM_MODE_PICTURE_ASPECT_64_27 */
  VT_MODE_PIC_AR_256_135 = 4, /* DRM_MODE_PICTURE_ASPECT_256_135*/
};

struct vt_output_mode_t {
  uint32_t flags;
  /** Picture aspect ratio.*/
  enum vt_output_mode_aspect_ratio_t aspect_ratio;
  int32_t                            width;   /**< Width in pixels. */
  int32_t                            height;  /**< Height in pixels. */
  uint32_t                           refresh; /**< Refresh rate in mHz. */
  struct wl_list                     link;
};

struct vt_session_lock_surface_t;
struct vt_scene_occlusion_t;
struct vt_output_layer_state_t;

struct vt_output_t {
  struct vt_output_implementation_t *impl;
  struct vt_shell_output_t          *shell_output;
  struct vt_surface_t               *shell_surface;

  struct wl_list                    presented_surfaces;
  struct wl_list                    presentation_feedbacks;
  uint32_t                          presentation_refresh_ns;
  bool                              presentation_fixed_rate;
  struct wl_list                    fifo_pending, fifo_inflight;
  struct vt_session_lock_surface_t *lock_surface;
  uint64_t                          lock_submitted_epoch, lock_presented_epoch;
  struct wl_list                    link_local, link_global;
  struct vt_backend_t              *backend;
  void                             *native_window;
  void                             *render_surface;

  struct vt_output_render_buffer_t *render_buffers, *render_buffer;
  uint32_t                          n_render_buffers;

  uint32_t width, height;
  int32_t  logical_width, logical_height;
  int32_t  x, y;
  uint32_t scale_120;
  double   pixels_per_logical_x, pixels_per_logical_y;
  float    refresh_rate;
  uint32_t format, id;

  bool needs_repaint;
  /* a swapped buffer, or an external image ready for scanout */
  bool frame_rendered;
  bool cursor_dirty;
  bool resize_pending;

  void *user_data, *user_data_render;

  struct wl_event_source *commit_source;

  pixman_region32_t            damage;
  struct vt_scene_occlusion_t *scene_occlusion;
  size_t                       scene_occlusion_count, scene_occlusion_capacity;
  struct vt_output_layer_state_t *scene_layers;
  size_t                          scene_layer_count, scene_layer_capacity;
  bool                            scene_cache_valid;

  bool     had_scanout_layers;
  uint64_t layer_plan_generation;

  struct {
    struct wl_global *global;
    struct wl_list    resources;
    struct wl_list    xdg_outputs;
    struct wl_list    surface_memberships;
  } proto;

  uint32_t transform;
  int32_t  native_scale;
  int32_t  current_scale;
  int32_t  original_scale;

  struct {
    int32_t mm_width;
    int32_t mm_height;

    // WL_OUTPUT_TRANSFORM
    uint32_t transform;

    char *make;
    char *model;
    char *name;

    char    *serial_number;
    uint32_t subpixel;

    struct wl_list modes;
  } physical;

  enum vt_cursor_mode_t cursor_mode;

  struct {
    struct vt_scene_node_t *node;
    struct vt_buffer_use_t *use_fallback;

    struct vt_background_t *owner;
  } background;
};

enum vt_output_layer_type_t {
  VT_OUTPUT_LAYER_SURFACE = 0,
  VT_OUTPUT_LAYER_BUFFER,
};

struct vt_output_layer_state_t {
  struct vt_surface_t    *surface;
  struct vt_buffer_use_t *use;
  /* The scene cache resolves this borrowed slot when preparing a frame. */
  struct vt_buffer_use_t    **use_source;
  enum vt_output_layer_type_t type;

  struct vt_box_t src;
  struct vt_box_t dst;

  bool accepted, prepare_failed;
};

struct vt_output_t *vt_output_init(struct vt_backend_t               *backend,
                                   struct vt_output_implementation_t *impl);

void vt_output_fini(struct vt_output_t *output);

bool vt_output_configure_scale(struct vt_compositor_t *comp, const char *value);

void vt_output_set_dimensions(struct vt_output_t *output, uint32_t width,
                              uint32_t height);

struct vt_box_t vt_output_to_pixels(const struct vt_output_t *output,
                                    struct vt_box_t           box);
struct vt_box_t vt_output_damage_to_pixels(const struct vt_output_t *output,
                                           struct vt_box_t           box);

void vt_output_damage_logical(struct vt_output_t *output, struct vt_box_t box);

bool vt_output_init_geom(struct vt_output_t *output, uint32_t width,
                         uint32_t height);

bool vt_output_track_presented_surface(struct vt_output_t  *output,
                                       struct vt_surface_t *surface);

/* retains use; providing a NULL use restores the compositor-owned fallback. */
void vt_output_set_background(struct vt_output_t     *output,
                              struct vt_buffer_use_t *use);

bool vt_output_resize_background(struct vt_output_t *output);

void vt_output_damage_whole(struct vt_output_t *output);

bool vt_output_damage_intersects(const struct vt_output_t *output,
                                 const struct vt_box_t    *box);

void vt_output_invalidate_layer_plan(struct vt_output_t *output);
