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

#include "fractional_scale.h"
#include "fractional-scale-v1-server-protocol.h"
#include "src/core/core_types.h"
#include "src/core/surface.h"

#include <wayland-server.h>

#define FRACTIONAL_SCALE_DENOMINATOR 120

static void _fractional_destroy(struct wl_client   *client,
                                struct wl_resource *res);

static void _fractional_unbind(struct wl_resource *res);

static void _fractional_get(struct wl_client *client, struct wl_resource *res,
                            uint32_t id, struct wl_resource *surface);

static void _fractional_bind(struct wl_client *client, void *data,
                             uint32_t version, uint32_t id);

static const struct wp_fractional_scale_v1_interface scale_impl = {
    .destroy = _fractional_destroy,
};

static const struct wp_fractional_scale_manager_v1_interface manager_impl = {
    .destroy = _fractional_destroy,
    .get_fractional_scale = _fractional_get,
};

static void _fractional_destroy(struct wl_client   *client,
                                struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _fractional_unbind(struct wl_resource *res) {
  struct vt_surface_t *surf = wl_resource_get_user_data(res);

  if (surf)
    surf->fractional_scale = NULL;
}

static void _fractional_get(struct wl_client *client, struct wl_resource *res,
                            uint32_t id, struct wl_resource *surface) {
  struct vt_surface_t *surf = wl_resource_get_user_data(surface);

  if (surf && surf->fractional_scale) {
    wl_resource_post_error(
        res, WP_FRACTIONAL_SCALE_MANAGER_V1_ERROR_FRACTIONAL_SCALE_EXISTS,
        "surface already has a fractional scale object");
    return;
  }

  struct wl_resource *scale =
      wl_resource_create(client, &wp_fractional_scale_v1_interface,
                         wl_resource_get_version(res), id);

  if (!scale) {
    wl_resource_post_no_memory(res);
    return;
  }

  wl_resource_set_implementation(scale, &scale_impl, surf, _fractional_unbind);

  if (surf) {
    surf->fractional_scale = scale;
    wp_fractional_scale_v1_send_preferred_scale(scale,
                                                surf->preferred_scale_120);
  }
}

static void _fractional_bind(struct wl_client *client, void *data,
                             uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &wp_fractional_scale_manager_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

bool vt_proto_fractional_scale_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp,
                          &wp_fractional_scale_manager_v1_interface, 1, NULL,
                          _fractional_bind) != NULL;
}

void vt_proto_fractional_scale_set_preferred(struct vt_surface_t *surf,
                                             uint32_t             scale) {
  if (!scale)
    scale = FRACTIONAL_SCALE_DENOMINATOR;

  if (surf->preferred_scale_120 == scale)
    return;

  surf->preferred_scale_120 = scale;

  if (surf->fractional_scale)
    wp_fractional_scale_v1_send_preferred_scale(surf->fractional_scale, scale);
}

void vt_proto_fractional_scale_surface_destroy(struct vt_surface_t *surf) {
  if (!surf->fractional_scale)
    return;

  wl_resource_set_user_data(surf->fractional_scale, NULL);
  surf->fractional_scale = NULL;
}
