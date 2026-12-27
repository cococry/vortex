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

#include "idle_inhibit.h"
#include "idle-inhibit-unstable-v1-server-protocol.h"
#include "idle_notify.h"
#include "src/core/core_types.h"
#include "src/core/scene.h"
#include "src/core/surface.h"

#include <stdlib.h>
#include <wayland-server.h>

struct vt_idle_inhibitor_t {
  struct vt_surface_t *surf;
  struct wl_listener   surface_destroy;
  struct wl_list       link;
};

static void _idle_inhibit_destroy(struct wl_client   *client,
                                  struct wl_resource *res);

static void _idle_inhibit_detach(struct vt_idle_inhibitor_t *inhibitor);

static void _idle_inhibit_unbind(struct wl_resource *res);

static void _idle_inhibit_surface_destroy(struct wl_listener *listener,
                                          void               *data);

static void _idle_inhibit_create(struct wl_client   *client,
                                 struct wl_resource *res, uint32_t id,
                                 struct wl_resource *surface);

static void _idle_inhibit_bind(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id);

static struct wl_list _idle_inhibitors;

static const struct zwp_idle_inhibitor_v1_interface inhibitor_impl = {
    .destroy = _idle_inhibit_destroy,
};

static const struct zwp_idle_inhibit_manager_v1_interface manager_impl = {
    .destroy = _idle_inhibit_destroy,
    .create_inhibitor = _idle_inhibit_create,
};

static void _idle_inhibit_destroy(struct wl_client   *client,
                                  struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _idle_inhibit_detach(struct vt_idle_inhibitor_t *inhibitor) {
  if (!inhibitor->surf)
    return;

  struct vt_compositor_t *comp = inhibitor->surf->comp;
  inhibitor->surf = NULL;
  wl_list_remove(&inhibitor->surface_destroy.link);
  wl_list_remove(&inhibitor->link);
  vt_proto_idle_notify_visibility_changed(comp->seat);
}

static void _idle_inhibit_unbind(struct wl_resource *res) {
  struct vt_idle_inhibitor_t *inhibitor = wl_resource_get_user_data(res);

  if (!inhibitor)
    return;

  _idle_inhibit_detach(inhibitor);
  free(inhibitor);
}

static void _idle_inhibit_surface_destroy(struct wl_listener *listener,
                                          void               *data) {
  (void)data;
  struct vt_idle_inhibitor_t *inhibitor =
      wl_container_of(listener, inhibitor, surface_destroy);
  _idle_inhibit_detach(inhibitor);
}

static void _idle_inhibit_create(struct wl_client   *client,
                                 struct wl_resource *res, uint32_t id,
                                 struct wl_resource *surface) {
  struct wl_resource *resource =
      wl_resource_create(client, &zwp_idle_inhibitor_v1_interface,
                         wl_resource_get_version(res), id);

  if (!resource) {
    wl_resource_post_no_memory(res);
    return;
  }

  struct vt_surface_t *surf = wl_resource_get_user_data(surface);

  if (!surf) {
    wl_resource_set_implementation(resource, &inhibitor_impl, NULL, NULL);
    return;
  }

  struct vt_idle_inhibitor_t *inhibitor = calloc(1, sizeof(*inhibitor));

  if (!inhibitor) {
    wl_resource_post_no_memory(res);
    return;
  }

  inhibitor->surf = surf;
  inhibitor->surface_destroy.notify = _idle_inhibit_surface_destroy;
  wl_resource_add_destroy_listener(surface, &inhibitor->surface_destroy);
  wl_list_insert(&_idle_inhibitors, &inhibitor->link);
  wl_resource_set_implementation(resource, &inhibitor_impl, inhibitor,
                                 _idle_inhibit_unbind);
}

static void _idle_inhibit_bind(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &zwp_idle_inhibit_manager_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

bool vt_proto_idle_inhibit_init(struct vt_compositor_t *comp) {
  wl_list_init(&_idle_inhibitors);
  return wl_global_create(comp->wl.dsp, &zwp_idle_inhibit_manager_v1_interface,
                          1, NULL, _idle_inhibit_bind) != NULL;
}

bool vt_proto_idle_inhibit_active(struct vt_compositor_t *comp) {
  struct vt_idle_inhibitor_t *inhibitor;

  wl_list_for_each(inhibitor, &_idle_inhibitors, link) {
    if (inhibitor->surf->comp == comp &&
        vt_scene_surface_visible(inhibitor->surf))
      return true;
  }

  return false;
}
