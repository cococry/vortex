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

#include "data_control.h"
#include "ext-data-control-v1-server-protocol.h"
#include "primary_selection.h"
#include "src/core/core_types.h"
#include "wl_data_device.h"

#include <stdlib.h>
#include <unistd.h>
#include <wayland-server.h>

struct vt_data_control_offer_t;

struct vt_data_control_device_t {
  struct wl_resource             *res;
  struct vt_seat_t               *seat;
  struct wl_list                  link;
  struct vt_data_control_offer_t *offers[2];
};

struct vt_data_control_offer_t {
  struct wl_resource              *res;
  struct vt_data_control_device_t *device;
  struct vt_data_source_t         *source;
  bool                             primary;
};

static void _data_control_destroy(struct wl_client   *client,
                                  struct wl_resource *res);

static void _data_control_clear_offer(struct vt_data_control_device_t *device,
                                      bool                             primary);

static void _data_control_device_unbind(struct wl_resource *res);

static void _data_control_offer_unbind(struct wl_resource *res);

static void _data_control_offer_receive(struct wl_client   *client,
                                        struct wl_resource *res,
                                        const char *type, int32_t fd);

static void _data_control_source_unbind(struct wl_resource *res);

static void _data_control_source_offer(struct wl_client   *client,
                                       struct wl_resource *res,
                                       const char         *type);

static void _data_control_source_send(struct vt_data_source_t *source,
                                      const char *type, int32_t fd);

static void _data_control_source_cancel(struct vt_data_source_t *source);

static void _data_control_send_offer(struct vt_data_control_device_t *device,
                                     bool                             primary);

static void _data_control_set(struct wl_resource *res,
                              struct wl_resource *source_res, bool primary);

static void _data_control_set_selection(struct wl_client   *client,
                                        struct wl_resource *res,
                                        struct wl_resource *source_res);

static void _data_control_set_primary(struct wl_client   *client,
                                      struct wl_resource *res,
                                      struct wl_resource *source_res);

static void _data_control_create_source(struct wl_client   *client,
                                        struct wl_resource *res, uint32_t id);

static void _data_control_get_device(struct wl_client   *client,
                                     struct wl_resource *res, uint32_t id,
                                     struct wl_resource *seat_resource);

static void _data_control_bind(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id);

static const struct ext_data_control_offer_v1_interface offer_impl = {
    .receive = _data_control_offer_receive,
    .destroy = _data_control_destroy,
};

static const struct ext_data_control_source_v1_interface source_impl = {
    .offer = _data_control_source_offer,
    .destroy = _data_control_destroy,
};

static const struct ext_data_control_device_v1_interface device_impl = {
    .set_selection = _data_control_set_selection,
    .destroy = _data_control_destroy,
    .set_primary_selection = _data_control_set_primary,
};

static const struct ext_data_control_manager_v1_interface manager_impl = {
    .create_data_source = _data_control_create_source,
    .get_data_device = _data_control_get_device,
    .destroy = _data_control_destroy,
};

