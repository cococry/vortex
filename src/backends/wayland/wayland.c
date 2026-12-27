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

#define _GNU_SOURCE

#include "src/core/profiling.h"
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <wayland-util.h>

#include "../../core/compositor.h"
#include "../../core/output.h"
#include "../../core/util.h"
#include "../../protocols/linux_dmabuf.h"
#include "../../protocols/linux_explicit_sync.h"
#include "../../protocols/wl_output.h"
#include "../../protocols/wl_shm.h"
#include "../../render/drm_format.h"
#include "../../render/renderer.h"
#include "xdg-shell-client-protocol.h"

#include "../../core/buffer.h"
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <limits.h>
#include <string.h>

#define _WL_DEFAULT_OUTPUT_WIDTH  1280
#define _WL_DEFAULT_OUTPUT_HEIGHT 720

#define _SUBSYS_NAME "WL"

struct vt_wl_buffer_attachment_t {
  void    *pixels;
  size_t   capacity;
  uint32_t format;
  uint32_t clear_pixel;
  bool     solid;
};

typedef struct {
  bool                    nested;
  struct wl_display      *parent_display;
  struct wl_compositor   *parent_compositor;
  struct xdg_wm_base     *parent_xdg_wm_base;
  struct wl_seat         *parent_seat;
  struct wl_event_source *parent_event_source;
  struct vt_compositor_t *comp;
} wayland_backend_state_t;

typedef struct {
  struct wl_surface      *parent_surface;
  struct xdg_surface     *parent_xdg_surface;
  struct xdg_toplevel    *parent_xdg_toplevel;
  struct wl_callback     *parent_frame_cb;
  struct wl_event_source *frame_timer;
  bool                    frame_pending, frame_timer_pending;
  int32_t                 pending_width, pending_height;
} wayland_output_state_t;

typedef struct {
  wayland_backend_state_t *backend;
  struct wl_list           link;

  struct wl_output *global;
  uint32_t          id;

  struct {
    char    *make;
    char    *model;
    int32_t  width, height;
    uint32_t subpixel;

    struct wl_list modes;
  } physical;

  struct wl_callback *sync_cb;

  int32_t  x, y;
  uint32_t transform;
  uint32_t scale;

  struct vt_output_mode_t *preferred_mode;
  struct vt_output_mode_t *current_mode;
} parent_physical_output_t;

#define _vt_fourcc_code(a, b, c, d)                                            \
  ((__u32)(a) | ((__u32)(b) << 8) | ((__u32)(c) << 16) | ((__u32)(d) << 24))
#define _VT_DRM_FORMAT_ARGB8888                                                \
  _vt_fourcc_code('A', 'R', '2', '4') /* [31:0] A:R:G:B 8:8:8:8 little endian  \
                                       */
#define _VT_DRM_FORMAT_XRGB8888                                                \
  _vt_fourcc_code('X', 'R', '2', '4') /* [31:0] A:R:G:B 8:8:8:8 little endian  \
                                       */

static bool _wl_set_fake_output_mode(struct vt_output_t *output, int32_t width,
                                     int32_t height, int32_t refresh);

static void output_sync_callback(void *data, struct wl_callback *callback,
                                 uint32_t unused);

static void _wl_register_output(struct wl_registry      *reg,
                                wayland_backend_state_t *backend, uint32_t id);

static void _wl_parent_registry_add(void *data, struct wl_registry *reg,
                                    uint32_t id, const char *iface,
                                    uint32_t ver);

static void _wl_parent_registry_remove(void *data, struct wl_registry *reg,
                                       uint32_t id);

static void _wl_parent_xdg_wm_base_ping(void *data, struct xdg_wm_base *wm,
                                        uint32_t serial);

static void _output_handle_render_resize(struct vt_output_t *output, int32_t w,
                                         int32_t h);

static void _wl_parent_xdg_toplevel_configure(void                *data,
                                              struct xdg_toplevel *toplevel,
                                              int32_t w, int32_t h,
                                              struct wl_array *states);

static bool _wl_parent_flush(wayland_backend_state_t *wl);

static void _wl_parent_xdg_surface_configure(void               *data,
                                             struct xdg_surface *surf,
                                             uint32_t            serial);

static void _wl_parent_xdg_toplevel_close(void                *data,
                                          struct xdg_toplevel *toplevel);

static int _wl_parent_dispatch(int fd, uint32_t mask, void *data);

static void _wl_output_frame_done(struct vt_output_t *output, uint32_t time);
static int  _wl_output_frame_timer(void *data);
static void _wl_parent_frame_done(void *data, struct wl_callback *wl_callback,
                                  uint32_t time);

static bool _wl_backend_init_active_outputs(struct vt_backend_t *backend);

static const char *wl_output_transform_name(int32_t transform);

static void _wl_parent_output_geometry(
    void *data, struct wl_output *output_proxy, int32_t x, int32_t y,
    int32_t physical_width, int32_t physical_height, int32_t subpixel,
    const char *make, const char *model, int32_t transform);

static struct vt_output_mode_t *_wl_find_output_mode(struct wl_list *list,
                                                     int32_t         width,
                                                     int32_t         height,
                                                     uint32_t        refresh);

