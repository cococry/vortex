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

#include "xdg_output.h"
#include "src/core/core_types.h"
#include "xdg-output-unstable-v1-server-protocol.h"

#include <stdlib.h>
#include <wayland-server.h>

struct vt_xdg_output_t {
  struct wl_resource *res;
  struct wl_resource *wl_output;
  struct wl_listener  wl_output_destroy;
  struct wl_list      link;
  int32_t             x, y, width, height;
};

static void _xdg_output_destroy(struct wl_client   *client,
                                struct wl_resource *res);

static void _xdg_output_unbind(struct wl_resource *res);

static void _xdg_output_wl_output_destroy(struct wl_listener *listener,
                                          void               *data);

static void _xdg_output_send_geometry(struct vt_xdg_output_t   *xdg,
                                      const struct vt_output_t *output,
                                      bool                      initial);

static void _xdg_output_get(struct wl_client *client, struct wl_resource *res,
                            uint32_t id, struct wl_resource *wl_output);

static void _xdg_output_bind(struct wl_client *client, void *data,
                             uint32_t version, uint32_t id);

static const struct zxdg_output_v1_interface xdg_output_impl = {
    .destroy = _xdg_output_destroy,
};

static const struct zxdg_output_manager_v1_interface xdg_output_manager_impl = {
    .destroy = _xdg_output_destroy,
    .get_xdg_output = _xdg_output_get,
};

static void _xdg_output_destroy(struct wl_client   *client,
                                struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _xdg_output_unbind(struct wl_resource *res) {
  struct vt_xdg_output_t *xdg = wl_resource_get_user_data(res);

  if (!xdg)
    return;

  wl_list_remove(&xdg->wl_output_destroy.link);
  wl_list_remove(&xdg->link);

  free(xdg);
}

static void _xdg_output_wl_output_destroy(struct wl_listener *listener,
                                          void               *data) {
  (void)data;
  struct vt_xdg_output_t *xdg =
      wl_container_of(listener, xdg, wl_output_destroy);
  wl_list_remove(&listener->link);
  wl_list_init(&listener->link);
  xdg->wl_output = NULL;
}

static void _xdg_output_send_geometry(struct vt_xdg_output_t   *xdg,
                                      const struct vt_output_t *output,
                                      bool                      initial) {
  bool position_changed = initial || xdg->x != output->x || xdg->y != output->y;
  bool size_changed = initial || xdg->width != (int32_t)output->logical_width ||
                      xdg->height != (int32_t)output->logical_height;

  if (position_changed) {
    xdg->x = output->x;
    xdg->y = output->y;
    zxdg_output_v1_send_logical_position(xdg->res, xdg->x, xdg->y);
  }

  if (size_changed) {
    xdg->width = output->logical_width;
    xdg->height = output->logical_height;
    zxdg_output_v1_send_logical_size(xdg->res, xdg->width, xdg->height);
  }

  int version = wl_resource_get_version(xdg->res);

  if (initial && version >= ZXDG_OUTPUT_V1_NAME_SINCE_VERSION)
    zxdg_output_v1_send_name(xdg->res, output->physical.name);

  if (initial && version >= ZXDG_OUTPUT_V1_DESCRIPTION_SINCE_VERSION &&
      output->physical.model)
    zxdg_output_v1_send_description(xdg->res, output->physical.model);

  if (!position_changed && !size_changed)
    return;

  if (version < 3 ||
      (xdg->wl_output && wl_resource_get_version(xdg->wl_output) <
                             WL_OUTPUT_DONE_SINCE_VERSION)) {
    zxdg_output_v1_send_done(xdg->res);
  } else if (initial) {
    wl_output_send_done(xdg->wl_output);
  }
}

static void _xdg_output_get(struct wl_client *client, struct wl_resource *res,
                            uint32_t id, struct wl_resource *wl_output) {
  struct wl_resource *xdg_res = wl_resource_create(
      client, &zxdg_output_v1_interface, wl_resource_get_version(res), id);

  if (!xdg_res) {
    wl_client_post_no_memory(client);
    return;
  }

  struct vt_output_t *output = wl_resource_get_user_data(wl_output);
  wl_resource_set_implementation(xdg_res, &xdg_output_impl, NULL, NULL);

  if (!output)
    return;

  struct vt_xdg_output_t *xdg = calloc(1, sizeof(*xdg));

  if (!xdg) {
    wl_resource_post_no_memory(xdg_res);
    return;
  }

  xdg->res = xdg_res;
  xdg->wl_output = wl_output;
  xdg->wl_output_destroy.notify = _xdg_output_wl_output_destroy;
  wl_resource_add_destroy_listener(wl_output, &xdg->wl_output_destroy);
  wl_list_insert(&output->proto.xdg_outputs, &xdg->link);

  wl_resource_set_implementation(xdg_res, &xdg_output_impl, xdg,
                                 _xdg_output_unbind);
  _xdg_output_send_geometry(xdg, output, true);
}

static void _xdg_output_bind(struct wl_client *client, void *data,
                             uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &zxdg_output_manager_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &xdg_output_manager_impl, NULL, NULL);
}

bool vt_proto_xdg_output_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &zxdg_output_manager_v1_interface, 3,
                          NULL, _xdg_output_bind) != NULL;
}

void vt_proto_xdg_output_update(struct vt_output_t *output) {
  struct vt_xdg_output_t *xdg;

  wl_list_for_each(xdg, &output->proto.xdg_outputs, link) {
    /* version 3 needs its wl_output to finish each update */
    if (xdg->wl_output || wl_resource_get_version(xdg->res) < 3)
      _xdg_output_send_geometry(xdg, output, false);
  }
}

void vt_proto_xdg_output_fini(struct vt_output_t *output) {
  struct vt_xdg_output_t *xdg, *tmp;

  wl_list_for_each_safe(xdg, tmp, &output->proto.xdg_outputs, link) {
    wl_list_remove(&xdg->link);
    wl_list_init(&xdg->link);
  }
}
