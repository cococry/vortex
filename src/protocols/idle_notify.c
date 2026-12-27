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
#include "idle_notify.h"
#include "ext-idle-notify-v1-server-protocol.h"
#include "idle_inhibit.h"
#include "src/core/core_types.h"

#include <limits.h>
#include <stdlib.h>
#include <time.h>
#include <wayland-server.h>

struct vt_idle_notification_t {
  struct wl_resource     *res;
  struct vt_seat_t       *seat;
  struct wl_list          link;
  struct wl_event_source *timer;
  uint64_t                created;
  uint32_t                timeout;
  bool                    input_only;
};

static uint64_t _idle_notify_now(void);

static void _idle_notify_destroy(struct wl_client   *client,
                                 struct wl_resource *res);

static void _idle_notify_unbind(struct wl_resource *res);

static void _idle_notify_arm(struct vt_idle_notification_t *notification,
                             uint64_t                       remaining);

static int _idle_notify_timer(void *data);

static void _idle_notify_recheck(void *data);

static void _idle_notify_create(struct wl_client   *client,
                                struct wl_resource *res, uint32_t id,
                                uint32_t            timeout,
                                struct wl_resource *seat_resource,
                                bool                input_only);

static void _idle_notify_get(struct wl_client *client, struct wl_resource *res,
                             uint32_t id, uint32_t timeout,
                             struct wl_resource *seat_resource);

#ifdef EXT_IDLE_NOTIFIER_V1_GET_INPUT_IDLE_NOTIFICATION_SINCE_VERSION
static void _idle_notify_get_input(struct wl_client   *client,
                                   struct wl_resource *res, uint32_t id,
                                   uint32_t            timeout,
                                   struct wl_resource *seat_resource);
#endif

static void _idle_notify_bind(struct wl_client *client, void *data,
                              uint32_t version, uint32_t id);

static const struct ext_idle_notification_v1_interface notification_impl = {
    .destroy = _idle_notify_destroy,
};

static const struct ext_idle_notifier_v1_interface notifier_impl = {
    .destroy = _idle_notify_destroy,
    .get_idle_notification = _idle_notify_get,
#ifdef EXT_IDLE_NOTIFIER_V1_GET_INPUT_IDLE_NOTIFICATION_SINCE_VERSION
    .get_input_idle_notification = _idle_notify_get_input,
#endif
};