static void _wl_parent_output_mode(void             *data,
                                   struct wl_output *wl_output_proxy,
                                   uint32_t flags, int32_t width,
                                   int32_t height, int32_t refresh);

static bool _wl_backend_create_output(struct vt_backend_t *backend,
                                      struct vt_output_t *output, void *data);

static bool _wl_backend_destroy_output(struct vt_backend_t *backend,
                                       struct vt_output_t  *output);

static bool _wl_init_dmabuf_feedback(struct vt_compositor_t      *comp,
                                     struct vt_dmabuf_feedback_t *fb);

static void _wl_buffer_attachment_destroy(struct vt_buffer_t *buf,
                                          const void *owner, void *ptr);

static struct vt_wl_buffer_attachment_t *
_wl_buffer_attachment_data(struct vt_buffer_t *buf);

static bool _wl_buffer_attachment_get_shm(struct vt_buffer_t   *buf,
                                          struct vt_shm_attr_t *attr);

static bool _wl_buffer_check_size(uint32_t width, uint32_t height,
                                  size_t *size);

static struct vt_buffer_t *
backend_allocate_buffer_wl(struct vt_backend_t *backend, uint32_t width,
                           uint32_t height, uint32_t format, uint64_t modifier);

static bool backend_is_dmabuf_importable_wl(struct vt_backend_t     *backend,
                                            struct vt_dmabuf_attr_t *attr,
                                            int32_t                  device_fd);

static bool backend_clear_buffer_wl(struct vt_backend_t *backend,
                                    struct vt_buffer_t *buf, uint32_t color);

static bool backend_handle_frame_wl(struct vt_backend_t *backend,
                                    struct vt_output_t  *output);
static bool backend_terminate_wl(struct vt_backend_t *backend);
static bool backend_prepare_output_frame_wl(struct vt_backend_t *backend,
                                            struct vt_output_t  *output);

static const char wl_allocator_owner;

static const struct vt_buffer_attachment_implementation_t wl_allocator_impl = {
    .destroy = _wl_buffer_attachment_destroy,
};

static const struct vt_buffer_implementation_t wl_allocated_impl = {
    .get_shm = _wl_buffer_attachment_get_shm,
};

static struct vt_output_implementation_t wl_output_impl = {
    .update_cursor_image = NULL, .move_cursor = NULL};

static struct wl_callback_listener parent_surface_frame_listener = {
    .done = _wl_parent_frame_done};

static const struct wl_registry_listener parent_registry_listener = {
    .global = _wl_parent_registry_add,
    .global_remove = _wl_parent_registry_remove,
};

static const struct xdg_wm_base_listener parent_wm_listener = {
    .ping = _wl_parent_xdg_wm_base_ping,
};

static const struct xdg_surface_listener parent_xdg_surface_listener = {
    .configure = _wl_parent_xdg_surface_configure,
};

static const struct xdg_toplevel_listener parent_toplevel_listener = {
    .configure = _wl_parent_xdg_toplevel_configure,
    .close = _wl_parent_xdg_toplevel_close,
};

// bound at version 1: done/scale/name/description are never sent
static const struct wl_output_listener output_listener = {
    .geometry = _wl_parent_output_geometry, .mode = _wl_parent_output_mode};

static const struct wl_callback_listener output_sync_listener = {
    output_sync_callback};

static bool _wl_set_fake_output_mode(struct vt_output_t *output, int32_t width,
                                     int32_t height, int32_t refresh) {
  struct vt_output_mode_t *mode =
      _wl_find_output_mode(&output->physical.modes, width, height, refresh);

  if (!mode)
    return false;

  struct vt_output_mode_t *m;

  wl_list_for_each(m, &output->physical.modes, link) {
    m->flags &= ~(WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED);
  }

  mode->flags = WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED;

  return true;
}

static void output_sync_callback(void *data, struct wl_callback *callback,
                                 uint32_t unused) {
  (void)unused;
  parent_physical_output_t *output = data;

  assert(output->sync_cb == callback);
  wl_callback_destroy(callback);
  output->sync_cb = NULL;
}

static void _wl_register_output(struct wl_registry      *reg,
                                wayland_backend_state_t *backend, uint32_t id) {
  parent_physical_output_t *output =
      VT_ALLOC(backend->comp, sizeof(parent_physical_output_t));

  output->backend = backend;

  output->id = id;
  output->global = wl_registry_bind(reg, id, &wl_output_interface, 1);

  if (!output->global) {
    return;
  }

  wl_output_add_listener(output->global, &output_listener, output);

  output->scale = 0;
  output->transform = WL_OUTPUT_TRANSFORM_NORMAL;
  output->physical.subpixel = WL_OUTPUT_SUBPIXEL_UNKNOWN;

  wl_list_init(&output->physical.modes);

  output->sync_cb = wl_display_sync(backend->parent_display);
  wl_callback_add_listener(output->sync_cb, &output_sync_listener, output);
}

