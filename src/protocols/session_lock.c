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

#include "session_lock.h"
#include "ext-session-lock-v1-server-protocol.h"
#include "idle_notify.h"
#include "src/core/content_update.h"
#include "src/core/core_types.h"
#include "src/core/output.h"
#include "src/core/scene.h"
#include "src/core/surface.h"
#include "vt_keybinds.h"
#include "vt_shell.h"
#include "wl_data_device.h"
#include "wl_subcompositor.h"

#include <stdlib.h>
#include <wayland-server.h>

struct vt_session_lock_configure_t {
  struct wl_list link;
  uint32_t       serial, width, height;
};

struct vt_session_lock_surface_t {
  struct wl_resource  *res;
  struct vt_surface_t *surf;
  struct vt_output_t  *output;
  struct wl_listener   surface_destroy;
  struct wl_list       configures;
  uint32_t             ack_width, ack_height;
};

static struct vt_surface_t *
_session_lock_surface_root(struct vt_surface_t *surf);

static void _session_lock_maybe_confirm(struct vt_compositor_t *comp);

static void _session_lock_repaint(struct vt_compositor_t *comp);

static void
_session_lock_configures_clear(struct vt_session_lock_surface_t *surface);

static void
_session_lock_surface_retire(struct vt_session_lock_surface_t *surface,
                             bool                              removed);

static void _session_lock_surface_destroyed(struct wl_listener *listener,
                                            void               *data);

static void _session_lock_configure(struct vt_session_lock_surface_t *surface);

static void _session_lock_destroy(struct wl_client   *client,
                                  struct wl_resource *res);

static void _session_lock_surface_unbind(struct wl_resource *res);

static bool _session_lock_surface_commit(struct vt_surface_t        *surf,
                                         struct vt_content_update_t *cu);

static void _session_lock_surface_mapping_changed(struct vt_surface_t *surf,
                                                  bool                 mapped);

static void _session_lock_surface_ack(struct wl_client   *client,
                                      struct wl_resource *res, uint32_t serial);

static void _session_lock_get_surface(struct wl_client   *client,
                                      struct wl_resource *res, uint32_t id,
                                      struct wl_resource *surface_resource,
                                      struct wl_resource *output_resource);

static void _session_lock_unbind(struct wl_resource *res);

static void _session_lock_destroy_request(struct wl_client   *client,
                                          struct wl_resource *res);

static void _session_lock_unlock(struct wl_client   *client,
                                 struct wl_resource *res);

static void _session_lock_start(struct wl_client   *client,
                                struct wl_resource *res, uint32_t id);

static void _session_lock_bind(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id);

static const struct vt_surface_role_impl_t lock_role = {
    .type = VT_SURFACE_ROLE_SESSION_LOCK,
    .commit = _session_lock_surface_commit,
    .mapping_changed = _session_lock_surface_mapping_changed,
};

static const struct ext_session_lock_surface_v1_interface surface_impl = {
    .destroy = _session_lock_destroy,
    .ack_configure = _session_lock_surface_ack,
};

static const struct ext_session_lock_v1_interface lock_impl = {
    .destroy = _session_lock_destroy_request,
    .get_lock_surface = _session_lock_get_surface,
    .unlock_and_destroy = _session_lock_unlock,
};

static const struct ext_session_lock_manager_v1_interface manager_impl = {
    .destroy = _session_lock_destroy,
    .lock = _session_lock_start,
};

static struct vt_surface_t *
_session_lock_surface_root(struct vt_surface_t *surf) {
  while (vt_surface_has_role(surf, VT_SURFACE_ROLE_SUBSURFACE)) {
    struct vt_subsurface_t *sub = surf->role.data;
    surf = sub ? sub->parent : NULL;
  }

  return surf;
}

static void _session_lock_maybe_confirm(struct vt_compositor_t *comp) {
  if (!comp->session_lock.resource || comp->session_lock.confirmed)
    return;

  struct vt_output_t *output;

  wl_list_for_each(output, &comp->outputs, link_global) {
    if (output->lock_presented_epoch != comp->session_lock.epoch)
      return;
  }

  comp->session_lock.confirmed = true;
  ext_session_lock_v1_send_locked(comp->session_lock.resource);
}

static void _session_lock_repaint(struct vt_compositor_t *comp) {
  vt_scene_invalidate_visibility(comp);
  struct vt_output_t *output;

  wl_list_for_each(output, &comp->outputs, link_global) {
    vt_output_damage_whole(output);
  }
}

