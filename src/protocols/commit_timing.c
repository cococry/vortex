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
#define _SUBSYS_NAME    "VT_PROTO_COMMIT_TIMING"

#include "commit_timing.h"
#include "commit-timing-v1-server-protocol.h"
#include "src/core/content_update.h"
#include "src/core/core_types.h"

#include <limits.h>
#include <stdlib.h>
#include <time.h>
#include <wayland-server.h>

struct vt_commit_deadline_t {
  struct vt_content_update_constraint_t constraint;
  struct vt_content_update_t           *cu;
  struct wl_event_source               *timer;
  uint64_t                              sec;
  uint32_t                              nsec;
};

static void _timing_destroy(struct wl_client *client, struct wl_resource *res);

static void _timing_unbind(struct wl_resource *res);

static void _timing_set_timestamp(struct wl_client   *client,
                                  struct wl_resource *res, uint32_t sec_hi,
                                  uint32_t sec_lo, uint32_t nsec);

static void _timing_get(struct wl_client *client, struct wl_resource *res,
                        uint32_t id, struct wl_resource *surface);

static void _timing_bind(struct wl_client *client, void *data, uint32_t version,
                         uint32_t id);

static int _timing_delay(uint64_t sec, uint32_t nsec);

static void
_timing_constraint_destroy(struct vt_content_update_constraint_t *c);

static int _timing_timer(void *data);

static const struct wp_commit_timing_manager_v1_interface manager_impl = {
    .destroy = _timing_destroy,
    .get_timer = _timing_get,
};

static const struct wp_commit_timer_v1_interface timer_impl = {
    .destroy = _timing_destroy,
    .set_timestamp = _timing_set_timestamp,
};

static void _timing_destroy(struct wl_client *client, struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _timing_unbind(struct wl_resource *res) {
  struct vt_surface_t *surf = wl_resource_get_user_data(res);

  if (surf)
    surf->commit_timer = NULL;
}

static void _timing_set_timestamp(struct wl_client   *client,
                                  struct wl_resource *res, uint32_t sec_hi,
                                  uint32_t sec_lo, uint32_t nsec) {
  (void)client;
  struct vt_surface_t *surf = wl_resource_get_user_data(res);

  if (!surf) {
    wl_resource_post_error(res, WP_COMMIT_TIMER_V1_ERROR_SURFACE_DESTROYED,
                           "commit timer's surface has been destroyed");
    return;
  }

  if (nsec >= 1000000000) {
    wl_resource_post_error(res, WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP,
                           "invalid nanoseconds %u", nsec);
    return;
  }

  if (surf->pending.commit_timestamp_set) {
    wl_resource_post_error(res, WP_COMMIT_TIMER_V1_ERROR_TIMESTAMP_EXISTS,
                           "surface already has a pending commit timestamp");
    return;
  }

  surf->pending.commit_timestamp_set = true;
  surf->pending.commit_sec = ((uint64_t)sec_hi << 32) | sec_lo;
  surf->pending.commit_nsec = nsec;
}

static void _timing_get(struct wl_client *client, struct wl_resource *res,
                        uint32_t id, struct wl_resource *surface) {
  struct vt_surface_t *surf = wl_resource_get_user_data(surface);

  if (surf && surf->commit_timer) {
    wl_resource_post_error(
        res, WP_COMMIT_TIMING_MANAGER_V1_ERROR_COMMIT_TIMER_EXISTS,
        "surface already has a commit timer");
    return;
  }

  struct wl_resource *timer = wl_resource_create(
      client, &wp_commit_timer_v1_interface, wl_resource_get_version(res), id);

  if (!timer) {
    wl_resource_post_no_memory(res);
    return;
  }

  if (surf)
    surf->commit_timer = timer;

  wl_resource_set_implementation(timer, &timer_impl, surf, _timing_unbind);
}

static void _timing_bind(struct wl_client *client, void *data, uint32_t version,
                         uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &wp_commit_timing_manager_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

static int _timing_delay(uint64_t sec, uint32_t nsec) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);

  if (sec < (uint64_t)now.tv_sec)
    return 0;

  uint64_t seconds = sec - now.tv_sec;

  if (seconds > INT_MAX / 1000 + 1)
    return INT_MAX;

  int64_t nanos = (int64_t)seconds * INT64_C(1000000000) + nsec - now.tv_nsec;

  if (nanos <= 0)
    return 0;

  return VT_MIN(INT_MAX, (nanos + 999999) / 1000000);
}

static void
_timing_constraint_destroy(struct vt_content_update_constraint_t *c) {
  struct vt_commit_deadline_t *deadline =
      wl_container_of(c, deadline, constraint);
  wl_event_source_remove(deadline->timer);
  free(deadline);
}

static int _timing_timer(void *data) {
  struct vt_commit_deadline_t *deadline = data;
  int delay = _timing_delay(deadline->sec, deadline->nsec);

  if (delay > 0) {
    if (wl_event_source_timer_update(deadline->timer, delay) == 0)
      return 0;

    wl_client_post_implementation_error(
        wl_resource_get_client(deadline->cu->surf->res),
        "could not arm commit timer");
    vt_content_update_destroy(deadline->cu);
    return 0;
  }

  vt_content_update_resolve_constraint(deadline->cu, &deadline->constraint);
  _timing_constraint_destroy(&deadline->constraint);
  return 0;
}

bool vt_proto_commit_timing_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &wp_commit_timing_manager_v1_interface,
                          1, NULL, _timing_bind) != NULL;
}

bool vt_proto_commit_timing_constrain(struct vt_content_update_t *cu) {
  int delay = _timing_delay(cu->state.commit_sec, cu->state.commit_nsec);

  if (!delay)
    return true;

  struct vt_commit_deadline_t *deadline = calloc(1, sizeof(*deadline));

  if (!deadline)
    return false;

  deadline->timer = wl_event_loop_add_timer(cu->surf->comp->wl.evloop,
                                            _timing_timer, deadline);

  if (!deadline->timer) {
    free(deadline);
    return false;
  }

  deadline->constraint.destroy = _timing_constraint_destroy;
  deadline->cu = cu;
  deadline->sec = cu->state.commit_sec;
  deadline->nsec = cu->state.commit_nsec;

  if (wl_event_source_timer_update(deadline->timer, delay) < 0) {
    _timing_constraint_destroy(&deadline->constraint);
    return false;
  }

  VT_TRACE(cu->surf->comp->log, "Holding update %p for timestamp (%d ms).",
           (void *)cu, delay);
  vt_content_update_add_constraint(cu, &deadline->constraint);
  return true;
}

void vt_proto_commit_timing_surface_destroy(struct vt_surface_t *surf) {
  if (surf->commit_timer) {
    wl_resource_set_user_data(surf->commit_timer, NULL);
    surf->commit_timer = NULL;
  }
}
