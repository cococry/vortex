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

#include "pointer_gestures.h"
#include "pointer-gestures-unstable-v1-server-protocol.h"
#include "src/core/core_types.h"
#include "src/core/surface.h"

#include <stdlib.h>
#include <wayland-server.h>

struct vt_gesture_resource_t {
  struct wl_resource       *res;
  struct wl_listener        pointer_destroy;
  struct wl_list            link, active_link;
  enum vt_pointer_gesture_t type;
};

static void _gesture_destroy(struct wl_client *client, struct wl_resource *res);

static void _gesture_unbind(struct wl_resource *res);

static void _gesture_pointer_destroy(struct wl_listener *listener, void *data);

static void _gesture_get(struct wl_client *client, struct wl_resource *res,
                         uint32_t id, struct wl_resource *pointer_resource,
                         enum vt_pointer_gesture_t  type,
                         const struct wl_interface *interface,
                         const void                *impl);

static void _gesture_get_swipe(struct wl_client   *client,
                               struct wl_resource *res, uint32_t id,
                               struct wl_resource *pointer_resource);

static void _gesture_get_pinch(struct wl_client   *client,
                               struct wl_resource *res, uint32_t id,
                               struct wl_resource *pointer_resource);

static void _gesture_get_hold(struct wl_client *client, struct wl_resource *res,
                              uint32_t            id,
                              struct wl_resource *pointer_resource);

static void _gesture_bind(struct wl_client *client, void *data,
                          uint32_t version, uint32_t id);

static const struct zwp_pointer_gesture_swipe_v1_interface swipe_impl = {
    .destroy = _gesture_destroy,
};

static const struct zwp_pointer_gesture_pinch_v1_interface pinch_impl = {
    .destroy = _gesture_destroy,
};

static const struct zwp_pointer_gesture_hold_v1_interface hold_impl = {
    .destroy = _gesture_destroy,
};

static const struct zwp_pointer_gestures_v1_interface manager_impl = {
    .get_swipe_gesture = _gesture_get_swipe,
    .get_pinch_gesture = _gesture_get_pinch,
    .get_hold_gesture = _gesture_get_hold,
    .release = _gesture_destroy,
};

static void _gesture_destroy(struct wl_client   *client,
                             struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _gesture_unbind(struct wl_resource *res) {
  struct vt_gesture_resource_t *gesture = wl_resource_get_user_data(res);

  if (!gesture)
    return;

  wl_list_remove(&gesture->link);
  wl_list_remove(&gesture->active_link);
  wl_list_remove(&gesture->pointer_destroy.link);
  free(gesture);
}

static void _gesture_pointer_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct vt_gesture_resource_t *gesture =
      wl_container_of(listener, gesture, pointer_destroy);
  wl_list_remove(&gesture->link);
  wl_list_init(&gesture->link);
  wl_list_remove(&listener->link);
  wl_list_init(&listener->link);
}

static void _gesture_get(struct wl_client *client, struct wl_resource *res,
                         uint32_t id, struct wl_resource *pointer_resource,
                         enum vt_pointer_gesture_t  type,
                         const struct wl_interface *interface,
                         const void                *impl) {
  struct wl_resource *resource =
      wl_resource_create(client, interface, wl_resource_get_version(res), id);

  if (!resource) {
    wl_resource_post_no_memory(res);
    return;
  }

  struct vt_pointer_t *pointer = wl_resource_get_user_data(pointer_resource);

  if (!pointer) {
    wl_resource_set_implementation(resource, impl, NULL, NULL);
    return;
  }

  struct vt_gesture_resource_t *gesture = calloc(1, sizeof(*gesture));

  if (!gesture) {
    wl_resource_post_no_memory(res);
    return;
  }

  gesture->res = resource;
  gesture->type = type;
  gesture->pointer_destroy.notify = _gesture_pointer_destroy;
  wl_list_init(&gesture->active_link);
  wl_list_insert(&pointer->seat->gesture_objects, &gesture->link);
  wl_resource_add_destroy_listener(pointer_resource, &gesture->pointer_destroy);
  wl_resource_set_implementation(resource, impl, gesture, _gesture_unbind);
}

static void _gesture_get_swipe(struct wl_client   *client,
                               struct wl_resource *res, uint32_t id,
                               struct wl_resource *pointer_resource) {
  _gesture_get(client, res, id, pointer_resource, VT_POINTER_GESTURE_SWIPE,
               &zwp_pointer_gesture_swipe_v1_interface, &swipe_impl);
}

