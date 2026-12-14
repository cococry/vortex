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

#define _POSIX_C_SOURCE 200809L
#include "wl_data_device.h"
#include <string.h>
#include <unistd.h>

#define ALL_ACTIONS                                                            \
  (WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY |                                    \
   WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE |                                    \
   WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK)

static void _create_data_source(struct wl_client *client,
                                struct wl_resource *res, uint32_t id);

static void _get_data_device(struct wl_client *client, struct wl_resource *res,
                             uint32_t id, struct wl_resource *seat_resource);

static void _destroy_data_source(struct wl_resource *resource);

static void _unbind_data_device(struct wl_resource *resource);

static void _data_device_start_drag(struct wl_client *client,
                                    struct wl_resource *res,
                                    struct wl_resource *source,
                                    struct wl_resource *origin,
                                    struct wl_resource *icon, uint32_t serial);

static void _data_device_set_selection(struct wl_client *client,
                                       struct wl_resource *res,
                                       struct wl_resource *source_resource,
                                       uint32_t serial);

static void _destroy_resource(struct wl_client *client, struct wl_resource *res);

static void _client_source_accept(struct vt_data_source_t *source,
                                  uint32_t serial, const char *mime_type);

static void _client_source_send(struct vt_data_source_t *source,
                                const char *mime_type, int32_t fd);

static void _client_source_cancel(struct vt_data_source_t *source);

static void _data_source_offer(struct wl_client *client,
                               struct wl_resource *res, const char *type);

static void _data_source_set_actions(struct wl_client *client,
                                     struct wl_resource *res,
                                     uint32_t dnd_actions);

static void _manager_bind(struct wl_client *client, void *data, uint32_t version,
                          uint32_t id);

static void _offer_accept(struct wl_client *client, struct wl_resource *res,
                           uint32_t serial, const char *mime_type);

static void _offer_receive(struct wl_client *client, struct wl_resource *res,
                            const char *mime_type, int32_t fd);

static void _offer_finish(struct wl_client *client, struct wl_resource *res);

static void _offer_set_actions(struct wl_client *client, struct wl_resource *res,
                                uint32_t actions, uint32_t preferred_action);

static void _offer_unbind(struct wl_resource *res);

static void _selection_clear_offers(struct vt_seat_t *seat);

static void _selection_send_offer(struct vt_seat_t *seat,
                                  struct wl_resource *device);

static void _selection_send_to_focus(struct vt_seat_t *seat);

static const struct wl_data_device_manager_interface manager_interface = {
    .create_data_source = _create_data_source,
    .get_data_device = _get_data_device,
#ifdef WL_DATA_DEVICE_MANAGER_RELEASE_SINCE_VERSION
    .release = _destroy_resource,
#endif
};

static const struct wl_data_source_interface data_source_interface = {
    .offer = _data_source_offer,
    .destroy = _destroy_resource,
    .set_actions = _data_source_set_actions,
};

static const struct wl_data_device_interface data_device_interface = {
    .start_drag = _data_device_start_drag,
    .set_selection = _data_device_set_selection,
    .release = _destroy_resource,
};

static const struct wl_data_offer_interface data_offer_interface = {
    .accept = _offer_accept,
    .receive = _offer_receive,
    .destroy = _destroy_resource,
    .finish = _offer_finish,
    .set_actions = _offer_set_actions,
};

static void _create_data_source(struct wl_client   *client,
                                struct wl_resource *resource, uint32_t id) {
  struct vt_data_source_t *source;

  source = malloc(sizeof(*source));
  if (source == NULL) {
    wl_resource_post_no_memory(resource);
    return;
  }

  source->resource = wl_resource_create(client, &wl_data_source_interface,
                                        wl_resource_get_version(resource), id);
  if (source->resource == NULL) {
    free(source);
    wl_resource_post_no_memory(resource);
    return;
  }

  wl_signal_init(&source->destroy_signal);
  source->accept = _client_source_accept;
  source->send = _client_source_send;
  source->cancel = _client_source_cancel;
  source->offer = NULL;
  source->accepted = false;
  source->seat = NULL;
  source->actions_set = false;
  source->dnd_actions = 0;
  source->current_dnd_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
  source->compositor_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
  source->set_selection = false;

  wl_array_init(&source->mime_types);

  wl_resource_set_implementation(source->resource, &data_source_interface,
                                 source, _destroy_data_source);
}