static void _wl_parent_registry_add(void *data, struct wl_registry *reg,
                                    uint32_t id, const char *iface,
                                    uint32_t ver) {
  wayland_backend_state_t *wl = data;

  if (strcmp(iface, wl_compositor_interface.name) == 0) {
    wl->parent_compositor =
        wl_registry_bind(reg, id, &wl_compositor_interface, 4);
  } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
    wl->parent_xdg_wm_base =
        wl_registry_bind(reg, id, &xdg_wm_base_interface, 1);
  } else if (strcmp(iface, wl_output_interface.name) == 0) {
    _wl_register_output(reg, wl, id);
  } else if (strcmp(iface, wl_seat_interface.name) == 0) {
    wl->parent_seat =
        wl_registry_bind(reg, id, &wl_seat_interface, ver < 9 ? ver : 9);
    wl->comp->session->native_handle = wl->parent_seat;
  }
}

static void _wl_parent_registry_remove(void *data, struct wl_registry *reg,
                                       uint32_t id) {
  // who cares xd
  (void)data;
  (void)reg;
  (void)id;
}

static void _wl_parent_xdg_wm_base_ping(void *data, struct xdg_wm_base *wm,
                                        uint32_t serial) {
  (void)data;
  // Pong that scheiße
  xdg_wm_base_pong(wm, serial);
}

static void _output_handle_render_resize(struct vt_output_t *output, int32_t w,
                                         int32_t h) {
  struct vt_backend_t  *backend = output->backend;
  struct vt_renderer_t *r = backend->comp->renderer;

  if (!r || !r->impl.resize_renderable_output || !output->native_window ||
      !r->impl.resize_renderable_output(r, output, w, h))
    return;

  vt_output_set_dimensions(output, w, h);
  output->resize_pending = true;

  struct vt_output_mode_t *mode =
      wl_container_of(output->physical.modes.next, mode, link);
  mode->width = w;
  mode->height = h;

  int32_t             x = 0;
  struct vt_output_t *other;

  wl_list_for_each(other, &backend->comp->outputs, link_global) {
    bool changed = other == output || other->x != x;
    other->x = x;
    x += other->logical_width;

    if (!changed)
      continue;

    if (backend->on_output_change)
      backend->on_output_change(backend, other);

    vt_output_damage_whole(other);
  }
}

static void _wl_parent_xdg_toplevel_configure(void                *data,
                                              struct xdg_toplevel *toplevel,
                                              int32_t w, int32_t h,
                                              struct wl_array *states) {
  (void)toplevel;
  (void)states;
  struct vt_output_t *output = data;

  if (!output || !output->user_data)
    return;
  wayland_output_state_t *wl_output =
      BACKEND_DATA(output, wayland_output_state_t);

  if (!wl_output)
    return;

  /* Zero means the compositor chooses that dimension. Apply only the latest
   * configure at the next available frame, outside parent event dispatch. */
  wl_output->pending_width = w > 0 ? w : (int32_t)output->width;
  wl_output->pending_height = h > 0 ? h : (int32_t)output->height;
  vt_comp_schedule_repaint(output->backend->comp, output);
}

static bool _wl_parent_flush(wayland_backend_state_t *wl) {
  VT_PROFILE_SCOPE();

  if (!wl || !wl->parent_display || !wl->parent_event_source)
    return false;

  int ret = wl_display_flush(wl->parent_display);

  if (ret >= 0) {
    wl_event_source_fd_update(wl->parent_event_source, WL_EVENT_READABLE);
    return true;
  }

  if (errno == EAGAIN) {
    wl_event_source_fd_update(wl->parent_event_source,
                              WL_EVENT_READABLE | WL_EVENT_WRITABLE);
    return true;
  }

  VT_ERROR(wl->comp->log, "Failed to flush parent display: %s",
           strerror(errno));
  return false;
}

static void _wl_parent_xdg_surface_configure(void               *data,
                                             struct xdg_surface *surf,
                                             uint32_t            serial) {
  struct vt_output_t *output = data;
  // We must acknowledge the size from the request
  xdg_surface_ack_configure(surf, serial);

  // If we already got a toplevel size, resize now.
  int w = output->width > 0 ? output->width : _WL_DEFAULT_OUTPUT_WIDTH;
  int h = output->height > 0 ? output->height : _WL_DEFAULT_OUTPUT_HEIGHT;

  // Handle resize output in renderer
  if (w != (int32_t)output->width || h != (int32_t)output->height) {
    _output_handle_render_resize(output, w, h);
  }
}

static void _wl_parent_xdg_toplevel_close(void                *data,
                                          struct xdg_toplevel *toplevel) {
  (void)toplevel;
  struct vt_output_t *output = data;
  // destroying the output here leaves its pending frame callbacks dangling,
  // closing any nested window ends the session instead
  output->backend->comp->running = false;
}

static int _wl_parent_dispatch(int fd, uint32_t mask, void *data) {
  VT_PROFILE_SCOPE();
  (void)fd;

  wayland_backend_state_t *wl = data;

  if (!wl)
    return 0;

  if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) {
    wl->comp->running = false;
    return 0;
  }

  if (mask & WL_EVENT_READABLE) {
    if (wl_display_dispatch(wl->parent_display) < 0) {
      wl->comp->running = false;
      return 0;
    }
  }

  if ((mask & WL_EVENT_WRITABLE) && !_wl_parent_flush(wl)) {
    wl->comp->running = false;
    return 0;
  }

  return 0;
}

