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

#include "keyboard_shortcuts_inhibit.h"
#include "keyboard-shortcuts-inhibit-unstable-v1-server-protocol.h"
#include "src/core/core_types.h"
#include "src/core/surface.h"

#include <stdlib.h>
#include <wayland-server.h>

struct vt_keyboard_inhibitor_t {
  struct wl_resource  *res;
  struct vt_surface_t *surf;
  struct vt_seat_t    *seat;
  bool                 active, suspended;
};

static void _keyboard_inhibit_destroy(struct wl_client   *client,
                                      struct wl_resource *res);

static void _keyboard_inhibit_unbind(struct wl_resource *res);

static void _keyboard_inhibit_update(struct vt_keyboard_inhibitor_t *inhibitor);

static void _keyboard_inhibit_get(struct wl_client   *client,
                                  struct wl_resource *res, uint32_t id,
                                  struct wl_resource *surface,
                                  struct wl_resource *seat_resource);

static void _keyboard_inhibit_bind(struct wl_client *client, void *data,
                                   uint32_t version, uint32_t id);

static const struct zwp_keyboard_shortcuts_inhibitor_v1_interface
    inhibitor_impl = {
        .destroy = _keyboard_inhibit_destroy,
};

static const struct zwp_keyboard_shortcuts_inhibit_manager_v1_interface
    manager_impl = {
        .destroy = _keyboard_inhibit_destroy,
        .inhibit_shortcuts = _keyboard_inhibit_get,
};

static void _keyboard_inhibit_destroy(struct wl_client   *client,
                                      struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _keyboard_inhibit_unbind(struct wl_resource *res) {
  struct vt_keyboard_inhibitor_t *inhibitor = wl_resource_get_user_data(res);

  if (!inhibitor)
    return;

  if (inhibitor->surf)
    inhibitor->surf->shortcuts_inhibitor = NULL;

  free(inhibitor);
}

static void
_keyboard_inhibit_update(struct vt_keyboard_inhibitor_t *inhibitor) {
  if (inhibitor->active || inhibitor->suspended ||
      inhibitor->seat->kb_focus.surf != inhibitor->surf ||
      !vt_surface_effectively_mapped(inhibitor->surf))
    return;

  inhibitor->active = true;
  zwp_keyboard_shortcuts_inhibitor_v1_send_active(inhibitor->res);
}

static void _keyboard_inhibit_get(struct wl_client   *client,
                                  struct wl_resource *res, uint32_t id,
                                  struct wl_resource *surface,
                                  struct wl_resource *seat_resource) {
  struct vt_surface_t *surf = wl_resource_get_user_data(surface);
  struct vt_seat_t    *seat = wl_resource_get_user_data(seat_resource);

  if (surf && seat && surf->shortcuts_inhibitor) {
    wl_resource_post_error(
        res, ZWP_KEYBOARD_SHORTCUTS_INHIBIT_MANAGER_V1_ERROR_ALREADY_INHIBITED,
        "surface already has a keyboard shortcuts inhibitor");
    return;
  }

  struct wl_resource *resource =
      wl_resource_create(client, &zwp_keyboard_shortcuts_inhibitor_v1_interface,
                         wl_resource_get_version(res), id);

  if (!resource) {
    wl_resource_post_no_memory(res);
    return;
  }

  if (!surf || !seat) {
    wl_resource_set_implementation(resource, &inhibitor_impl, NULL, NULL);
    return;
  }

  struct vt_keyboard_inhibitor_t *inhibitor = calloc(1, sizeof(*inhibitor));

  if (!inhibitor) {
    wl_resource_post_no_memory(res);
    return;
  }

  inhibitor->res = resource;
  inhibitor->surf = surf;
  inhibitor->seat = seat;
  surf->shortcuts_inhibitor = inhibitor;
  wl_resource_set_implementation(resource, &inhibitor_impl, inhibitor,
                                 _keyboard_inhibit_unbind);
  _keyboard_inhibit_update(inhibitor);
}

static void _keyboard_inhibit_bind(struct wl_client *client, void *data,
                                   uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *res = wl_resource_create(
      client, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, version,
      id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, NULL, NULL);
}

bool vt_proto_keyboard_shortcuts_inhibit_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp,
                          &zwp_keyboard_shortcuts_inhibit_manager_v1_interface,
                          1, NULL, _keyboard_inhibit_bind) != NULL;
}

bool vt_proto_keyboard_shortcuts_inhibit_active(struct vt_seat_t *seat) {
  struct vt_surface_t *surf = seat->kb_focus.surf;
  return surf && surf->shortcuts_inhibitor && surf->shortcuts_inhibitor->active;
}

bool vt_proto_keyboard_shortcuts_inhibit_toggle(struct vt_seat_t *seat) {
  struct vt_surface_t *surf = seat->kb_focus.surf;

  if (!surf || !surf->shortcuts_inhibitor)
    return false;

  struct vt_keyboard_inhibitor_t *inhibitor = surf->shortcuts_inhibitor;
  inhibitor->suspended = !inhibitor->suspended;

  if (inhibitor->suspended) {
    if (inhibitor->active) {
      inhibitor->active = false;
      zwp_keyboard_shortcuts_inhibitor_v1_send_inactive(inhibitor->res);
    }
  } else {
    _keyboard_inhibit_update(inhibitor);
  }

  return true;
}

void vt_proto_keyboard_shortcuts_inhibit_focus(struct vt_seat_t    *seat,
                                               struct vt_surface_t *old) {
  if (old && old->shortcuts_inhibitor)
    old->shortcuts_inhibitor->active = false;

  struct vt_surface_t *surf = seat->kb_focus.surf;

  if (surf && surf->shortcuts_inhibitor)
    _keyboard_inhibit_update(surf->shortcuts_inhibitor);
}

void vt_proto_keyboard_shortcuts_inhibit_surface_destroy(
    struct vt_surface_t *surf) {
  if (surf->shortcuts_inhibitor) {
    surf->shortcuts_inhibitor->surf = NULL;
    surf->shortcuts_inhibitor = NULL;
  }
}
