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

#include "relative_pointer.h"
#include "relative-pointer-unstable-v1-server-protocol.h"
#include "src/core/core_types.h"

#include <stdlib.h>
#include <wayland-server.h>

struct vt_relative_pointer_t {
  struct wl_resource *res;
  struct wl_listener  pointer_destroy;
  struct wl_list      link;
};

static void _relative_pointer_destroy(struct wl_client   *client,
                                      struct wl_resource *res);

static void _relative_pointer_unbind(struct wl_resource *res);

static void _relative_pointer_base_destroy(struct wl_listener *listener,
                                           void               *data);

static void _relative_pointer_get(struct wl_client   *client,
                                  struct wl_resource *res, uint32_t id,
                                  struct wl_resource *pointer_resource);

static void _relative_pointer_bind(struct wl_client *client, void *data,
                                   uint32_t version, uint32_t id);

static const struct zwp_relative_pointer_v1_interface relative_pointer_impl = {
    .destroy = _relative_pointer_destroy,
};

static const struct zwp_relative_pointer_manager_v1_interface manager_impl = {
    .destroy = _relative_pointer_destroy,
    .get_relative_pointer = _relative_pointer_get,
};

static void _relative_pointer_destroy(struct wl_client   *client,
                                      struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _relative_pointer_unbind(struct wl_resource *res) {
  struct vt_relative_pointer_t *relative = wl_resource_get_user_data(res);

  if (!relative)
    return;

  wl_list_remove(&relative->link);
  wl_list_remove(&relative->pointer_destroy.link);
  free(relative);
}

static void _relative_pointer_base_destroy(struct wl_listener *listener,
                                           void               *data) {
  (void)data;
  struct vt_relative_pointer_t *relative =
      wl_container_of(listener, relative, pointer_destroy);
  wl_list_remove(&relative->link);
  wl_list_init(&relative->link);
  wl_list_remove(&listener->link);
  wl_list_init(&listener->link);
}

static void _relative_pointer_get(struct wl_client   *client,
                                  struct wl_resource *res, uint32_t id,
                                  struct wl_resource *pointer_resource) {
  struct wl_resource *relative_resource =
      wl_resource_create(client, &zwp_relative_pointer_v1_interface,
                         wl_resource_get_version(res), id);

  if (!relative_resource) {
    wl_resource_post_no_memory(res);
    return;
  }

  struct vt_pointer_t *pointer = wl_resource_get_user_data(pointer_resource);

  if (!pointer) {
    wl_resource_set_implementation(relative_resource, &relative_pointer_impl,
                                   NULL, NULL);
    return;
  }

  struct vt_relative_pointer_t *relative = calloc(1, sizeof(*relative));

  if (!relative) {
    wl_resource_post_no_memory(res);
    return;
  }

  relative->res = relative_resource;
  relative->pointer_destroy.notify = _relative_pointer_base_destroy;
  wl_resource_add_destroy_listener(pointer_resource,
                                   &relative->pointer_destroy);
  wl_list_insert(&pointer->seat->relative_pointers, &relative->link);
  wl_resource_set_implementation(relative_resource, &relative_pointer_impl,
                                 relative, _relative_pointer_unbind);
}

static void _relative_pointer_bind(struct wl_client *client, void *data,
                                   uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &zwp_relative_pointer_manager_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

bool vt_proto_relative_pointer_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp,
                          &zwp_relative_pointer_manager_v1_interface, 1, NULL,
                          _relative_pointer_bind) != NULL;
}

void vt_proto_relative_pointer_motion(struct vt_seat_t *seat,
                                      uint64_t time_usec, wl_fixed_t dx,
                                      wl_fixed_t dy,
                                      wl_fixed_t unaccelerated_dx,
                                      wl_fixed_t unaccelerated_dy) {
  if (!seat || !seat->ptr_focus.client)
    return;

  struct vt_relative_pointer_t *relative;

  wl_list_for_each(relative, &seat->relative_pointers, link) {
    if (wl_resource_get_client(relative->res) == seat->ptr_focus.client)
      zwp_relative_pointer_v1_send_relative_motion(
          relative->res, time_usec >> 32, time_usec, dx, dy, unaccelerated_dx,
          unaccelerated_dy);
  }
}