static void _wl_output_frame_done(struct vt_output_t *output, uint32_t time) {
  VT_PROFILE_SCOPE();
  wayland_output_state_t *wl_output =
      BACKEND_DATA(output, wayland_output_state_t);
  struct vt_compositor_t *comp = output->backend->comp;
  wl_output->frame_pending = false;
  vt_comp_frame_done(comp, output, time);

  if (output->needs_repaint)
    vt_comp_schedule_repaint(comp, output);
}

static int _wl_output_frame_timer(void *data) {
  VT_PROFILE_SCOPE();
  struct vt_output_t     *output = data;
  wayland_output_state_t *wl_output =
      BACKEND_DATA(output, wayland_output_state_t);
  wl_output->frame_timer_pending = false;
  _wl_output_frame_done(output, vt_util_get_time_msec());
  return 0;
}

static void _wl_parent_frame_done(void *data, struct wl_callback *wl_callback,
                                  uint32_t time) {
  VT_PROFILE_SCOPE();
  struct vt_output_t     *output = data;
  wayland_output_state_t *wl_output =
      BACKEND_DATA(output, wayland_output_state_t);
  wl_callback_destroy(wl_callback);
  wl_output->parent_frame_cb = NULL;

  if (wl_output->frame_timer_pending) {
    wl_event_source_timer_update(wl_output->frame_timer, 0);
    wl_output->frame_timer_pending = false;
  }

  _wl_output_frame_done(output, time);
}

static bool _wl_backend_init_active_outputs(struct vt_backend_t *backend) {
  if (!backend)
    return false;

  VT_TRACE(backend->comp->log, "Initializing active outputs.");

  wayland_backend_state_t *wl_backend =
      BACKEND_DATA(backend, wayland_backend_state_t);

  if (!backend->comp->renderer ||
      !backend->comp->renderer->impl.setup_renderable_output) {
    VT_ERROR(backend->comp->log,
             "Renderer backend not initialized before output setup.");
    return false;
  }

  for (uint32_t i = 0; i < backend->comp->n_virtual_outputs; i++) {
    struct vt_output_t *output = vt_output_init(backend, &wl_output_impl);

    if (!_wl_backend_create_output(backend, output, NULL)) {
      VT_ERROR(backend->comp->log, "Failed to setup internal WL output.");
      return false;
    }

    if (!backend->comp->renderer->impl.setup_renderable_output(
            backend->comp->renderer, output)) {
      VT_ERROR(backend->comp->log,
               "Failed to setup renderable output for WL output (%ix%i@%.2f)",
               output->width, output->height, output->refresh_rate);
      _wl_backend_destroy_output(backend, output);
      return false;
    }

    wayland_output_state_t *wl_output =
        BACKEND_DATA(output, wayland_output_state_t);

    wl_surface_commit(wl_output->parent_surface);

    if (wl_display_roundtrip(wl_backend->parent_display) < 0) {
      VT_ERROR(backend->comp->log,
               "Failed to receive initial xdg_surface configure.");
      _wl_backend_destroy_output(backend, output);
      return false;
    }

    vt_comp_schedule_repaint(backend->comp, output);
  }

  if (wl_list_empty(&backend->comp->outputs)) {
    VT_ERROR(backend->comp->log, "No outputs have been initialized.");
    return false;
  }

  // Nested backend must not wait for the vblank of the compositor for
  // frame pacing, as the parent compositor already waits.
  backend->comp->renderer->impl.set_vsync(backend->comp->renderer, false);

  return true;
}

static const char *wl_output_transform_name(int32_t transform) {
  switch (transform) {
  case WL_OUTPUT_TRANSFORM_NORMAL:
    return "normal";
  case WL_OUTPUT_TRANSFORM_90:
    return "90";
  case WL_OUTPUT_TRANSFORM_180:
    return "180";
  case WL_OUTPUT_TRANSFORM_270:
    return "270";
  case WL_OUTPUT_TRANSFORM_FLIPPED:
    return "flipped";
  case WL_OUTPUT_TRANSFORM_FLIPPED_90:
    return "flipped-90";
  case WL_OUTPUT_TRANSFORM_FLIPPED_180:
    return "flipped-180";
  case WL_OUTPUT_TRANSFORM_FLIPPED_270:
    return "flipped-270";
  default:
    return "unknown";
  }
}

static void _wl_parent_output_geometry(
    void *data, struct wl_output *output_proxy, int32_t x, int32_t y,
    int32_t physical_width, int32_t physical_height, int32_t subpixel,
    const char *make, const char *model, int32_t transform) {
  parent_physical_output_t *output = data;

  output->x = x;
  output->y = y;

  output->physical.width = physical_width;
  output->physical.height = physical_height;
  output->physical.subpixel = subpixel;

  free(output->physical.make);
  output->physical.make = strdup(make);
  free(output->physical.model);
  output->physical.model = strdup(model);

  output->transform = transform;

  VT_TRACE(output->backend->comp->log,
           "Parent wl_output geometry: "
           "output=%p proxy=%p "
           "pos=(%d,%d), physical=%dx%d mm, "
           "subpixel=%d, make=\"%s\", model=\"%s\", "
           "transform=%s (%d)",
           (void *)output, (void *)output_proxy, x, y, physical_width,
           physical_height, subpixel, make ? make : "(null)",
           model ? model : "(null)", wl_output_transform_name(transform),
           transform);
}

