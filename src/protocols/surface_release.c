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
#include "surface_release.h"
#include "src/core/buffer.h"
#include "src/core/content_update.h"
#include "src/core/core_types.h"

#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <unistd.h>
#include <wayland-server.h>

struct vt_surface_release_t {
  struct vt_buffer_release_t  release;
  struct vt_buffer_release_t *explicit_release;
  struct wl_list              callbacks;
  struct wl_event_source     *fence_source;
  int                         fence_fd;
  bool                        dmabuf;
};

struct vt_surface_release_callback_t {
  struct wl_resource          *res;
  struct vt_surface_release_t *group;
  struct wl_list               link;
};

static void _surface_release_stop_wait(struct vt_surface_release_t *group);

static void _surface_release_callback_destroy(struct wl_resource *res);

static void _surface_release_complete(struct vt_surface_release_t *group,
                                      bool                         failed);

static int _surface_release_fence_ready(int fd, uint32_t mask, void *data);

static void _surface_release_finish(struct vt_buffer_release_t *release,
                                    int                         fence_fd);

static bool _surface_release_needs_fence(struct vt_buffer_release_t *release);

static void _surface_release_destroy(struct vt_buffer_release_t *release);

static const struct vt_buffer_release_implementation_t release_impl = {
    .finish = _surface_release_finish,
    .destroy = _surface_release_destroy,
    .needs_release_fence = _surface_release_needs_fence,
};

static void _surface_release_stop_wait(struct vt_surface_release_t *group) {
  wl_event_source_remove(group->fence_source);
  group->fence_source = NULL;
  close(group->fence_fd);
  group->fence_fd = -1;
}

static void _surface_release_callback_destroy(struct wl_resource *res) {
  struct vt_surface_release_callback_t *callback =
      wl_resource_get_user_data(res);
  struct vt_surface_release_t *group = callback->group;
  wl_list_remove(&callback->link);
  free(callback);

  if (group && group->fence_source && wl_list_empty(&group->callbacks)) {
    _surface_release_stop_wait(group);
    struct vt_buffer_release_t *waiting = &group->release;
    vt_buffer_release_unref(&waiting);
  }
}

static void _surface_release_complete(struct vt_surface_release_t *group,
                                      bool                         failed) {
  struct vt_surface_release_callback_t *callback, *tmp;

  wl_list_for_each_safe(callback, tmp, &group->callbacks, link) {
    if (failed)
      wl_client_post_implementation_error(wl_resource_get_client(callback->res),
                                          "could not wait for buffer release");
    else
      wl_callback_send_done(callback->res, 0);

    wl_resource_destroy(callback->res);
  }
}

static int _surface_release_fence_ready(int fd, uint32_t mask, void *data) {
  (void)fd;
  struct vt_surface_release_t *group = data;
  _surface_release_stop_wait(group);
  _surface_release_complete(group, !(mask & WL_EVENT_READABLE));

  struct vt_buffer_release_t *waiting = &group->release;
  vt_buffer_release_unref(&waiting);
  return 0;
}

static void _surface_release_finish(struct vt_buffer_release_t *release,
                                    int                         fence_fd) {
  struct vt_surface_release_t *group = wl_container_of(release, group, release);

  if (group->explicit_release)
    vt_buffer_release_finish(group->explicit_release, fence_fd);

  if (wl_list_empty(&group->callbacks))
    return;

  struct pollfd fence = {.fd = fence_fd, .events = POLLIN};

  if (fence_fd < 0 || (poll(&fence, 1, 0) > 0 && (fence.revents & POLLIN))) {
    _surface_release_complete(group, false);
    return;
  }

  group->fence_fd = fcntl(fence_fd, F_DUPFD_CLOEXEC, 0);

  if (group->fence_fd >= 0) {
    group->fence_source = wl_event_loop_add_fd(
        release->comp->wl.evloop, group->fence_fd, WL_EVENT_READABLE,
        _surface_release_fence_ready, group);

    if (group->fence_source) {
      vt_buffer_release_ref(release);
      return;
    }

    close(group->fence_fd);
    group->fence_fd = -1;
  }

  _surface_release_complete(group, true);
}

static bool _surface_release_needs_fence(struct vt_buffer_release_t *release) {
  struct vt_surface_release_t *group = wl_container_of(release, group, release);
  return (group->dmabuf && !wl_list_empty(&group->callbacks)) ||
         vt_buffer_release_needs_fence(group->explicit_release);
}

static void _surface_release_destroy(struct vt_buffer_release_t *release) {
  struct vt_surface_release_t *group = wl_container_of(release, group, release);
  vt_proto_surface_release_clear(&group->callbacks);

  if (group->explicit_release)
    vt_buffer_release_unref(&group->explicit_release);

  free(group);
}

void vt_proto_surface_release_request(struct wl_client   *client,
                                      struct wl_resource *res, uint32_t id) {
  struct vt_surface_t                  *surf = wl_resource_get_user_data(res);
  struct vt_surface_release_callback_t *callback = calloc(1, sizeof(*callback));

  if (!callback) {
    wl_resource_post_no_memory(res);
    return;
  }

  callback->res = wl_resource_create(client, &wl_callback_interface, 1, id);

  if (!callback->res) {
    free(callback);
    wl_resource_post_no_memory(res);
    return;
  }

  wl_list_insert(surf->pending.release_callbacks.prev, &callback->link);
  wl_resource_set_implementation(callback->res, NULL, callback,
                                 _surface_release_callback_destroy);
}

bool vt_proto_surface_release_prepare(struct vt_content_update_t *cu) {
  struct wl_list *callbacks = &cu->state.release_callbacks;

  if (wl_list_empty(callbacks))
    return true;

  struct vt_surface_release_t *group = calloc(1, sizeof(*group));

  if (!group) {
    wl_resource_post_no_memory(cu->surf->res);
    return false;
  }

  struct vt_dmabuf_attr_t attr;
  group->dmabuf = vt_buffer_get_dmabuf(cu->state.buf, &attr);
  group->fence_fd = -1;
  group->explicit_release = cu->state.buffer_release;
  wl_list_init(&group->callbacks);
  wl_list_insert_list(&group->callbacks, callbacks);
  wl_list_init(callbacks);

  struct vt_surface_release_callback_t *callback;

  wl_list_for_each(callback, &group->callbacks, link) {
    callback->group = group;
  }

  vt_buffer_release_init_and_ref(&group->release, cu->surf->comp,
                                 &release_impl);
  cu->state.buffer_release = &group->release;
  return true;
}

void vt_proto_surface_release_clear(struct wl_list *callbacks) {
  struct vt_surface_release_callback_t *callback, *tmp;

  wl_list_for_each_safe(callback, tmp, callbacks, link) {
    wl_resource_destroy(callback->res);
  }
}