static void
_session_lock_configures_clear(struct vt_session_lock_surface_t *surface) {
  struct vt_session_lock_configure_t *configure, *tmp;

  wl_list_for_each_safe(configure, tmp, &surface->configures, link) {
    wl_list_remove(&configure->link);
    free(configure);
  }
}

static void
_session_lock_surface_retire(struct vt_session_lock_surface_t *surface,
                             bool                              removed) {
  struct vt_surface_t *surf = surface->surf;

  if (!surf)
    return;

  struct vt_output_t *output = surface->output;
  struct vt_seat_t   *seat = surf->comp->seat;

  if (_session_lock_surface_root(seat->implicit_grab.origin) == surf)
    seat->implicit_grab.origin = NULL;

  if (_session_lock_surface_root(seat->kb_focus.surf) == surf)
    vt_seat_set_keyboard_focus(seat, NULL);

  surf->role.data = NULL;
  output->lock_surface = NULL;
  output->scene_cache_valid = false;
  surface->surf = NULL;
  surface->output = NULL;
  wl_list_remove(&surface->surface_destroy.link);
  _session_lock_configures_clear(surface);

  if (!removed) {
    vt_output_invalidate_layer_plan(output);
    vt_output_damage_whole(output);
  }

  vt_proto_idle_notify_visibility_changed(seat);
  vt_window_manager_repick_pointer(&surf->comp->wm);

  struct vt_output_t *other;

  wl_list_for_each(other, &surf->comp->outputs, link_global) {
    struct vt_surface_t *next = vt_proto_session_lock_output_surface(other);

    if (next && !seat->kb_focus.surf)
      vt_seat_set_keyboard_focus(seat, next);
  }
}

static void _session_lock_surface_destroyed(struct wl_listener *listener,
                                            void               *data) {
  (void)data;
  struct vt_session_lock_surface_t *surface =
      wl_container_of(listener, surface, surface_destroy);
  _session_lock_surface_retire(surface, false);
}

static void _session_lock_configure(struct vt_session_lock_surface_t *surface) {
  struct vt_session_lock_configure_t *configure = malloc(sizeof(*configure));

  if (!configure) {
    wl_resource_post_no_memory(surface->res);
    return;
  }

  configure->width = surface->output->logical_width;
  configure->height = surface->output->logical_height;
  configure->serial = wl_display_next_serial(surface->surf->comp->wl.dsp);
  wl_list_insert(surface->configures.prev, &configure->link);
  ext_session_lock_surface_v1_send_configure(
      surface->res, configure->serial, configure->width, configure->height);
}

static void _session_lock_destroy(struct wl_client   *client,
                                  struct wl_resource *res) {
  (void)client;
  wl_resource_destroy(res);
}

static void _session_lock_surface_unbind(struct wl_resource *res) {
  struct vt_session_lock_surface_t *surface = wl_resource_get_user_data(res);

  if (!surface)
    return;

  _session_lock_surface_retire(surface, false);
  free(surface);
}

static bool _session_lock_surface_commit(struct vt_surface_t        *surf,
                                         struct vt_content_update_t *cu) {
  struct vt_session_lock_surface_t *surface = surf->role.data;

  if (!surface)
    return true;

  if (!surface->ack_width || !surface->ack_height) {
    wl_resource_post_error(
        surface->res, EXT_SESSION_LOCK_SURFACE_V1_ERROR_COMMIT_BEFORE_FIRST_ACK,
        "lock surface has no acknowledged configure");
    return false;
  }

  if ((cu->state.buffer_attached && !cu->state.buf) ||
      (!cu->state.buffer_attached && !surf->committed_buffer_width)) {
    wl_resource_post_error(surface->res,
                           EXT_SESSION_LOCK_SURFACE_V1_ERROR_NULL_BUFFER,
                           "lock surface must have a buffer");
    return false;
  }

  if (cu->width != (int32_t)surface->ack_width ||
      cu->height != (int32_t)surface->ack_height) {
    wl_resource_post_error(
        surface->res, EXT_SESSION_LOCK_SURFACE_V1_ERROR_DIMENSIONS_MISMATCH,
        "lock surface size does not match its configure");
    return false;
  }

  return true;
}

static void _session_lock_surface_mapping_changed(struct vt_surface_t *surf,
                                                  bool                 mapped) {
  if (!mapped || !vt_proto_session_lock_surface_allowed(surf))
    return;

  struct vt_seat_t *seat = surf->comp->seat;

  if (!seat->kb_focus.surf)
    vt_seat_set_keyboard_focus(seat, surf);
}