static struct vt_output_mode_t *_wl_find_output_mode(struct wl_list *list,
                                                     int32_t         width,
                                                     int32_t         height,
                                                     uint32_t        refresh) {
  struct vt_output_mode_t *mode;

  wl_list_for_each(mode, list, link) {
    if (mode->width == width && mode->height == height &&
        mode->refresh == refresh)
      return mode;
  }

  mode = calloc(1, sizeof(*mode));

  if (!mode)
    return NULL;

  mode->width = width;
  mode->height = height;
  mode->refresh = refresh;
  wl_list_insert(list, &mode->link);

  return mode;
}

static void _wl_parent_output_mode(void             *data,
                                   struct wl_output *wl_output_proxy,
                                   uint32_t flags, int32_t width,
                                   int32_t height, int32_t refresh) {
  (void)wl_output_proxy;
  parent_physical_output_t *output = data;

  struct vt_output_mode_t *mode =
      _wl_find_output_mode(&output->physical.modes, width, height, refresh);

  if (!mode)
    return;

  mode->flags = flags;
}

static bool _wl_backend_create_output(struct vt_backend_t *backend,
                                      struct vt_output_t *output, void *data) {
  (void)data;

  if (!backend || !output)
    return false;

  VT_TRACE(backend->comp->log, "Creating WL internal output.");

  if (!(output->user_data =
            VT_ALLOC(backend->comp, sizeof(wayland_output_state_t)))) {
    return false;
  }

  output->cursor_mode = VT_CURSOR_MODE_SOFTWARE;

  pixman_region32_init(&output->damage);
  wl_list_init(&output->physical.modes);
  wl_list_init(&output->presented_surfaces);

  if (!_wl_set_fake_output_mode(output, _WL_DEFAULT_OUTPUT_WIDTH,
                                _WL_DEFAULT_OUTPUT_HEIGHT, 60000))
    return false;

  wayland_backend_state_t *wl = BACKEND_DATA(backend, wayland_backend_state_t);
  wayland_output_state_t  *wl_output =
      BACKEND_DATA(output, wayland_output_state_t);

  wl_output->parent_surface =
      wl_compositor_create_surface(wl->parent_compositor);

  wl_output->parent_xdg_surface = xdg_wm_base_get_xdg_surface(
      wl->parent_xdg_wm_base, wl_output->parent_surface);

  xdg_surface_add_listener(wl_output->parent_xdg_surface,
                           &parent_xdg_surface_listener, output);

  wl_output->parent_xdg_toplevel =
      xdg_surface_get_toplevel(wl_output->parent_xdg_surface);

  xdg_toplevel_add_listener(wl_output->parent_xdg_toplevel,
                            &parent_toplevel_listener, output);

  char name[64];
  sprintf(name, "Vortex Nested (%i)", wl_list_length(&backend->comp->outputs));
  xdg_toplevel_set_title(wl_output->parent_xdg_toplevel, name);

  output->native_window = wl_output->parent_surface;

  output->id = wl_list_length(&backend->comp->outputs);
  output->refresh_rate = 60;

  output->physical.make = strdup("Vortex");
  output->physical.model = strdup("Vortex Nested Output");
  snprintf(name, sizeof(name), "VORTEX-WL-%u", output->id);
  output->physical.name = strdup(name);

  if (!output->physical.make || !output->physical.model ||
      !output->physical.name)
    return false;

  output->physical.mm_width = 0;
  output->physical.mm_height = 0;
  output->physical.subpixel = WL_OUTPUT_SUBPIXEL_UNKNOWN;
  output->physical.transform = WL_OUTPUT_TRANSFORM_NORMAL;

  if (!vt_output_init_geom(output, _WL_DEFAULT_OUTPUT_WIDTH,
                           _WL_DEFAULT_OUTPUT_HEIGHT))
    return false;

  output->resize_pending = true;

  VT_TRACE(backend->comp->log,
           "Created virtual nested output %s. [x: %d, y: %d, w: %u, h: %u]",
           name, output->x, output->y, output->width, output->height);

  if (!vt_proto_wl_output_init(output)) {
    VT_ERROR(backend->comp->log,
             "Failed to create wl_output global for output.");
    return false;
  }

  wl_list_insert(backend->comp->outputs.prev, &output->link_global);

  return true;
}

static bool _wl_backend_destroy_output(struct vt_backend_t *backend,
                                       struct vt_output_t  *output) {
  if (!output || !output->user_data)
    return false;

  wayland_output_state_t *wl_output =
      BACKEND_DATA(output, wayland_output_state_t);

  if (!wl_output)
    return false;

  if (wl_output->parent_frame_cb) {
    wl_callback_destroy(wl_output->parent_frame_cb);
    wl_output->parent_frame_cb = NULL;
  }

  if (wl_output->frame_timer)
    wl_event_source_remove(wl_output->frame_timer);

  // EGL owns a native window referring to parent_surface.
  if (!backend->comp->renderer->impl.destroy_renderable_output(
          backend->comp->renderer, output))
    VT_WARN(backend->comp->log, "Failed to destroy renderable Wayland output.");

  if (wl_output->parent_xdg_toplevel) {
    xdg_toplevel_destroy(wl_output->parent_xdg_toplevel);
    wl_output->parent_xdg_toplevel = NULL;
  }

  if (wl_output->parent_xdg_surface) {
    xdg_surface_destroy(wl_output->parent_xdg_surface);
    wl_output->parent_xdg_surface = NULL;
  }

  if (wl_output->parent_surface) {
    wl_surface_destroy(wl_output->parent_surface);
    wl_output->parent_surface = NULL;
  }

  vt_output_fini(output);

  if (backend->on_output_change)
    backend->on_output_change(backend, output);
  output = NULL;

  return true;
}

