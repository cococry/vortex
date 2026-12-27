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

#include "primary_selection.h"
#include "data_control.h"
#include "primary-selection-unstable-v1-server-protocol.h"
#include "src/core/core_types.h"
#include "wl_data_device.h"

#include <stdlib.h>
#include <unistd.h>
#include <wayland-server.h>

#define PRIMARY_SELECTION_SERIAL_MAX_AGE_MS 5000

struct vt_primary_selection_offer_t {
  struct vt_data_source_t *source;
  struct wl_list           link;
};

static void _primary_destroy(struct wl_client *client, struct wl_resource *res);

static void _primary_clear_offers(struct vt_seat_t *seat);

static void _primary_source_unbind(struct wl_resource *res);

static void _primary_source_offer(struct wl_client   *client,
                                  struct wl_resource *res, const char *mime);

static void _primary_source_send(struct vt_data_source_t *source,
                                 const char *mime, int32_t fd);

static void _primary_source_cancel(struct vt_data_source_t *source);

static void _primary_offer_unbind(struct wl_resource *res);

static void _primary_offer_receive(struct wl_client   *client,
                                   struct wl_resource *res, const char *mime,
                                   int fd);

static void _primary_offer_send(struct vt_seat_t   *seat,
                                struct wl_resource *device);

static void _primary_send_to_focus(struct vt_seat_t *seat);

static void _primary_set_selection(struct wl_client   *client,
                                   struct wl_resource *res,
                                   struct wl_resource *source, uint32_t serial);

static void _primary_device_unbind(struct wl_resource *res);

static void _primary_get_device(struct wl_client   *client,
                                struct wl_resource *res, uint32_t id,
                                struct wl_resource *seat_resource);

static void _primary_create_source(struct wl_client   *client,
                                   struct wl_resource *res, uint32_t id);

static void _primary_bind(struct wl_client *client, void *data,
                          uint32_t version, uint32_t id);

static const struct zwp_primary_selection_device_manager_v1_interface
    manager_impl = {
        .create_source = _primary_create_source,
        .get_device = _primary_get_device,
        .destroy = _primary_destroy,
};

static const struct zwp_primary_selection_device_v1_interface device_impl = {
    .set_selection = _primary_set_selection,
    .destroy = _primary_destroy,
};

static const struct zwp_primary_selection_source_v1_interface source_impl = {
    .offer = _primary_source_offer,
    .destroy = _primary_destroy,
};

static const struct zwp_primary_selection_offer_v1_interface offer_impl = {
    .receive = _primary_offer_receive,
    .destroy = _primary_destroy,
};

