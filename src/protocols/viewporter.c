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

#include "viewporter.h"
#include "src/core/core_types.h"
#include "src/core/surface.h"
#include "viewporter-server-protocol.h"

#include <limits.h>
#include <wayland-server.h>

static void _viewport_destroy(struct wl_client   *client,
                              struct wl_resource *res);

static void _viewport_unbind(struct wl_resource *res);

static struct vt_surface_t *_viewport_get_surface(struct wl_resource *res);

static void _viewport_set_source(struct wl_client   *client,
                                 struct wl_resource *res, wl_fixed_t x,
                                 wl_fixed_t y, wl_fixed_t width,
                                 wl_fixed_t height);

static void _viewport_set_destination(struct wl_client   *client,
                                      struct wl_resource *res, int32_t width,
                                      int32_t height);

static void _viewport_get(struct wl_client *client, struct wl_resource *res,
                          uint32_t id, struct wl_resource *surface);

static void _viewport_bind(struct wl_client *client, void *data,
                           uint32_t version, uint32_t id);

static const struct wp_viewport_interface viewport_impl = {
    .destroy = _viewport_destroy,
    .set_source = _viewport_set_source,
    .set_destination = _viewport_set_destination,
};

static const struct wp_viewporter_interface manager_impl = {
    .destroy = _viewport_destroy,
    .get_viewport = _viewport_get,
};

static void _viewport_destroy(struct wl_client   *client,
                              struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _viewport_unbind(struct wl_resource *res) {
  struct vt_surface_t *surf = wl_resource_get_user_data(res);

  if (!surf)
    return;

  surf->viewport = NULL;
  surf->pending.viewport = (struct vt_viewport_t){0};
}

static struct vt_surface_t *_viewport_get_surface(struct wl_resource *res) {
  struct vt_surface_t *surf = wl_resource_get_user_data(res);

  if (!surf)
    wl_resource_post_error(res, WP_VIEWPORT_ERROR_NO_SURFACE,
                           "viewport surface has been destroyed");

  return surf;
}

static void _viewport_set_source(struct wl_client   *client,
                                 struct wl_resource *res, wl_fixed_t x,
                                 wl_fixed_t y, wl_fixed_t width,
                                 wl_fixed_t height) {
  (void)client;
  struct vt_surface_t *surf = _viewport_get_surface(res);

  if (!surf)
    return;

  struct vt_viewport_t *pending = &surf->pending.viewport;
  const wl_fixed_t      unset = wl_fixed_from_int(-1);

  if (x == unset && y == unset && width == unset && height == unset) {
    pending->x = pending->y = pending->width = pending->height = 0;
    return;
  }

  if (x < 0 || y < 0 || width <= 0 || height <= 0) {
    wl_resource_post_error(res, WP_VIEWPORT_ERROR_BAD_VALUE,
                           "invalid viewport source rectangle");
    return;
  }

  pending->x = x;
  pending->y = y;
  pending->width = width;
  pending->height = height;
}

static void _viewport_set_destination(struct wl_client   *client,
                                      struct wl_resource *res, int32_t width,
                                      int32_t height) {
  (void)client;
  struct vt_surface_t *surf = _viewport_get_surface(res);

  if (!surf)
    return;

  struct vt_viewport_t *pending = &surf->pending.viewport;

  if (width == -1 && height == -1) {
    pending->dst_width = pending->dst_height = 0;
    return;
  }

  if (width <= 0 || height <= 0) {
    wl_resource_post_error(res, WP_VIEWPORT_ERROR_BAD_VALUE,
                           "invalid viewport destination size");
    return;
  }

  pending->dst_width = width;
  pending->dst_height = height;
}

static void _viewport_get(struct wl_client *client, struct wl_resource *res,
                          uint32_t id, struct wl_resource *surface) {
  struct vt_surface_t *surf = wl_resource_get_user_data(surface);

  if (surf && surf->viewport) {
    wl_resource_post_error(res, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS,
                           "surface already has a viewport");
    return;
  }

  struct wl_resource *viewport = wl_resource_create(
      client, &wp_viewport_interface, wl_resource_get_version(res), id);

  if (!viewport) {
    wl_resource_post_no_memory(res);
    return;
  }

  if (surf)
    surf->viewport = viewport;

  wl_resource_set_implementation(viewport, &viewport_impl, surf,
                                 _viewport_unbind);
}

static void _viewport_bind(struct wl_client *client, void *data,
                           uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res =
      wl_resource_create(client, &wp_viewporter_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

bool vt_proto_viewporter_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &wp_viewporter_interface, 1, NULL,
                          _viewport_bind) != NULL;
}

void vt_proto_viewporter_surface_destroy(struct vt_surface_t *surf) {
  if (surf->viewport) {
    wl_resource_set_user_data(surf->viewport, NULL);
    surf->viewport = NULL;
  }
}

bool vt_proto_viewporter_compute_size(struct vt_surface_t *surf,
                                      uint32_t             buffer_width,
                                      uint32_t buffer_height, int32_t *width,
                                      int32_t *height) {
  const struct vt_viewport_t *viewport = &surf->pending.viewport;
  int32_t                     scale = surf->pending.buffer_scale;

  if (surf->pending.buffer_transform & 1) {
    uint32_t swap = buffer_width;
    buffer_width = buffer_height;
    buffer_height = swap;
  }

  if (viewport->width && !viewport->dst_width &&
      ((viewport->width | viewport->height) & 255)) {
    wl_resource_post_error(surf->viewport, WP_VIEWPORT_ERROR_BAD_SIZE,
                           "fractional source requires a viewport destination");
    return false;
  }

  if (!buffer_width || !buffer_height) {
    *width = *height = 0;
    return true;
  }

  if (buffer_width > INT32_MAX || buffer_height > INT32_MAX ||
      (!viewport->width && (buffer_width % scale || buffer_height % scale))) {
    wl_resource_post_error(surf->res, WL_SURFACE_ERROR_INVALID_SIZE,
                           "invalid buffer dimensions %ux%u for scale %d",
                           buffer_width, buffer_height, scale);
    return false;
  }

  if (viewport->width && (((int64_t)viewport->x + viewport->width) * scale >
                              (int64_t)buffer_width * 256 ||
                          ((int64_t)viewport->y + viewport->height) * scale >
                              (int64_t)buffer_height * 256)) {
    wl_resource_post_error(surf->viewport, WP_VIEWPORT_ERROR_OUT_OF_BUFFER,
                           "viewport source lies outside the buffer");
    return false;
  }

  if (viewport->dst_width) {
    *width = viewport->dst_width;
    *height = viewport->dst_height;
  } else if (viewport->width) {
    *width = wl_fixed_to_int(viewport->width);
    *height = wl_fixed_to_int(viewport->height);
  } else {
    *width = buffer_width / scale;
    *height = buffer_height / scale;
  }

  return true;
}