static void _get_data_device(struct wl_client   *client,
                             struct wl_resource *manager_resource, uint32_t id,
                             struct wl_resource *seat_resource) {
  struct vt_seat_t   *seat = wl_resource_get_user_data(seat_resource);
  struct wl_resource *resource;

  resource = wl_resource_create(client, &wl_data_device_interface,
                                wl_resource_get_version(manager_resource), id);
  if (resource == NULL) {
    wl_resource_post_no_memory(manager_resource);
    return;
  }

  if (seat) {
    wl_list_insert(&seat->drag_resources, wl_resource_get_link(resource));
  } else {
    wl_list_init(wl_resource_get_link(resource));
  }

  wl_resource_set_implementation(resource, &data_device_interface, seat,
                                 _unbind_data_device);
  if (seat && seat->kb_focus.client == client)
    _selection_send_offer(seat, resource);
}

static void _destroy_data_source(struct wl_resource *resource) {
  struct vt_data_source_t *source = wl_resource_get_user_data(resource);

  if (source->set_selection && source->seat->selection.source == source) {
    source->seat->selection.source = NULL;
    _selection_send_to_focus(source->seat);
  }

  wl_signal_emit(&source->destroy_signal, source);

  vt_data_mime_types_finish(&source->mime_types);

  free(source);
}

static void _unbind_data_device(struct wl_resource *resource) {
  wl_list_remove(wl_resource_get_link(resource));
}

static void _data_device_start_drag(struct wl_client   *client,
                                   struct wl_resource *resource,
                                   struct wl_resource *source,
                                   struct wl_resource *origin,
                                   struct wl_resource *icon, uint32_t serial) {
  (void)client;
  (void)resource;
  (void)source;
  (void)origin;
  (void)icon;
  (void)serial;
}

static void _data_device_set_selection(struct wl_client *client,
                                       struct wl_resource *res,
                                       struct wl_resource *source_resource,
                                       uint32_t serial) {
  struct vt_seat_t *seat = wl_resource_get_user_data(res);
  if (!seat || !vt_seat_validate_input_serial(seat, client, serial))
    return;

  if (seat->selection.have_serial &&
      (int32_t)(serial - seat->selection.serial) < 0)
    return;

  struct vt_data_source_t *source =
      source_resource ? wl_resource_get_user_data(source_resource) : NULL;
  if (source && source->seat) {
    wl_resource_post_error(res, WL_DATA_DEVICE_ERROR_USED_SOURCE,
                           "data source has already been used");
    return;
  }

  if (source && source->actions_set) {
    wl_resource_post_error(source_resource, WL_DATA_SOURCE_ERROR_INVALID_SOURCE,
                           "a clipboard source cannot have drag actions");
    return;
  }

  struct vt_data_source_t *old = seat->selection.source;
  seat->selection.source = source;
  seat->selection.have_serial = true;
  seat->selection.serial = serial;
  if (source) {
    source->seat = seat;
    source->set_selection = true;
  }

  _selection_send_to_focus(seat);
  if (old)
    old->cancel(old);
}