static bool _wl_init_dmabuf_feedback(struct vt_compositor_t      *comp,
                                     struct vt_dmabuf_feedback_t *fb) {
  fb->dev_main = calloc(1, sizeof(*fb->dev_main));
  dev_t       main_dev;
  struct stat st;

  if (stat("/dev/dri/renderD128", &st) == 0)
    main_dev = st.st_rdev;
  else if (stat("/dev/dri/card0", &st) == 0)
    main_dev = st.st_rdev;
  else {
    main_dev = makedev(0, 0);
    VT_WARN(comp->log,
            "Cannot stat() /dev/dri/card0 and /dev/dri/renderD128, falling "
            "back to not providing a main device for DMABUF feedback.");
  }

  fb->dev_main->dev = main_dev;

  fb->dev_main->fd = -1;

  // single empty tranche (no formats)
  struct vt_dmabuf_tranche_t *tranche =
      vt_dmabuf_feedback_add_tranche(fb, fb->dev_main, 0);

  if (!tranche) {
    VT_ERROR(comp->log, "Failed to create DMABUF tranche");

    return false;
  }

  wl_array_init(&tranche->formats);

  tranche->flags = 0;
  tranche->target_device = fb->dev_main;

  return comp->renderer->impl.query_dmabuf_formats_with_renderer(
             comp->renderer, &tranche->formats) &&
         vt_drm_format_array_count(&tranche->formats) > 0;
}

static void _wl_buffer_attachment_destroy(struct vt_buffer_t *buf,
                                          const void *owner, void *ptr) {
  VT_PROFILE_SCOPE();
  (void)buf;
  (void)owner;
  struct vt_wl_buffer_attachment_t *data = ptr;
  free(data->pixels);
  free(data);
}

static struct vt_wl_buffer_attachment_t *
_wl_buffer_attachment_data(struct vt_buffer_t *buf) {
  VT_PROFILE_SCOPE();
  struct vt_buffer_attachment_t *a =
      vt_buffer_find_attachment(buf, &wl_allocator_owner, &wl_allocator_impl);
  return a ? a->data : NULL;
}

static bool _wl_buffer_attachment_get_shm(struct vt_buffer_t   *buf,
                                          struct vt_shm_attr_t *attr) {
  VT_PROFILE_SCOPE();
  struct vt_wl_buffer_attachment_t *data = _wl_buffer_attachment_data(buf);

  if (!data || !attr)
    return false;

  /* this just returns allocated, compositor owned pixel memory created by
   * backend->impl->allocate_buffer. the compositor-owned buffers that implement
   * get_shm are not really returning real shm that was retrieved by some
   * external source, but the CPU-backed pixel buffers that got created by us.
   */
  *attr = (struct vt_shm_attr_t){
      .data = data->pixels,
      .size = data->capacity,
      .width = buf->width,
      .height = buf->height,
      .stride = buf->width * 4,
      .format = data->format == DRM_FORMAT_XRGB8888 ? WL_SHM_FORMAT_XRGB8888
                                                    : WL_SHM_FORMAT_ARGB8888,
  };
  return true;
}

static bool _wl_buffer_check_size(uint32_t width, uint32_t height,
                                  size_t *size) {
  VT_PROFILE_SCOPE();

  if (!width || !height || width > INT32_MAX / 4 || height > INT32_MAX ||
      height > SIZE_MAX / ((size_t)width * 4))
    return false;
  *size = (size_t)width * height * 4;
  return true;
}

