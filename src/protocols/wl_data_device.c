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
#include "data_control.h"
#include "primary_selection.h"
#include "src/core/content_update.h"
#include "src/core/scene.h"
#include "src/core/surface.h"
#include "xdg_toplevel_drag.h"
#include <string.h>
#include <unistd.h>

#define ALL_ACTIONS                                                            \
  (WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY |                                    \
   WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE |                                    \
   WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK)

static struct vt_data_offer_t *_offer_create(struct wl_resource      *device,
                                             struct vt_data_source_t *source);

static bool _drag_icon_apply(struct vt_surface_t        *surf,
                             struct vt_content_update_t *cu);

static void _drag_icon_position(struct vt_seat_t *seat);

static void _drag_clear_focus(struct vt_seat_t *seat, bool dropped);

static void _drag_end(struct vt_seat_t *seat, bool drop);

static void _drag_offer_update_action(struct vt_data_offer_t *offer);

static void _drag_offer_finish(struct vt_data_offer_t *offer);

static void _create_data_source(struct wl_client   *client,
                                struct wl_resource *res, uint32_t id);

static void _get_data_device(struct wl_client *client, struct wl_resource *res,
                             uint32_t id, struct wl_resource *seat_resource);

static void _destroy_data_source(struct wl_resource *resource);

static void _unbind_data_device(struct wl_resource *resource);

static void _data_device_start_drag(struct wl_client   *client,
                                    struct wl_resource *res,
                                    struct wl_resource *source,
                                    struct wl_resource *origin,
                                    struct wl_resource *icon, uint32_t serial);

static void _data_device_set_selection(struct wl_client   *client,
                                       struct wl_resource *res,
                                       struct wl_resource *source_resource,
                                       uint32_t            serial);

static void _destroy_resource(struct wl_client   *client,
                              struct wl_resource *res);

static void _client_source_accept(struct vt_data_source_t *source,
                                  uint32_t serial, const char *mime_type);

static void _client_source_send(struct vt_data_source_t *source,
                                const char *mime_type, int32_t fd);

static void _client_source_cancel(struct vt_data_source_t *source);

static void _data_source_offer(struct wl_client   *client,
                               struct wl_resource *res, const char *type);

static void _data_source_set_actions(struct wl_client   *client,
                                     struct wl_resource *res,
                                     uint32_t            dnd_actions);

static void _manager_bind(struct wl_client *client, void *data,
                          uint32_t version, uint32_t id);

static void _offer_accept(struct wl_client *client, struct wl_resource *res,
                          uint32_t serial, const char *mime_type);

static void _offer_receive(struct wl_client *client, struct wl_resource *res,
                           const char *mime_type, int32_t fd);

static void _offer_finish(struct wl_client *client, struct wl_resource *res);

static void _offer_set_actions(struct wl_client   *client,
                               struct wl_resource *res, uint32_t actions,
                               uint32_t preferred_action);

static void _offer_unbind(struct wl_resource *res);

static void _selection_clear_offers(struct vt_seat_t *seat);