static void _destroy_resource(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _client_source_accept(struct vt_data_source_t *source,
                                  uint32_t serial, const char *mime_type) {
  (void)serial;
  wl_data_source_send_target(source->resource, mime_type);
}

static void _client_source_send(struct vt_data_source_t *source,
                                const char *mime_type, int32_t fd) {
  wl_data_source_send_send(source->resource, mime_type, fd);
  close(fd);
}

static void _client_source_cancel(struct vt_data_source_t *source) {
  wl_data_source_send_cancelled(source->resource);
}

static void _data_source_offer(struct wl_client   *client,
                               struct wl_resource *resource, const char *type) {
  (void)client;
  struct vt_data_source_t *source = wl_resource_get_user_data(resource);
  if (!vt_data_mime_types_add(&source->mime_types, type))
    wl_resource_post_no_memory(resource);
}

static void _data_source_set_actions(struct wl_client   *client,
                                     struct wl_resource *resource,
                                     uint32_t            dnd_actions) {
  (void)client;
  struct vt_data_source_t *source = wl_resource_get_user_data(resource);

  if (source->actions_set) {
    wl_resource_post_error(source->resource,
                           WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK,
                           "cannot set actions more than once");
    return;
  }

  if (dnd_actions & ~ALL_ACTIONS) {
    wl_resource_post_error(source->resource,
                           WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK,
                           "invalid action mask %x", dnd_actions);
    return;
  }

  if (source->set_selection) {
    wl_resource_post_error(resource, WL_DATA_SOURCE_ERROR_INVALID_SOURCE,
                           "a clipboard source cannot have drag actions");
    return;
  }

  if (source->seat) {
    wl_resource_post_error(source->resource,
                           WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK,
                           "invalid action change after "
                           "wl_data_device.start_drag");
    return;
  }

  source->dnd_actions = dnd_actions;
  source->actions_set = true;
}

static void _manager_bind(struct wl_client *client, void *data,
                          uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *resource;

  resource = wl_resource_create(client, &wl_data_device_manager_interface,
                                version, id);
  if (resource == NULL) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(resource, &manager_interface, NULL, NULL);
}

static void _offer_accept(struct wl_client *client, struct wl_resource *res,
                           uint32_t serial, const char *mime_type) {
  (void)client;
  (void)res;
  (void)serial;
  (void)mime_type;
}

static void _offer_receive(struct wl_client *client, struct wl_resource *res,
                            const char *mime_type, int32_t fd) {
  (void)client;
  struct vt_data_offer_t *offer = wl_resource_get_user_data(res);
  if (offer->source &&
      vt_data_mime_types_contains(&offer->source->mime_types, mime_type)) {
    offer->source->send(offer->source, mime_type, fd);
    return;
  }

  close(fd);
}

static void _offer_finish(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  wl_resource_post_error(res, WL_DATA_OFFER_ERROR_INVALID_FINISH,
                         "cannot finish a clipboard offer");
}

static void _offer_set_actions(struct wl_client *client, struct wl_resource *res,
                                uint32_t actions, uint32_t preferred_action) {
  (void)client;
  (void)actions;
  (void)preferred_action;
  wl_resource_post_error(res, WL_DATA_OFFER_ERROR_INVALID_OFFER,
                         "cannot set actions on a clipboard offer");
}

static void _offer_unbind(struct wl_resource *res) {
  struct vt_data_offer_t *offer = wl_resource_get_user_data(res);
  wl_list_remove(&offer->selection_link);

  free(offer);
}

static void _selection_clear_offers(struct vt_seat_t *seat) {
  struct vt_data_offer_t *offer, *tmp;
  wl_list_for_each_safe(offer, tmp, &seat->selection.offers, selection_link) {
    offer->source = NULL;
    wl_list_remove(&offer->selection_link);
    wl_list_init(&offer->selection_link);
  }
}

static void _selection_send_offer(struct vt_seat_t *seat,
                                  struct wl_resource *device) {
  struct vt_data_source_t *source = seat->selection.source;
  if (!source) {
    wl_data_device_send_selection(device, NULL);
    return;
  }

  struct vt_data_offer_t *offer = calloc(1, sizeof(*offer));
  if (!offer) {
    wl_resource_post_no_memory(device);
    return;
  }

  struct wl_resource *res = wl_resource_create(
      wl_resource_get_client(device), &wl_data_offer_interface,
      wl_resource_get_version(device), 0);
  if (!res) {
    free(offer);
    wl_resource_post_no_memory(device);
    return;
  }

  offer->source = source;
  offer->resource = res;
  wl_list_insert(&seat->selection.offers, &offer->selection_link);
  wl_resource_set_implementation(res, &data_offer_interface, offer,
                                 _offer_unbind);
  wl_data_device_send_data_offer(device, res);

  char **type;
  wl_array_for_each(type, &source->mime_types) {
    wl_data_offer_send_offer(res, *type);
  }

  wl_data_device_send_selection(device, res);
}

static void _selection_send_to_focus(struct vt_seat_t *seat) {
  _selection_clear_offers(seat);
  if (!seat->kb_focus.client)
    return;

  struct wl_resource *device;
  wl_resource_for_each(device, &seat->drag_resources) {
    if (wl_resource_get_client(device) == seat->kb_focus.client)
      _selection_send_offer(seat, device);
  }
}

bool vt_data_mime_types_add(struct wl_array *mime_types, const char *type) {
  char *copy = strdup(type);
  if (!copy)
    return false;

  char **entry = wl_array_add(mime_types, sizeof(*entry));
  if (!entry) {
    free(copy);
    return false;
  }

  *entry = copy;
  return true;
}

bool vt_data_mime_types_contains(struct wl_array *mime_types, const char *type) {
  char **entry;
  wl_array_for_each(entry, mime_types) {
    if (!strcmp(*entry, type))
      return true;
  }

  return false;
}

void vt_data_mime_types_finish(struct wl_array *mime_types) {
  char **entry;
  wl_array_for_each(entry, mime_types) {
    free(*entry);
  }

  wl_array_release(mime_types);
}

void vt_proto_wl_data_device_focus_changed(struct vt_seat_t *seat) {
  _selection_send_to_focus(seat);
}

bool vt_proto_wl_data_device_init(struct vt_compositor_t *comp) {
#ifdef WL_DATA_DEVICE_MANAGER_RELEASE_SINCE_VERSION
  const int version = 4;
#else
  const int version = 3;
#endif
  return wl_global_create(comp->wl.dsp, &wl_data_device_manager_interface,
                          version, NULL, _manager_bind) != NULL;
}