static void _session_lock_surface_ack(struct wl_client   *client,
                                      struct wl_resource *res,
                                      uint32_t            serial) {
  (void)client;
  struct vt_session_lock_surface_t *surface = wl_resource_get_user_data(res);

  if (!surface || !surface->surf)
    return;

  struct vt_session_lock_configure_t *configure;

  wl_list_for_each(configure, &surface->configures, link) {
    if (configure->serial != serial)
      continue;

    surface->ack_width = configure->width;
    surface->ack_height = configure->height;

    while (!wl_list_empty(&surface->configures)) {
      struct vt_session_lock_configure_t *old =
          wl_container_of(surface->configures.next, old, link);
      bool last = old == configure;
      wl_list_remove(&old->link);
      free(old);

      if (last)
        break;
    }

    return;
  }

  wl_resource_post_error(res, EXT_SESSION_LOCK_SURFACE_V1_ERROR_INVALID_SERIAL,
                         "unknown or already acknowledged lock configure");
}

static void _session_lock_get_surface(struct wl_client   *client,
                                      struct wl_resource *res, uint32_t id,
                                      struct wl_resource *surface_resource,
                                      struct wl_resource *output_resource) {
  struct vt_compositor_t *comp = wl_resource_get_user_data(res);
  struct vt_surface_t    *surf = wl_resource_get_user_data(surface_resource);
  struct vt_output_t     *output = wl_resource_get_user_data(output_resource);
  bool active = comp->session_lock.resource == res && output && surf;

  if (active && surf->role.impl) {
    wl_resource_post_error(res, EXT_SESSION_LOCK_V1_ERROR_ROLE,
                           "surface already has a role");
    return;
  }

  if (active && (surf->pending.buf || surf->committed_buffer_width)) {
    wl_resource_post_error(res, EXT_SESSION_LOCK_V1_ERROR_ALREADY_CONSTRUCTED,
                           "surface already has a buffer");
    return;
  }

  if (active && output->lock_surface) {
    wl_resource_post_error(res, EXT_SESSION_LOCK_V1_ERROR_DUPLICATE_OUTPUT,
                           "output already has a lock surface");
    return;
  }

  struct wl_resource *resource =
      wl_resource_create(client, &ext_session_lock_surface_v1_interface,
                         wl_resource_get_version(res), id);

  if (!resource) {
    wl_resource_post_no_memory(res);
    return;
  }

  if (!active) {
    wl_resource_set_implementation(resource, &surface_impl, NULL, NULL);
    return;
  }

  struct vt_session_lock_surface_t *surface = calloc(1, sizeof(*surface));

  if (!surface) {
    wl_resource_post_no_memory(res);
    return;
  }

  surface->res = resource;
  surface->surf = surf;
  surface->output = output;
  output->lock_surface = surface;
  output->scene_cache_valid = false;
  wl_list_init(&surface->configures);
  vt_surface_set_role(surf, &lock_role, surface);
  wl_resource_set_implementation(resource, &surface_impl, surface,
                                 _session_lock_surface_unbind);
  surface->surface_destroy.notify = _session_lock_surface_destroyed;
  wl_resource_add_destroy_listener(surface_resource, &surface->surface_destroy);

  if (surf->scene_node->parent)
    vt_scene_node_remove_child(surf->scene_node->parent, surf->scene_node);

  vt_scene_node_set_position(surf->scene_node, output->x, output->y);
  _session_lock_configure(surface);
}

static void _session_lock_unbind(struct wl_resource *res) {
  struct vt_compositor_t *comp = wl_resource_get_user_data(res);

  if (comp->session_lock.resource != res)
    return;

  comp->session_lock.resource = NULL;
  comp->session_lock.confirmed = false;

  struct vt_output_t *output;

  wl_list_for_each(output, &comp->outputs, link_global) {
    if (output->lock_surface)
      _session_lock_surface_retire(output->lock_surface, false);
  }

  _session_lock_repaint(comp);
}

static void _session_lock_destroy_request(struct wl_client   *client,
                                          struct wl_resource *res) {
  (void)client;
  struct vt_compositor_t *comp = wl_resource_get_user_data(res);

  if (comp->session_lock.resource == res && comp->session_lock.confirmed) {
    wl_resource_post_error(res, EXT_SESSION_LOCK_V1_ERROR_INVALID_DESTROY,
                           "locked session requires unlock_and_destroy");
    return;
  }

  wl_resource_destroy(res);
}