// ===================================================
// =================== PUBLIC API ====================
// ===================================================
bool backend_init_wl(struct vt_backend_t *backend) {
  if (!backend)
    return false;

  if (!(backend->user_data =
            VT_ALLOC(backend->comp, sizeof(wayland_backend_state_t))))
    return false;
  struct vt_compositor_t  *c = backend->comp;
  wayland_backend_state_t *wl = BACKEND_DATA(backend, wayland_backend_state_t);
  wl->comp = backend->comp;

  VT_TRACE(c->log, "Initializing Wayland backend...");

  // Connect to lé display
  wl->parent_display = wl_display_connect(NULL);

  if (!wl->parent_display) {
    VT_ERROR(c->log, "Failed to connect to parent Wayland compositor.");
    return false;
  }

  // Bind globals
  struct wl_registry *reg = wl_display_get_registry(wl->parent_display);
  wl_registry_add_listener(reg, &parent_registry_listener, wl);
  wl_display_roundtrip(wl->parent_display);

  if (!wl->parent_compositor || !wl->parent_xdg_wm_base ||
      !wl->comp->session->native_handle) {
    VT_ERROR(c->log, "Required globals not found.");
    return false;
  }
  VT_TRACE(c->log, "Found required globals.");

  xdg_wm_base_add_listener(wl->parent_xdg_wm_base, &parent_wm_listener, c);

  int pfd = wl_display_get_fd(wl->parent_display);

  wl->parent_event_source = wl_event_loop_add_fd(
      c->wl.evloop, pfd, WL_EVENT_READABLE, _wl_parent_dispatch, wl);

  if (!wl->parent_event_source)
    return false;

  if (!backend->comp->renderer->impl.init(c->backend, backend->comp->renderer,
                                          wl->parent_display)) {
    if (!vt_renderer_try_fallback(backend->comp->renderer, wl->parent_display))
      return false;
  }

  uint32_t *shm_formats = calloc(2, sizeof(uint32_t));
  shm_formats[0] = _VT_DRM_FORMAT_XRGB8888;
  shm_formats[1] = _VT_DRM_FORMAT_ARGB8888;

  if (!vt_proto_wl_shm_init(backend->comp, shm_formats, 2)) {
    VT_ERROR(backend->comp->log, "Failed to initialize WL SHM protcol.\n");
    return false;
  }

  free(shm_formats);

  /* Query import capabilities only after the renderer has a current context. */
  if (!_wl_backend_init_active_outputs(backend))
    return false;

  if (backend->comp->have_proto_dmabuf) {
    // initialize the dmabuf protocol with default feedback
    struct vt_dmabuf_feedback_t *default_feedback =
        vt_dmabuf_feedback_create(backend->comp, NULL);

    if (!default_feedback) {
      VT_ERROR(backend->comp->log, "Failed to create default DMABUF feedback.");
      return false;
    }

    if (!(_wl_init_dmabuf_feedback(backend->comp, default_feedback))) {
      VT_ERROR(backend->comp->log, "Failed to build default DMABUF feedback.");
    } else {
      const uint32_t dmabuf_ver = 4;

      if (!vt_proto_linux_dmabuf_v1_init(backend->comp, default_feedback,
                                         dmabuf_ver)) {
        VT_ERROR(backend->comp->log,
                 "Failed to initialize DMABUF protocol version %i.",
                 dmabuf_ver);
      } else {
        VT_TRACE(backend->comp->log,
                 "Successfully initialized DMABUF protocol version %i.",
                 dmabuf_ver);
      }
    }

    // cleanup the feedback
    vt_dmabuf_feedback_fini(default_feedback);
  }

  // init explicit sync
  if (backend->comp->have_proto_dmabuf_explicit_sync) {
    VT_WARN(backend->comp->log,
            "Running nested backend with linux-dmabuf-explicit-sync.\n"
            "This protocol provides no benefit without DRM fence support.\n"
            "Use --exclude-protocol=linux-dmabuf-explicit-sync for best "
            "performance.\n");

    const uint32_t dmabuf_explicit_sync_ver = 2;

    if (!vt_proto_linux_explicit_sync_v1_init(backend->comp,
                                              dmabuf_explicit_sync_ver)) {
      VT_ERROR(backend->comp->log,
               "Failed to initialize DMABUF explicit sync protocol version %i.",
               dmabuf_explicit_sync_ver);
    } else {
      VT_TRACE(
          backend->comp->log,
          "Successfully initialized DMABUF explicit sync protocol version %i.",
          dmabuf_explicit_sync_ver);
    }
  }

  VT_TRACE(c->log, "Successfully initialized Wayland backend.");

  return true;
}

static struct vt_buffer_t *
backend_allocate_buffer_wl(struct vt_backend_t *backend, uint32_t width,
                           uint32_t height, uint32_t format,
                           uint64_t modifier) {
  VT_PROFILE_SCOPE();
  (void)modifier;

  size_t size;

  if (!_wl_buffer_check_size(width, height, &size) ||
      (format != DRM_FORMAT_XRGB8888 && format != DRM_FORMAT_ARGB8888))
    return NULL;

  struct vt_wl_buffer_attachment_t *data = calloc(1, sizeof(*data));

  if (!data)
    return NULL;
  data->pixels = calloc(1, size);
  data->capacity = size;
  data->format = format;

  /* create buffer */
  struct vt_buffer_t *buf =
      data->pixels
          ? vt_buffer_create(backend->comp, width, height, &wl_allocated_impl)
          : NULL;

  /* add wl attachment */
  if (!buf || !vt_buffer_add_attachment(buf, &wl_allocator_owner, data,
                                        &wl_allocator_impl)) {
    if (buf)
      vt_buffer_unref(&buf);
    _wl_buffer_attachment_destroy(NULL, NULL, data);
    return NULL;
  }
  return buf;
}