static void _selection_send_offer(struct vt_seat_t   *seat,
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

static const struct vt_surface_role_impl_t drag_icon_impl = {
    .type = VT_SURFACE_ROLE_DRAG_ICON,
    .apply = _drag_icon_apply,
};

static struct vt_data_offer_t *_offer_create(struct wl_resource      *device,
                                             struct vt_data_source_t *source) {
  struct vt_data_offer_t *offer = calloc(1, sizeof(*offer));

  if (!offer) {
    wl_resource_post_no_memory(device);
    return NULL;
  }

  struct wl_resource *res = wl_resource_create(
      wl_resource_get_client(device), &wl_data_offer_interface,
      wl_resource_get_version(device), 0);

  if (!res) {
    free(offer);
    wl_resource_post_no_memory(device);
    return NULL;
  }

  offer->source = source;
  offer->resource = res;
  wl_list_init(&offer->selection_link);
  wl_resource_set_implementation(res, &data_offer_interface, offer,
                                 _offer_unbind);
  wl_data_device_send_data_offer(device, res);

  char **type;

  wl_array_for_each(type, &source->mime_types) {
    wl_data_offer_send_offer(res, *type);
  }

  return offer;
}

static bool _drag_icon_apply(struct vt_surface_t        *surf,
                             struct vt_content_update_t *cu) {
  struct vt_seat_t *seat = surf->role.data;

  if (!seat || !cu->state.offset_set)
    return true;

  seat->drag.icon_x += cu->state.offset_x;
  seat->drag.icon_y += cu->state.offset_y;
  _drag_icon_position(seat);

  return true;
}

static void _drag_icon_position(struct vt_seat_t *seat) {
  if (!seat->drag.icon || !seat->drag.icon->scene_node)
    return;

  int64_t x = (int64_t)seat->pointer_x + seat->drag.icon_x;
  int64_t y = (int64_t)seat->pointer_y + seat->drag.icon_y;
  vt_scene_node_set_position(seat->drag.icon->scene_node,
                             VT_MAX(INT32_MIN, VT_MIN(INT32_MAX, x)),
                             VT_MAX(INT32_MIN, VT_MIN(INT32_MAX, y)));
}

static void _drag_clear_focus(struct vt_seat_t *seat, bool dropped) {
  if (seat->drag.device && !dropped)
    wl_data_device_send_leave(seat->drag.device);

  struct vt_data_source_t *source = seat->drag.source;

  if (source && source->offer && !dropped) {
    struct vt_data_offer_t *old = source->offer;
    old->source = NULL;
    source->offer = NULL;
    source->accept(source, 0, NULL);

    if (old->action && wl_resource_get_version(source->resource) >=
                           WL_DATA_SOURCE_ACTION_SINCE_VERSION)
      wl_data_source_send_action(source->resource,
                                 WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
  }

  seat->drag.device = NULL;
  seat->drag.target = NULL;
}

static void _drag_end(struct vt_seat_t *seat, bool drop) {
  struct vt_data_source_t *source = seat->drag.source;
  struct vt_data_offer_t  *offer = source ? source->offer : NULL;
  bool legacy = offer && wl_resource_get_version(offer->resource) < 3;
  bool valid =
      drop && seat->drag.device &&
      (!source || (offer && (legacy || offer->accepted) &&
                   offer->action != WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE));

  if (valid) {
    wl_data_device_send_drop(seat->drag.device);

    if (offer) {
      offer->dropped = true;

      if (wl_resource_get_version(source->resource) >=
          WL_DATA_SOURCE_DND_DROP_PERFORMED_SINCE_VERSION)
        wl_data_source_send_dnd_drop_performed(source->resource);
    }
  }

  bool placed = vt_proto_xdg_toplevel_drag_end(
      source, valid || (drop && seat->pointer_inside));
  _drag_clear_focus(seat, valid);

  if (!valid && source) {
    uint32_t version = wl_resource_get_version(source->resource);

    if (placed && version >= WL_DATA_SOURCE_DND_FINISHED_SINCE_VERSION) {
      /* the window can be dropped on the desktop without a data receiver */
      wl_data_source_send_dnd_drop_performed(source->resource);
      wl_data_source_send_dnd_finished(source->resource);
    } else {
      source->cancel(source);
    }
  }

  if (seat->drag.icon) {
    vt_scene_node_damage_whole(seat->comp, seat->drag.icon->scene_node);
    seat->drag.icon->role.data = NULL;
    vt_scene_invalidate_visibility(seat->comp);
  }

  memset(&seat->drag, 0, sizeof(seat->drag));
  vt_window_manager_repick_pointer(&seat->comp->wm);
}

static void _drag_offer_update_action(struct vt_data_offer_t *offer) {
  struct vt_data_source_t *source = offer->source;
  uint32_t                 actions = source->dnd_actions & offer->dnd_actions;
  uint32_t                 action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;

  if (actions & offer->preferred_dnd_action)
    action = offer->preferred_dnd_action;
  else if (actions)
    action = actions & (0u - actions);

  if (offer->action == action && offer->action_sent)
    return;

  offer->action_sent = true;
  offer->action = action;

  if (offer->dropped)
    return;

  if (wl_resource_get_version(offer->resource) >=
      WL_DATA_OFFER_ACTION_SINCE_VERSION)
    wl_data_offer_send_action(offer->resource, action);

  if (wl_resource_get_version(source->resource) >=
      WL_DATA_SOURCE_ACTION_SINCE_VERSION)
    wl_data_source_send_action(source->resource, action);
}

static void _drag_offer_finish(struct vt_data_offer_t *offer) {
  struct vt_data_source_t *source = offer->source;

  if (wl_resource_get_version(source->resource) >=
      WL_DATA_SOURCE_DND_FINISHED_SINCE_VERSION) {
    if (offer->in_ask)
      wl_data_source_send_action(source->resource, offer->action);

    wl_data_source_send_dnd_finished(source->resource);
  }

  source->offer = NULL;
  offer->source = NULL;
  offer->finished = true;
}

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
  source->toplevel_drag = NULL;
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

  vt_data_source_destroy(source);
}

static void _unbind_data_device(struct wl_resource *resource) {
  wl_list_remove(wl_resource_get_link(resource));
  struct vt_seat_t *seat = wl_resource_get_user_data(resource);

  if (seat && seat->drag.device == resource) {
    seat->drag.device = NULL;
    _drag_clear_focus(seat, false);
  }
}

static void _data_device_start_drag(struct wl_client   *client,
                                    struct wl_resource *res,
                                    struct wl_resource *source_res,
                                    struct wl_resource *origin_res,
                                    struct wl_resource *icon_res,
                                    uint32_t            serial) {
  struct vt_seat_t    *seat = wl_resource_get_user_data(res);
  struct vt_surface_t *origin = wl_resource_get_user_data(origin_res);

  if (!seat || !origin || seat->drag.origin ||
      seat->implicit_grab.origin != origin ||
      seat->implicit_grab.serial != serial)
    return;

  struct vt_data_source_t *source =
      source_res ? wl_resource_get_user_data(source_res) : NULL;

  if (source && source->seat) {
    wl_resource_post_error(res, WL_DATA_DEVICE_ERROR_USED_SOURCE,
                           "data source has already been used");
    return;
  }

  struct vt_surface_t *icon =
      icon_res ? wl_resource_get_user_data(icon_res) : NULL;

  if (icon && !vt_surface_set_role(icon, &drag_icon_impl, seat)) {
    wl_resource_post_error(res, WL_DATA_DEVICE_ERROR_ROLE,
                           "drag icon surface already has another role");
    return;
  }

  seat->drag.origin = origin;
  seat->drag.source = source;
  seat->drag.icon = icon;

  if (icon)
    vt_scene_invalidate_visibility(seat->comp);

  seat->drag.client = client;
  seat->drag.button = seat->implicit_grab.button;
  seat->implicit_grab.origin = NULL;

  if (source) {
    source->seat = seat;

    if (wl_resource_get_version(source->resource) <
        WL_DATA_SOURCE_SET_ACTIONS_SINCE_VERSION)
      source->dnd_actions = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
  }

  vt_seat_set_pointer_focus(seat, NULL, 0, 0);
  _drag_icon_position(seat);

  if (icon)
    vt_scene_node_damage_whole(seat->comp, icon->scene_node);

  vt_proto_wl_data_device_drag_motion(seat, vt_util_get_time_msec());
}

static void _data_device_set_selection(struct wl_client   *client,
                                       struct wl_resource *res,
                                       struct wl_resource *source_resource,
                                       uint32_t            serial) {
  struct vt_seat_t *seat = wl_resource_get_user_data(res);

  if (!seat || !vt_seat_validate_input_serial(seat, client, serial))
    return;

  if (seat->selection.have_serial &&
      (int32_t)(serial - seat->selection.serial) < 0)
    return;

  struct vt_data_source_t *source =
      source_resource ? wl_resource_get_user_data(source_resource) : NULL;
  /* GTK 3 can re-announce the current source after adding MIME types. */

  if (source && source->seat && source != seat->selection.source) {
    wl_resource_post_error(res, WL_DATA_DEVICE_ERROR_USED_SOURCE,
                           "data source has already been used");
    return;
  }

  if (source && (source->actions_set || source->toplevel_drag)) {
    wl_resource_post_error(source_resource, WL_DATA_SOURCE_ERROR_INVALID_SOURCE,
                           "a clipboard source cannot be reserved for a drag");
    return;
  }

  vt_proto_wl_data_device_set_selection(seat, source, serial);
}

static void _destroy_resource(struct wl_client   *client,
                              struct wl_resource *res) {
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
  struct vt_data_offer_t *offer = wl_resource_get_user_data(res);

  if (!offer->drag)
    return;

  if (offer->finished) {
    wl_resource_post_error(res, WL_DATA_OFFER_ERROR_INVALID_FINISH,
                           "drag has already finished");
    return;
  }

  struct vt_data_source_t *source = offer->source;

  if (!source || (offer->dropped && !offer->in_ask))
    return;

  if (mime_type && !vt_data_mime_types_contains(&source->mime_types, mime_type))
    mime_type = NULL;

  offer->accepted = mime_type != NULL;
  source->accept(source, serial, mime_type);
}

static void _offer_receive(struct wl_client *client, struct wl_resource *res,
                           const char *mime_type, int32_t fd) {
  (void)client;
  struct vt_data_offer_t *offer = wl_resource_get_user_data(res);

  if (offer->finished) {
    wl_resource_post_error(res, WL_DATA_OFFER_ERROR_INVALID_FINISH,
                           "drag has already finished");
  } else if (offer->source && vt_data_mime_types_contains(
                                  &offer->source->mime_types, mime_type)) {
    offer->source->send(offer->source, mime_type, fd);
    return;
  }

  close(fd);
}

static void _offer_finish(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  struct vt_data_offer_t *offer = wl_resource_get_user_data(res);

  if (!offer->drag || !offer->dropped || offer->finished || !offer->accepted ||
      offer->action == WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE ||
      offer->action == WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK) {
    wl_resource_post_error(res, WL_DATA_OFFER_ERROR_INVALID_FINISH,
                           "cannot finish this data offer");
    return;
  }

  if (offer->source)
    _drag_offer_finish(offer);
  else
    offer->finished = true;
}

static void _offer_set_actions(struct wl_client   *client,
                               struct wl_resource *res, uint32_t actions,
                               uint32_t preferred_action) {
  (void)client;
  struct vt_data_offer_t *offer = wl_resource_get_user_data(res);

  if (!offer->drag || offer->finished) {
    wl_resource_post_error(res, WL_DATA_OFFER_ERROR_INVALID_OFFER,
                           "cannot set actions on this data offer");
    return;
  }

  if (actions & ~ALL_ACTIONS) {
    wl_resource_post_error(res, WL_DATA_OFFER_ERROR_INVALID_ACTION_MASK,
                           "invalid action mask %u", actions);
    return;
  }

  if ((preferred_action & ~actions) ||
      (preferred_action & (preferred_action - 1))) {
    wl_resource_post_error(res, WL_DATA_OFFER_ERROR_INVALID_ACTION,
                           "invalid preferred action %u", preferred_action);
    return;
  }

  if (!offer->source || (offer->dropped && !offer->in_ask))
    return;

  if (offer->dropped &&
      (!preferred_action ||
       preferred_action == WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK ||
       !(preferred_action & offer->source->dnd_actions))) {
    wl_resource_post_error(res, WL_DATA_OFFER_ERROR_INVALID_ACTION,
                           "ask must be resolved to a supported action");
    return;
  }

  offer->dnd_actions = actions;
  offer->preferred_dnd_action = preferred_action;
  _drag_offer_update_action(offer);
}

static void _offer_unbind(struct wl_resource *res) {
  struct vt_data_offer_t *offer = wl_resource_get_user_data(res);

  if (offer->drag && offer->source) {
    struct vt_data_source_t *source = offer->source;

    if (offer->dropped && wl_resource_get_version(res) < 3) {
      _drag_offer_finish(offer);
    } else {
      source->offer = NULL;

      if (offer->dropped)
        source->cancel(source);
      else
        source->accept(source, 0, NULL);
    }
  }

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

static void _selection_send_offer(struct vt_seat_t   *seat,
                                  struct wl_resource *device) {
  struct vt_data_source_t *source = seat->selection.source;

  if (!source) {
    wl_data_device_send_selection(device, NULL);
    return;
  }

  struct vt_data_offer_t *offer = _offer_create(device, source);

  if (!offer)
    return;

  wl_list_insert(&seat->selection.offers, &offer->selection_link);
  wl_data_device_send_selection(device, offer->resource);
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

void vt_data_source_destroy(struct vt_data_source_t *source) {
  vt_proto_xdg_toplevel_drag_source_destroy(source);

  if (source->seat && source->seat->selection.source == source) {
    source->seat->selection.source = NULL;
    _selection_send_to_focus(source->seat);
    vt_proto_data_control_selection_changed(source->seat, false);
  }

  vt_proto_primary_selection_source_destroyed(source);

  if (source->offer) {
    source->offer->source = NULL;
    source->offer = NULL;
  }

  if (source->seat && source->seat->drag.source == source) {
    source->seat->drag.source = NULL;
    vt_proto_wl_data_device_drag_cancel(source->seat);
  }

  wl_signal_emit(&source->destroy_signal, source);

  vt_data_mime_types_finish(&source->mime_types);

  free(source);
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

bool vt_data_mime_types_contains(struct wl_array *mime_types,
                                 const char      *type) {
  char **entry;

  wl_array_for_each(entry, mime_types) {
    if (!strcmp(*entry, type))
      return true;
  }

  return false;
}

void vt_data_mime_types_finish(struct wl_array *mime_types) {
  char **entry;

  wl_array_for_each(entry, mime_types) { free(*entry); }

  wl_array_release(mime_types);
}

void vt_proto_wl_data_device_set_selection(struct vt_seat_t        *seat,
                                           struct vt_data_source_t *source,
                                           uint32_t                 serial) {
  struct vt_data_source_t *old = seat->selection.source;
  seat->selection.source = source;
  seat->selection.have_serial = true;
  seat->selection.serial = serial;

  if (source) {
    source->seat = seat;
    source->set_selection = true;
  }

  _selection_send_to_focus(seat);
  vt_proto_data_control_selection_changed(seat, false);

  if (old && old != source)
    old->cancel(old);
}

void vt_proto_wl_data_device_focus_changed(struct vt_seat_t *seat) {
  _selection_send_to_focus(seat);
}

void vt_proto_wl_data_device_drag_motion(struct vt_seat_t *seat,
                                         uint32_t          time) {
  _drag_icon_position(seat);
  struct vt_scene_node_t *excluded = vt_proto_xdg_toplevel_drag_move(seat);
  struct vt_surface_t    *target =
      seat->pointer_inside
             ? vt_scene_surface_at_except(seat->comp->scene, seat->pointer_x,
                                          seat->pointer_y, excluded)
             : NULL;

  if (target && !target->res)
    target = NULL;

  if (target != seat->drag.target || (target && !seat->drag.device)) {
    _drag_clear_focus(seat, false);

    if (!target)
      return;

    struct wl_client *client = wl_resource_get_client(target->res);

    if (!seat->drag.source && client != seat->drag.client)
      return;

    struct wl_resource *device;
    wl_resource_for_each(device, &seat->drag_resources) {
      if (wl_resource_get_client(device) != client)
        continue;

      struct vt_data_offer_t *offer = NULL;

      if (seat->drag.source) {
        offer = _offer_create(device, seat->drag.source);

        if (!offer)
          return;

        offer->drag = true;
        seat->drag.source->offer = offer;

        if (wl_resource_get_version(offer->resource) >=
            WL_DATA_OFFER_SOURCE_ACTIONS_SINCE_VERSION) {
          wl_data_offer_send_source_actions(offer->resource,
                                            seat->drag.source->dnd_actions);
        } else {
          offer->dnd_actions = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        }
      }

      const struct vt_box_t *box =
          vt_scene_node_get_global_bounds(target->scene_node);
      wl_data_device_send_enter(
          device, wl_display_next_serial(seat->comp->wl.dsp), target->res,
          wl_fixed_from_double(seat->pointer_x - box->x),
          wl_fixed_from_double(seat->pointer_y - box->y),
          offer ? offer->resource : NULL);

      if (offer)
        _drag_offer_update_action(offer);

      seat->drag.device = device;
      seat->drag.target = target;
      return;
    }

    return;
  }

  if (target && seat->drag.device) {
    const struct vt_box_t *box =
        vt_scene_node_get_global_bounds(target->scene_node);
    wl_data_device_send_motion(seat->drag.device, time,
                               wl_fixed_from_double(seat->pointer_x - box->x),
                               wl_fixed_from_double(seat->pointer_y - box->y));
  }
}

void vt_proto_wl_data_device_drag_release(struct vt_seat_t *seat) {
  struct vt_data_source_t *source = seat->drag.source;

  if (source && source->offer)
    source->offer->in_ask =
        source->offer->action == WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;

  _drag_end(seat, true);
}

void vt_proto_wl_data_device_drag_cancel(struct vt_seat_t *seat) {
  if (seat->drag.button < KEY_CNT)
    seat->consumed_buttons[seat->drag.button / 32] |=
        UINT32_C(1) << (seat->drag.button % 32);

  _drag_end(seat, false);
}

void vt_proto_wl_data_device_surface_unavailable(struct vt_seat_t    *seat,
                                                 struct vt_surface_t *surf) {
  if (seat->implicit_grab.origin == surf)
    seat->implicit_grab.origin = NULL;

  if (seat->drag.origin == surf) {
    vt_proto_wl_data_device_drag_cancel(seat);
  } else if (seat->drag.target == surf) {
    _drag_clear_focus(seat, false);
  }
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