static void _session_lock_unlock(struct wl_client   *client,
                                 struct wl_resource *res) {
  (void)client;
  struct vt_compositor_t *comp = wl_resource_get_user_data(res);

  if (comp->session_lock.resource != res || !comp->session_lock.confirmed) {
    wl_resource_post_error(res, EXT_SESSION_LOCK_V1_ERROR_INVALID_UNLOCK,
                           "session lock has not been confirmed");
    return;
  }

  vt_proto_wl_data_device_drag_cancel(comp->seat);
  comp->seat->implicit_grab.origin = NULL;
  wl_resource_destroy(res);
  comp->session_lock.active = false;
  struct vt_output_t *output;

  wl_list_for_each(output, &comp->outputs, link_global) {
    vt_proto_vt_shell_damage_whole(output);
  }

  vt_scene_invalidate_visibility(comp);
  vt_window_manager_repick_pointer(&comp->wm);
}

static void _session_lock_start(struct wl_client   *client,
                                struct wl_resource *res, uint32_t id) {
  struct vt_compositor_t *comp = wl_resource_get_user_data(res);
  struct wl_resource     *lock = wl_resource_create(
      client, &ext_session_lock_v1_interface, wl_resource_get_version(res), id);

  if (!lock) {
    wl_resource_post_no_memory(res);
    return;
  }

  wl_resource_set_implementation(lock, &lock_impl, comp, _session_lock_unbind);

  if (comp->session_lock.resource) {
    ext_session_lock_v1_send_finished(lock);
    return;
  }

  comp->session_lock.resource = lock;
  comp->session_lock.active = true;
  vt_proto_vt_shell_cancel_bindings(&comp->wm);
  vt_proto_vt_keybinds_release(comp->seat, 0);
  comp->session_lock.epoch++;

  struct vt_seat_t *seat = comp->seat;
  seat->implicit_grab.origin = NULL;
  vt_proto_wl_data_device_drag_cancel(seat);

  if (comp->wm.interaction.window)
    vt_window_manager_cancel_window_interaction(comp->wm.interaction.window);

  vt_window_manager_focus_window(&comp->wm, NULL);
  vt_seat_set_pointer_focus(seat, NULL, 0, 0);
  _session_lock_repaint(comp);
  _session_lock_maybe_confirm(comp);
}

static void _session_lock_bind(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id) {
  struct wl_resource *res = wl_resource_create(
      client, &ext_session_lock_manager_v1_interface, version, id);

  if (!res) {
    wl_client_post_no_memory(client);
    return;
  }

  wl_resource_set_implementation(res, &manager_impl, data, NULL);
}

bool vt_proto_session_lock_init(struct vt_compositor_t *comp) {
  return wl_global_create(comp->wl.dsp, &ext_session_lock_manager_v1_interface,
                          1, comp, _session_lock_bind) != NULL;
}

struct vt_surface_t *
vt_proto_session_lock_output_surface(struct vt_output_t *output) {
  struct vt_session_lock_surface_t *surface = output->lock_surface;

  if (!surface || !surface->surf || !surface->surf->mapped ||
      surface->surf->applied.width != (int32_t)output->logical_width ||
      surface->surf->applied.height != (int32_t)output->logical_height)
    return NULL;

  return surface->surf;
}

bool vt_proto_session_lock_surface_allowed(struct vt_surface_t *surf) {
  surf = _session_lock_surface_root(surf);

  if (!vt_surface_has_role(surf, VT_SURFACE_ROLE_SESSION_LOCK) ||
      !surf->role.data)
    return false;

  struct vt_session_lock_surface_t *surface = surf->role.data;
  return vt_proto_session_lock_output_surface(surface->output) == surf;
}

void vt_proto_session_lock_output_changed(struct vt_output_t *output,
                                          bool                removed) {
  struct vt_session_lock_surface_t *surface = output->lock_surface;

  if (removed) {
    if (surface)
      _session_lock_surface_retire(surface, true);

    _session_lock_maybe_confirm(output->backend->comp);
    return;
  }

  if (!surface)
    return;

  vt_scene_node_set_position(surface->surf->scene_node, output->x, output->y);
  _session_lock_configure(surface);
}

void vt_proto_session_lock_output_submitted(struct vt_output_t *output) {
  struct vt_compositor_t *comp = output->backend->comp;
  output->lock_submitted_epoch =
      comp->session_lock.active ? comp->session_lock.epoch : 0;
}

void vt_proto_session_lock_output_presented(struct vt_output_t *output) {
  if (!output->lock_submitted_epoch ||
      output->lock_presented_epoch == output->lock_submitted_epoch)
    return;

  output->lock_presented_epoch = output->lock_submitted_epoch;
  _session_lock_maybe_confirm(output->backend->comp);
}