static uint64_t _idle_notify_now(void) {
  struct timespec time;
  clock_gettime(CLOCK_MONOTONIC, &time);
  return (uint64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static void _idle_notify_destroy(struct wl_client   *client,
                                 struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _idle_notify_unbind(struct wl_resource *res) {
  struct vt_idle_notification_t *notification = wl_resource_get_user_data(res);

  if (!notification)
    return;

  wl_list_remove(&notification->link);
  wl_event_source_remove(notification->timer);
  free(notification);
}

static void _idle_notify_arm(struct vt_idle_notification_t *notification,
                             uint64_t                       remaining) {
  /* zero disarms the timer, so send immediate notifications on the next tick */
  int delay = VT_MIN(VT_MAX(remaining, 1), INT_MAX);

  if (wl_event_source_timer_update(notification->timer, delay) < 0)
    wl_client_post_implementation_error(
        wl_resource_get_client(notification->res), "could not arm idle timer");
}

static int _idle_notify_timer(void *data) {
  struct vt_idle_notification_t *notification = data;
  struct vt_seat_t              *seat = notification->seat;
  uint64_t                       now = _idle_notify_now();
  uint64_t last = VT_MAX(seat->idle.last_activity, notification->created);
  uint64_t elapsed = now - last;

  if (elapsed < notification->timeout) {
    _idle_notify_arm(notification, notification->timeout - elapsed);
    return 0;
  }

  if (!notification->input_only && vt_proto_idle_inhibit_active(seat->comp)) {
    wl_list_remove(&notification->link);
    wl_list_insert(&seat->idle.inhibited, &notification->link);
    return 0;
  }

  wl_list_remove(&notification->link);
  wl_list_insert(&seat->idle.idled, &notification->link);
  ext_idle_notification_v1_send_idled(notification->res);

  return 0;
}

static void _idle_notify_recheck(void *data) {
  struct vt_seat_t *seat = data;
  seat->idle.recheck = NULL;

  if (wl_list_empty(&seat->idle.inhibited) ||
      vt_proto_idle_inhibit_active(seat->comp))
    return;

  uint64_t                       now = _idle_notify_now();
  struct vt_idle_notification_t *notification, *tmp;

  wl_list_for_each_safe(notification, tmp, &seat->idle.inhibited, link) {
    uint64_t last = VT_MAX(seat->idle.last_activity, notification->created);
    uint64_t elapsed = now - last;
    wl_list_remove(&notification->link);

    if (elapsed < notification->timeout) {
      wl_list_insert(&seat->idle.waiting, &notification->link);
      _idle_notify_arm(notification, notification->timeout - elapsed);
    } else {
      wl_list_insert(&seat->idle.idled, &notification->link);
      ext_idle_notification_v1_send_idled(notification->res);
    }
  }
}

static void _idle_notify_create(struct wl_client   *client,
                                struct wl_resource *res, uint32_t id,
                                uint32_t            timeout,
                                struct wl_resource *seat_resource,
                                bool                input_only) {
  struct wl_resource *notification_res =
      wl_resource_create(client, &ext_idle_notification_v1_interface,
                         wl_resource_get_version(res), id);

  if (!notification_res) {
    wl_resource_post_no_memory(res);
    return;
  }

  struct vt_seat_t *seat = wl_resource_get_user_data(seat_resource);

  if (!seat) {
    wl_resource_set_implementation(notification_res, &notification_impl, NULL,
                                   NULL);
    return;
  }

  struct vt_idle_notification_t *notification =
      calloc(1, sizeof(*notification));

  if (!notification) {
    wl_resource_post_no_memory(res);
    return;
  }

  notification->timer = wl_event_loop_add_timer(
      seat->comp->wl.evloop, _idle_notify_timer, notification);

  if (!notification->timer) {
    free(notification);
    wl_resource_post_no_memory(res);
    return;
  }

  notification->res = notification_res;
  notification->seat = seat;
  notification->created = _idle_notify_now();
  notification->timeout = timeout;
  notification->input_only = input_only;
  wl_list_insert(&seat->idle.waiting, &notification->link);

  wl_resource_set_implementation(notification_res, &notification_impl,
                                 notification, _idle_notify_unbind);
  _idle_notify_arm(notification, timeout);
}

static void _idle_notify_get(struct wl_client *client, struct wl_resource *res,
                             uint32_t id, uint32_t timeout,
                             struct wl_resource *seat_resource) {
  _idle_notify_create(client, res, id, timeout, seat_resource, false);
}

#ifdef EXT_IDLE_NOTIFIER_V1_GET_INPUT_IDLE_NOTIFICATION_SINCE_VERSION
static void _idle_notify_get_input(struct wl_client   *client,
                                   struct wl_resource *res, uint32_t id,
                                   uint32_t            timeout,
                                   struct wl_resource *seat_resource) {
  _idle_notify_create(client, res, id, timeout, seat_resource, true);
}
#endif

static void _idle_notify_bind(struct wl_client *client, void *data,
                              uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res =
      wl_resource_create(client, &ext_idle_notifier_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &notifier_impl, NULL, NULL);
}

bool vt_proto_idle_notify_init(struct vt_compositor_t *comp) {
#ifdef EXT_IDLE_NOTIFIER_V1_GET_INPUT_IDLE_NOTIFICATION_SINCE_VERSION
  const int version = 2;
#else
  const int version = 1;
#endif
  return wl_global_create(comp->wl.dsp, &ext_idle_notifier_v1_interface,
                          version, NULL, _idle_notify_bind) != NULL;
}

void vt_proto_idle_notify_activity(struct vt_seat_t *seat) {
  if (!seat->idle.waiting.next ||
      (wl_list_empty(&seat->idle.waiting) && wl_list_empty(&seat->idle.idled) &&
       wl_list_empty(&seat->idle.inhibited)))
    return;

  /* pending timers check this timestamp when they fire */
  seat->idle.last_activity = _idle_notify_now();

  struct vt_idle_notification_t *notification, *tmp;

  wl_list_for_each_safe(notification, tmp, &seat->idle.idled, link) {
    wl_list_remove(&notification->link);
    wl_list_insert(&seat->idle.waiting, &notification->link);
    ext_idle_notification_v1_send_resumed(notification->res);
    _idle_notify_arm(notification, notification->timeout);
  }
}

void vt_proto_idle_notify_visibility_changed(struct vt_seat_t *seat) {
  if (!seat || !seat->idle.inhibited.next ||
      wl_list_empty(&seat->idle.inhibited) || seat->idle.recheck)
    return;

  seat->idle.recheck =
      wl_event_loop_add_idle(seat->comp->wl.evloop, _idle_notify_recheck, seat);
}