static void _data_control_destroy(struct wl_client   *client,
                                  struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _data_control_clear_offer(struct vt_data_control_device_t *device,
                                      bool primary) {
  struct vt_data_control_offer_t *offer = device->offers[primary];

  if (!offer)
    return;

  offer->source = NULL;
  offer->device = NULL;
  device->offers[primary] = NULL;
}

static void _data_control_device_unbind(struct wl_resource *res) {
  struct vt_data_control_device_t *device = wl_resource_get_user_data(res);
  _data_control_clear_offer(device, false);
  _data_control_clear_offer(device, true);
  wl_list_remove(&device->link);
  free(device);
}

static void _data_control_offer_unbind(struct wl_resource *res) {
  struct vt_data_control_offer_t *offer = wl_resource_get_user_data(res);

  if (offer->device)
    offer->device->offers[offer->primary] = NULL;

  free(offer);
}

static void _data_control_offer_receive(struct wl_client   *client,
                                        struct wl_resource *res,
                                        const char *type, int32_t fd) {
  (void)client;
  struct vt_data_control_offer_t *offer = wl_resource_get_user_data(res);

  if (offer->source &&
      vt_data_mime_types_contains(&offer->source->mime_types, type)) {
    offer->source->send(offer->source, type, fd);
    return;
  }

  close(fd);
}

static void _data_control_source_unbind(struct wl_resource *res) {
  vt_data_source_destroy(wl_resource_get_user_data(res));
}

static void _data_control_source_offer(struct wl_client   *client,
                                       struct wl_resource *res,
                                       const char         *type) {
  (void)client;
  struct vt_data_source_t *source = wl_resource_get_user_data(res);

  if (source->seat) {
    wl_resource_post_error(res, EXT_DATA_CONTROL_SOURCE_V1_ERROR_INVALID_OFFER,
                           "data source has already been used");
    return;
  }

  if (!vt_data_mime_types_add(&source->mime_types, type))
    wl_resource_post_no_memory(res);
}

static void _data_control_source_send(struct vt_data_source_t *source,
                                      const char *type, int32_t fd) {
  ext_data_control_source_v1_send_send(source->resource, type, fd);
  close(fd);
}

static void _data_control_source_cancel(struct vt_data_source_t *source) {
  ext_data_control_source_v1_send_cancelled(source->resource);
}

static void _data_control_send_offer(struct vt_data_control_device_t *device,
                                     bool                             primary) {
  _data_control_clear_offer(device, primary);
  struct vt_data_source_t *source = primary
                                        ? device->seat->primary_selection.source
                                        : device->seat->selection.source;
  struct wl_resource      *res = NULL;

  if (source) {
    struct vt_data_control_offer_t *offer = malloc(sizeof(*offer));

    if (!offer) {
      wl_resource_post_no_memory(device->res);
      return;
    }

    res = wl_resource_create(wl_resource_get_client(device->res),
                             &ext_data_control_offer_v1_interface,
                             wl_resource_get_version(device->res), 0);

    if (!res) {
      free(offer);
      wl_resource_post_no_memory(device->res);
      return;
    }

    *offer = (struct vt_data_control_offer_t){
        .res = res, .device = device, .source = source, .primary = primary};
    device->offers[primary] = offer;
    wl_resource_set_implementation(res, &offer_impl, offer,
                                   _data_control_offer_unbind);
    ext_data_control_device_v1_send_data_offer(device->res, res);
    char **type;

    wl_array_for_each(type, &source->mime_types) {
      ext_data_control_offer_v1_send_offer(res, *type);
    }
  }

  if (primary)
    ext_data_control_device_v1_send_primary_selection(device->res, res);
  else
    ext_data_control_device_v1_send_selection(device->res, res);
}

static void _data_control_set(struct wl_resource *res,
                              struct wl_resource *source_res, bool primary) {
  struct vt_data_control_device_t *device = wl_resource_get_user_data(res);

  if (!device->seat)
    return;

  struct vt_data_source_t *source =
      source_res ? wl_resource_get_user_data(source_res) : NULL;

  if (source && source->seat) {
    wl_resource_post_error(res, EXT_DATA_CONTROL_DEVICE_V1_ERROR_USED_SOURCE,
                           "data source has already been used");
    return;
  }

  struct vt_seat_t *seat = device->seat;
  uint32_t          serial = wl_display_next_serial(seat->comp->wl.dsp);

  if (primary)
    vt_proto_primary_selection_set(seat, source, serial);
  else
    vt_proto_wl_data_device_set_selection(seat, source, serial);
}

static void _data_control_set_selection(struct wl_client   *client,
                                        struct wl_resource *res,
                                        struct wl_resource *source_res) {
  (void)client;
  _data_control_set(res, source_res, false);
}

static void _data_control_set_primary(struct wl_client   *client,
                                      struct wl_resource *res,
                                      struct wl_resource *source_res) {
  (void)client;
  _data_control_set(res, source_res, true);
}

static void _data_control_create_source(struct wl_client   *client,
                                        struct wl_resource *res, uint32_t id) {
  struct vt_data_source_t *source = calloc(1, sizeof(*source));

  if (!source) {
    wl_resource_post_no_memory(res);
    return;
  }

  source->resource =
      wl_resource_create(client, &ext_data_control_source_v1_interface,
                         wl_resource_get_version(res), id);

  if (!source->resource) {
    free(source);
    wl_resource_post_no_memory(res);
    return;
  }

  wl_signal_init(&source->destroy_signal);
  wl_array_init(&source->mime_types);
  source->send = _data_control_source_send;
  source->cancel = _data_control_source_cancel;
  wl_resource_set_implementation(source->resource, &source_impl, source,
                                 _data_control_source_unbind);
}

static void _data_control_get_device(struct wl_client   *client,
                                     struct wl_resource *res, uint32_t id,
                                     struct wl_resource *seat_resource) {
  struct vt_data_control_device_t *device = calloc(1, sizeof(*device));

  if (!device) {
    wl_resource_post_no_memory(res);
    return;
  }

  device->res =
      wl_resource_create(client, &ext_data_control_device_v1_interface,
                         wl_resource_get_version(res), id);

  if (!device->res) {
    free(device);
    wl_resource_post_no_memory(res);
    return;
  }

  wl_list_init(&device->link);
  device->seat = wl_resource_get_user_data(seat_resource);
  wl_resource_set_implementation(device->res, &device_impl, device,
                                 _data_control_device_unbind);

  if (!device->seat) {
    ext_data_control_device_v1_send_finished(device->res);
    return;
  }

  wl_list_insert(&device->seat->data_control_devices, &device->link);
  _data_control_send_offer(device, false);
  _data_control_send_offer(device, true);
}

static void _data_control_bind(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &ext_data_control_manager_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

bool vt_proto_data_control_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &ext_data_control_manager_v1_interface,
                          1, NULL, _data_control_bind) != NULL;
}

void vt_proto_data_control_selection_changed(struct vt_seat_t *seat,
                                             bool              primary) {
  struct vt_data_control_device_t *device;

  wl_list_for_each(device, &seat->data_control_devices, link) {
    _data_control_send_offer(device, primary);
  }
}