static bool backend_clear_buffer_wl(struct vt_backend_t *backend,
                                    struct vt_buffer_t *buf, uint32_t color) {
  VT_PROFILE_SCOPE();
  (void)backend;
  struct vt_wl_buffer_attachment_t *data =
      buf ? _wl_buffer_attachment_data(buf) : NULL;

  if (!data || buf->uses)
    return false;
  uint32_t *pixels = data->pixels;
  size_t    count = data->capacity / sizeof(*pixels);

  /* RGBA */
  uint32_t pixel = 0xff000000u | (color & 0xffffffu);

  if (data->solid && data->clear_pixel == pixel)
    return true;

  for (size_t i = 0; i < count; ++i)
    pixels[i] = pixel;
  data->solid = true;
  data->clear_pixel = pixel;

  return true;
}

static bool backend_is_dmabuf_importable_wl(struct vt_backend_t     *backend,
                                            struct vt_dmabuf_attr_t *attr,
                                            int32_t device_fd) {
  VT_PROFILE_SCOPE();
  (void)device_fd;
  struct vt_renderer_t *r = backend->comp->renderer;
  return !r->impl.is_dmabuf_importable || r->impl.is_dmabuf_importable(r, attr);
}

bool backend_implement_wl(struct vt_compositor_t *comp) {
  if (!comp || !comp->backend)
    return false;

  VT_TRACE(comp->log, "Implementing backend...");

  comp->backend->platform = VT_BACKEND_WAYLAND;
  comp->backend->impl = (struct vt_backend_interface_t){
      .init = backend_init_wl,
      .allocate_buffer = backend_allocate_buffer_wl,
      .clear_buffer = backend_clear_buffer_wl,
      .is_dmabuf_importable = backend_is_dmabuf_importable_wl,
      .handle_frame = backend_handle_frame_wl,
      .terminate = backend_terminate_wl,
      .prepare_output_frame = backend_prepare_output_frame_wl,
      .build_surface_feedback = NULL};

  // No session in Wayland nested
  memset(&comp->session->impl, 0, sizeof(comp->session->impl));
  return true;
}

static bool backend_handle_frame_wl(struct vt_backend_t *backend,
                                    struct vt_output_t  *output) {
  VT_PROFILE_SCOPE();

  if (!backend || !output)
    return false;

  wayland_backend_state_t *wl = BACKEND_DATA(backend, wayland_backend_state_t);
  wayland_output_state_t  *wl_output =
      BACKEND_DATA(output, wayland_output_state_t);

  if (!output->frame_rendered) {
    /* the parent might not repaint without a swap, so we pace these frames */
    if (!wl_output->frame_timer)
      wl_output->frame_timer = wl_event_loop_add_timer(
          backend->comp->wl.evloop, _wl_output_frame_timer, output);

    int32_t delay =
        output->refresh_rate > 0 ? 1000.0f / output->refresh_rate : 17;

    if (!wl_output->frame_timer ||
        wl_event_source_timer_update(wl_output->frame_timer, VT_MAX(1, delay)) <
            0)
      return false;

    wl_output->frame_timer_pending = true;
  }

  wl_output->frame_pending = true;

  if (!_wl_parent_flush(wl))
    return false;

  return true;
}

static bool backend_terminate_wl(struct vt_backend_t *backend) {
  if (!backend || !backend->user_data)
    return false;

  wayland_backend_state_t *wl = BACKEND_DATA(backend, wayland_backend_state_t);

  if (wl->parent_event_source) {
    wl_event_source_remove(wl->parent_event_source);
    wl->parent_event_source = NULL;
  }

  struct vt_output_t *output, *tmp;

  wl_list_for_each_safe(output, tmp, &backend->comp->outputs, link_global) {
    _wl_backend_destroy_output(backend, output);
  }

  if (backend->comp->renderer->impl.destroy)
    backend->comp->renderer->impl.destroy(backend->comp->renderer);

  if (wl->parent_seat) {
    wl_seat_destroy(wl->parent_seat);
    wl->parent_seat = NULL;
  }

  if (wl->parent_compositor) {
    wl_compositor_destroy(wl->parent_compositor);
    wl->parent_compositor = NULL;
  }

  if (wl->parent_xdg_wm_base) {
    xdg_wm_base_destroy(wl->parent_xdg_wm_base);
    wl->parent_xdg_wm_base = NULL;
  }

  if (wl->parent_display) {
    wl_display_disconnect(wl->parent_display);
    wl->parent_display = NULL;
  }

  return true;
}

static bool backend_prepare_output_frame_wl(struct vt_backend_t *backend,
                                            struct vt_output_t  *output) {
  VT_PROFILE_SCOPE();
  (void)backend;
  wayland_output_state_t *wl_output =
      BACKEND_DATA(output, wayland_output_state_t);

  if (wl_output->frame_pending)
    return false;

  if (wl_output->pending_width > 0 && wl_output->pending_height > 0) {
    int32_t w = wl_output->pending_width, h = wl_output->pending_height;
    wl_output->pending_width = wl_output->pending_height = 0;

    if (w != (int32_t)output->width || h != (int32_t)output->height)
      _output_handle_render_resize(output, w, h);
  }

  /* a skipped frame leaves the parent's uncommitted callback pending */
  if (wl_output->parent_frame_cb)
    return true;

  wl_output->parent_frame_cb = wl_surface_frame(wl_output->parent_surface);

  if (!wl_output->parent_frame_cb)
    return false;

  wl_callback_add_listener(wl_output->parent_frame_cb,
                           &parent_surface_frame_listener, output);

  return true;
}