static void _primary_destroy(struct wl_client   *client,
                             struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _primary_clear_offers(struct vt_seat_t *seat) {
  struct vt_primary_selection_offer_t *offer, *tmp;

  wl_list_for_each_safe(offer, tmp, &seat->primary_selection.offers, link) {
    offer->source = NULL;
    wl_list_remove(&offer->link);
    wl_list_init(&offer->link);
  }
}

static void _primary_source_unbind(struct wl_resource *res) {
  vt_data_source_destroy(wl_resource_get_user_data(res));
}

static void _primary_source_offer(struct wl_client   *client,
                                  struct wl_resource *res, const char *mime) {
  (void)client;
  struct vt_data_source_t *source = wl_resource_get_user_data(res);

  if (!vt_data_mime_types_add(&source->mime_types, mime))
    wl_resource_post_no_memory(res);
}

static void _primary_source_send(struct vt_data_source_t *source,
                                 const char *mime, int32_t fd) {
  zwp_primary_selection_source_v1_send_send(source->resource, mime, fd);
  close(fd);
}

static void _primary_source_cancel(struct vt_data_source_t *source) {
  zwp_primary_selection_source_v1_send_cancelled(source->resource);
}

static void _primary_offer_unbind(struct wl_resource *res) {
  struct vt_primary_selection_offer_t *offer = wl_resource_get_user_data(res);
  wl_list_remove(&offer->link);
  free(offer);
}

static void _primary_offer_receive(struct wl_client   *client,
                                   struct wl_resource *res, const char *mime,
                                   int fd) {
  (void)client;
  struct vt_primary_selection_offer_t *offer = wl_resource_get_user_data(res);

  if (offer->source &&
      vt_data_mime_types_contains(&offer->source->mime_types, mime)) {
    offer->source->send(offer->source, mime, fd);
    return;
  }

  close(fd);
}

static void _primary_offer_send(struct vt_seat_t   *seat,
                                struct wl_resource *device) {
  struct vt_data_source_t *source = seat->primary_selection.source;

  if (!source) {
    zwp_primary_selection_device_v1_send_selection(device, NULL);
    return;
  }

  struct vt_primary_selection_offer_t *offer = calloc(1, sizeof(*offer));

  if (!offer) {
    wl_resource_post_no_memory(device);
    return;
  }

  struct wl_resource *res = wl_resource_create(
      wl_resource_get_client(device), &zwp_primary_selection_offer_v1_interface,
      wl_resource_get_version(device), 0);

  if (!res) {
    free(offer);
    wl_resource_post_no_memory(device);
    return;
  }

  offer->source = source;
  wl_list_insert(&seat->primary_selection.offers, &offer->link);
  wl_resource_set_implementation(res, &offer_impl, offer,
                                 _primary_offer_unbind);
  zwp_primary_selection_device_v1_send_data_offer(device, res);

  char **type;

  wl_array_for_each(type, &source->mime_types) {
    zwp_primary_selection_offer_v1_send_offer(res, *type);
  }

  zwp_primary_selection_device_v1_send_selection(device, res);
}

static void _primary_send_to_focus(struct vt_seat_t *seat) {
  _primary_clear_offers(seat);

  if (!seat->kb_focus.client)
    return;

  struct wl_resource *device;
  wl_resource_for_each(device, &seat->primary_selection.devices) {
    if (wl_resource_get_client(device) == seat->kb_focus.client)
      _primary_offer_send(seat, device);
  }
}

static void _primary_set_selection(struct wl_client   *client,
                                   struct wl_resource *res,
                                   struct wl_resource *source,
                                   uint32_t            serial) {
  struct vt_seat_t *seat = wl_resource_get_user_data(res);

  if (!seat || !vt_seat_validate_input_serial_age(
                   seat, client, serial, vt_util_get_time_msec(),
                   PRIMARY_SELECTION_SERIAL_MAX_AGE_MS))
    return;

  if (seat->primary_selection.have_serial &&
      (int32_t)(serial - seat->primary_selection.serial) < 0)
    return;

  struct vt_data_source_t *replacement =
      source ? wl_resource_get_user_data(source) : NULL;

  if (replacement && replacement->seat)
    return;

  vt_proto_primary_selection_set(seat, replacement, serial);
}

static void _primary_device_unbind(struct wl_resource *res) {
  wl_list_remove(wl_resource_get_link(res));
}

static void _primary_get_device(struct wl_client   *client,
                                struct wl_resource *res, uint32_t id,
                                struct wl_resource *seat_resource) {
  struct vt_seat_t   *seat = wl_resource_get_user_data(seat_resource);
  struct wl_resource *device =
      wl_resource_create(client, &zwp_primary_selection_device_v1_interface,
                         wl_resource_get_version(res), id);

  if (!device) {
    wl_resource_post_no_memory(res);
    return;
  }

  struct wl_list *link = wl_resource_get_link(device);
  wl_list_init(link);

  if (seat)
    wl_list_insert(&seat->primary_selection.devices, link);

  wl_resource_set_implementation(device, &device_impl, seat,
                                 _primary_device_unbind);

  if (seat && seat->kb_focus.client == client)
    _primary_offer_send(seat, device);
}

static void _primary_create_source(struct wl_client   *client,
                                   struct wl_resource *res, uint32_t id) {
  struct vt_data_source_t *source = calloc(1, sizeof(*source));

  if (!source) {
    wl_resource_post_no_memory(res);
    return;
  }

  source->resource =
      wl_resource_create(client, &zwp_primary_selection_source_v1_interface,
                         wl_resource_get_version(res), id);

  if (!source->resource) {
    free(source);
    wl_resource_post_no_memory(res);
    return;
  }

  wl_signal_init(&source->destroy_signal);
  wl_array_init(&source->mime_types);
  source->send = _primary_source_send;
  source->cancel = _primary_source_cancel;
  wl_resource_set_implementation(source->resource, &source_impl, source,
                                 _primary_source_unbind);
}

static void _primary_bind(struct wl_client *client, void *data,
                          uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &zwp_primary_selection_device_manager_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

bool vt_proto_primary_selection_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp,
                          &zwp_primary_selection_device_manager_v1_interface, 1,
                          NULL, _primary_bind) != NULL;
}

void vt_proto_primary_selection_focus_changed(struct vt_seat_t *seat,
                                              struct wl_client *old_client) {
  if (old_client) {
    struct wl_resource *device;
    wl_resource_for_each(device, &seat->primary_selection.devices) {
      if (wl_resource_get_client(device) == old_client)
        zwp_primary_selection_device_v1_send_selection(device, NULL);
    }
  }

  _primary_send_to_focus(seat);
}

void vt_proto_primary_selection_set(struct vt_seat_t        *seat,
                                    struct vt_data_source_t *source,
                                    uint32_t                 serial) {
  struct vt_data_source_t *old = seat->primary_selection.source;
  seat->primary_selection.have_serial = true;
  seat->primary_selection.serial = serial;
  seat->primary_selection.source = source;

  if (source)
    source->seat = seat;

  _primary_send_to_focus(seat);
  vt_proto_data_control_selection_changed(seat, true);

  if (old)
    old->cancel(old);
}

void vt_proto_primary_selection_source_destroyed(
    struct vt_data_source_t *source) {
  struct vt_seat_t *seat = source->seat;

  if (!seat || seat->primary_selection.source != source)
    return;

  seat->primary_selection.source = NULL;
  _primary_send_to_focus(seat);
  vt_proto_data_control_selection_changed(seat, true);
}
