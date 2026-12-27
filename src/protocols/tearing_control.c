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

#include "tearing_control.h"
#include "src/core/core_types.h"
#include "src/core/surface.h"
#include "tearing-control-v1-server-protocol.h"

#include <wayland-server.h>

static void _tearing_destroy(struct wl_client *client, struct wl_resource *res);

static void _tearing_unbind(struct wl_resource *res);

static void _tearing_set_hint(struct wl_client *client, struct wl_resource *res,
                              uint32_t hint);

static void _tearing_get(struct wl_client *client, struct wl_resource *res,
                         uint32_t id, struct wl_resource *surface);

static void _tearing_bind(struct wl_client *client, void *data,
                          uint32_t version, uint32_t id);

static const struct wp_tearing_control_manager_v1_interface manager_impl = {
    .destroy = _tearing_destroy,
    .get_tearing_control = _tearing_get,
};

static const struct wp_tearing_control_v1_interface control_impl = {
    .set_presentation_hint = _tearing_set_hint,
    .destroy = _tearing_destroy,
};

static void _tearing_destroy(struct wl_client   *client,
                             struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _tearing_unbind(struct wl_resource *res) {
  struct vt_surface_t *surf = wl_resource_get_user_data(res);

  if (!surf)
    return;

  surf->tearing_control = NULL;
  surf->pending.tearing_async = false;
}

static void _tearing_set_hint(struct wl_client *client, struct wl_resource *res,
                              uint32_t hint) {
  (void)client;
  struct vt_surface_t *surf = wl_resource_get_user_data(res);

  if (surf)
    surf->pending.tearing_async =
        hint == WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC;
}

static void _tearing_get(struct wl_client *client, struct wl_resource *res,
                         uint32_t id, struct wl_resource *surface) {
  struct vt_surface_t *surf = wl_resource_get_user_data(surface);

  if (surf && surf->tearing_control) {
    wl_resource_post_error(
        res, WP_TEARING_CONTROL_MANAGER_V1_ERROR_TEARING_CONTROL_EXISTS,
        "surface already has a tearing control object");
    return;
  }

  struct wl_resource *control =
      wl_resource_create(client, &wp_tearing_control_v1_interface,
                         wl_resource_get_version(res), id);

  if (!control) {
    wl_resource_post_no_memory(res);
    return;
  }

  if (surf)
    surf->tearing_control = control;

  wl_resource_set_implementation(control, &control_impl, surf, _tearing_unbind);
}

static void _tearing_bind(struct wl_client *client, void *data,
                          uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &wp_tearing_control_manager_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

bool vt_proto_tearing_control_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp,
                          &wp_tearing_control_manager_v1_interface, 1, NULL,
                          _tearing_bind) != NULL;
}