static void _gesture_get_pinch(struct wl_client   *client,
                               struct wl_resource *res, uint32_t id,
                               struct wl_resource *pointer_resource) {
  _gesture_get(client, res, id, pointer_resource, VT_POINTER_GESTURE_PINCH,
               &zwp_pointer_gesture_pinch_v1_interface, &pinch_impl);
}

static void _gesture_get_hold(struct wl_client *client, struct wl_resource *res,
                              uint32_t            id,
                              struct wl_resource *pointer_resource) {
  _gesture_get(client, res, id, pointer_resource, VT_POINTER_GESTURE_HOLD,
               &zwp_pointer_gesture_hold_v1_interface, &hold_impl);
}

static void _gesture_bind(struct wl_client *client, void *data,
                          uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &zwp_pointer_gestures_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

bool vt_proto_pointer_gestures_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &zwp_pointer_gestures_v1_interface, 3,
                          NULL, _gesture_bind) != NULL;
}

void vt_proto_pointer_gestures_begin(struct vt_seat_t         *seat,
                                     enum vt_pointer_gesture_t type,
                                     uint32_t time, uint32_t fingers) {
  if (!seat->ptr_focus.surf || !seat->ptr_focus.surf->res ||
      wl_list_empty(&seat->gesture_objects))
    return;

  if (!wl_list_empty(&seat->active_gestures))
    vt_proto_pointer_gestures_end(seat, time, true);

  struct wl_resource *surface = seat->ptr_focus.surf->res;
  uint32_t            serial = wl_display_next_serial(seat->comp->wl.dsp);
  struct vt_gesture_resource_t *gesture;

  wl_list_for_each(gesture, &seat->gesture_objects, link) {
    if (gesture->type != type ||
        wl_resource_get_client(gesture->res) != seat->ptr_focus.client)
      continue;

    if (type == VT_POINTER_GESTURE_SWIPE)
      zwp_pointer_gesture_swipe_v1_send_begin(gesture->res, serial, time,
                                              surface, fingers);
    else if (type == VT_POINTER_GESTURE_PINCH)
      zwp_pointer_gesture_pinch_v1_send_begin(gesture->res, serial, time,
                                              surface, fingers);
    else
      zwp_pointer_gesture_hold_v1_send_begin(gesture->res, serial, time,
                                             surface, fingers);

    wl_list_insert(&seat->active_gestures, &gesture->active_link);
  }
}

void vt_proto_pointer_gestures_update(struct vt_seat_t *seat, uint32_t time,
                                      double dx, double dy, double scale,
                                      double rotation) {
  if (wl_list_empty(&seat->active_gestures))
    return;

  wl_fixed_t x = wl_fixed_from_double(dx), y = wl_fixed_from_double(dy);
  struct vt_gesture_resource_t *gesture;

  wl_list_for_each(gesture, &seat->active_gestures, active_link) {
    if (gesture->type == VT_POINTER_GESTURE_SWIPE)
      zwp_pointer_gesture_swipe_v1_send_update(gesture->res, time, x, y);
    else if (gesture->type == VT_POINTER_GESTURE_PINCH)
      zwp_pointer_gesture_pinch_v1_send_update(gesture->res, time, x, y,
                                               wl_fixed_from_double(scale),
                                               wl_fixed_from_double(rotation));
  }
}

void vt_proto_pointer_gestures_end(struct vt_seat_t *seat, uint32_t time,
                                   bool cancelled) {
  if (wl_list_empty(&seat->active_gestures))
    return;

  uint32_t serial = wl_display_next_serial(seat->comp->wl.dsp);
  struct vt_gesture_resource_t *gesture, *tmp;

  wl_list_for_each_safe(gesture, tmp, &seat->active_gestures, active_link) {
    if (gesture->type == VT_POINTER_GESTURE_SWIPE)
      zwp_pointer_gesture_swipe_v1_send_end(gesture->res, serial, time,
                                            cancelled);
    else if (gesture->type == VT_POINTER_GESTURE_PINCH)
      zwp_pointer_gesture_pinch_v1_send_end(gesture->res, serial, time,
                                            cancelled);
    else
      zwp_pointer_gesture_hold_v1_send_end(gesture->res, serial, time,
                                           cancelled);

    wl_list_remove(&gesture->active_link);
    wl_list_init(&gesture->active_link);
  }
}
