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

#include "content_type.h"
#include "content-type-v1-server-protocol.h"
#include "src/core/core_types.h"
#include "src/core/surface.h"

#include <wayland-server.h>

static void _content_type_destroy(struct wl_client   *client,
                                  struct wl_resource *res);

static void _content_type_unbind(struct wl_resource *res);

static void _content_type_set(struct wl_client *client, struct wl_resource *res,
                              uint32_t type);

static void _content_type_get(struct wl_client *client, struct wl_resource *res,
                              uint32_t id, struct wl_resource *surface);

static void _content_type_bind(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id);

static const struct wp_content_type_manager_v1_interface manager_impl = {
    .destroy = _content_type_destroy,
    .get_surface_content_type = _content_type_get,
};

static const struct wp_content_type_v1_interface surface_impl = {
    .destroy = _content_type_destroy,
    .set_content_type = _content_type_set,
};

static void _content_type_destroy(struct wl_client   *client,
                                  struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _content_type_unbind(struct wl_resource *res) {
  struct vt_surface_t *surf = wl_resource_get_user_data(res);

  if (!surf)
    return;

  surf->content_type = NULL;
  surf->pending.content_type = VT_CONTENT_TYPE_NONE;
}

static void _content_type_set(struct wl_client *client, struct wl_resource *res,
                              uint32_t type) {
  (void)client;
  struct vt_surface_t *surf = wl_resource_get_user_data(res);

  if (surf)
    surf->pending.content_type =
        type <= WP_CONTENT_TYPE_V1_TYPE_GAME ? type : VT_CONTENT_TYPE_NONE;
}

static void _content_type_get(struct wl_client *client, struct wl_resource *res,
                              uint32_t id, struct wl_resource *surface) {
  struct vt_surface_t *surf = wl_resource_get_user_data(surface);

  if (surf && surf->content_type) {
    wl_resource_post_error(res,
                           WP_CONTENT_TYPE_MANAGER_V1_ERROR_ALREADY_CONSTRUCTED,
                           "surface already has a content type object");
    return;
  }

  struct wl_resource *type = wl_resource_create(
      client, &wp_content_type_v1_interface, wl_resource_get_version(res), id);

  if (!type) {
    wl_resource_post_no_memory(res);
    return;
  }

  if (surf)
    surf->content_type = type;

  wl_resource_set_implementation(type, &surface_impl, surf,
                                 _content_type_unbind);
}

static void _content_type_bind(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &wp_content_type_manager_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

bool vt_proto_content_type_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &wp_content_type_manager_v1_interface,
                          1, NULL, _content_type_bind) != NULL;
}
