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

struct vt_renderer_t;
struct vt_surface_t;
struct vt_backend_t;
struct vt_output_t;
struct vt_output_layer_state_t;
struct vt_scene_t;
struct vt_dmabuf_feedback_t;

#include <stdbool.h>

#include <pixman.h>
#include <wayland-util.h>

#include "../input/input.h"
#include "../input/wl_seat.h"
#include "../render/dmabuf_attr.h"
#include "../wm/wm.h"

#include "session.h"
#include "util.h"

#include "config.h"

#define BACKEND_DATA(b, type) ((type *)((b)->user_data))

#define VT_ALLOC(c, size)       vt_util_alloc(&(c)->arena, (size))
#define VT_ALLOC_FRAME(c, size) vt_util_alloc(&(c)->frame_arena, (size))

struct log_state_t {
  FILE *stream;
  bool  verbose, quiet;
};

struct wl_state_t {
  struct wl_display    *dsp;
  struct wl_event_loop *evloop;
  struct wl_compositor *compositor;
  const char           *socket_name; // owned by dsp
};

enum vt_backend_platform_t {
  VT_BACKEND_DRM_GBM = 0,
  VT_BACKEND_WAYLAND,
  VT_BACKEND_SURFACELESS,
  VT_BACKEND_X11,
};

struct vt_region_t {
  pixman_region32_t       region;
  struct vt_compositor_t *comp;
};

struct vt_backend_interface_t {
  bool (*init)(struct vt_backend_t *backend);
  bool (*is_dmabuf_importable)(struct vt_backend_t     *backend,
                               struct vt_dmabuf_attr_t *attr,
                               int32_t                  device_fd);
  /* DMA-BUF allocations require an explicit modifier; SHM backends ignore it.
   */
  struct vt_buffer_t *(*allocate_buffer)(struct vt_backend_t *backend,
                                         uint32_t width, uint32_t height,
                                         uint32_t format, uint64_t modifier);

  /* Optional for SHM backends, which keep the default XRGB8888 layout. */
  bool (*get_ideal_format_for_output)(struct vt_backend_t *backend,
                                      struct vt_output_t  *output,
                                      uint32_t *format, uint64_t *modifier);

  bool (*clear_buffer)(struct vt_backend_t *backend, struct vt_buffer_t *buf,
                       uint32_t col);

  bool (*handle_frame)(struct vt_backend_t *backend,
                       struct vt_output_t  *output);
  bool (*prepare_output_frame)(struct vt_backend_t *backend,
                               struct vt_output_t  *output);
  bool (*commit_cursor_only)(struct vt_backend_t *backend,
                             struct vt_output_t  *output);

  bool (*reuse_output_layers)(struct vt_backend_t            *backend,
                              struct vt_output_t             *output,
                              struct vt_output_layer_state_t *layers,
                              size_t                          layer_count);

  bool (*test_output_layers)(struct vt_backend_t            *backend,
                             struct vt_output_t             *output,
                             struct vt_output_layer_state_t *layers,
                             size_t                          layer_count);

  bool (*build_surface_feedback)(struct vt_backend_t         *backend,
                                 struct vt_surface_t         *surface,
                                 struct vt_output_t          *output,
                                 struct vt_dmabuf_feedback_t *feedback);

  bool (*terminate)(struct vt_backend_t *backend);
};

struct vt_backend_t {
  void (*on_output_change)(struct vt_backend_t *backend,
                           struct vt_output_t  *changed);
  void                         *user_data;
  struct vt_backend_interface_t impl;

  struct vt_compositor_t *comp;

  enum vt_backend_platform_t platform;
};

struct vt_presented_surface_t {
  struct wl_list       link;
  struct vt_surface_t *surf;
};

struct vt_output_cursor_size_t {
  uint16_t width, height;
};

struct vt_compositor_t {
  struct vt_arena_t arena, frame_arena;

  struct wl_state_t     wl;
  struct vt_backend_t  *backend;
  struct vt_renderer_t *renderer;
  struct log_state_t    log;

  struct vt_scene_t *scene;

  struct wl_list surfaces;

  struct {
    struct wl_list resources;
    uint64_t       next_id;
    char           generation[VT_RANDOM_TOKEN_SIZE];
  } foreign_toplevel_list;
  struct wl_list          surface_outputs_tracked, surface_outputs_dirty;
  struct wl_event_source *surface_outputs_update;

  struct {
    struct wl_resource *resource;
    uint64_t            epoch;
    bool                active, confirmed;
  } session_lock;

  bool running, suspended;
  bool sent_frame_cbs, any_frame_cb_pending;

  uint32_t    n_virtual_outputs;
  const char *_cmd_line_backend_path;

  struct wl_list outputs;
  struct wl_list output_scale_configs;
  uint32_t       default_output_scale;

  struct vt_session_t       *session;
  struct vt_seat_t          *seat;
  struct vt_input_backend_t *input_backend;

  bool have_proto_dmabuf, have_proto_dmabuf_explicit_sync;

  struct vt_surface_t *root_cursor;

  struct vt_window_manager_t wm;
};

typedef bool (*backend_implement_func_t)(struct vt_compositor_t *comp);
