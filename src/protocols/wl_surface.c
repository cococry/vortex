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

#include "wl_surface.h"
#include "commit_timing.h"
#include "fifo.h"
#include "fractional_scale.h"
#include "pixman.h"
#include "src/core/buffer.h"
#include "src/core/buffer_orchestrator.h"
#include "src/core/content_update.h"
#include "src/core/output.h"
#include "src/core/profiling.h"
#include "src/core/scene.h"
#include "src/core/surface.h"
#include "src/core/util.h"
#include "src/input/wl_seat.h"
#include "src/protocols/keyboard_shortcuts_inhibit.h"
#include "src/protocols/pointer_constraints.h"
#include "src/protocols/presentation.h"
#include "src/protocols/surface_outputs.h"
#include "src/protocols/surface_release.h"
#include "src/protocols/text_input.h"
#include "src/protocols/viewporter.h"
#include "src/protocols/wl_data_device.h"
#include "src/protocols/wl_subcompositor.h"
#include "src/protocols/xdg_decoration.h"
#include "src/render/renderer.h"
#include <assert.h>
#include <stdbool.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <wayland-util.h>

#define _SUBSYS_NAME "SURFACE"

static void _wl_surface_attach(struct wl_client   *client,
                               struct wl_resource *resource,
                               struct wl_resource *buffer, int32_t x,
                               int32_t y);

static void _wl_surface_commit(struct wl_client   *client,
                               struct wl_resource *resource);

static void _wl_surface_frame(struct wl_client   *client,
                              struct wl_resource *resource, uint32_t callback);

static void _wl_surface_damage(struct wl_client   *client,
                               struct wl_resource *resource, int32_t x,
                               int32_t y, int32_t width, int32_t height);

static void _wl_surface_set_opaque_region(struct wl_client   *client,
                                          struct wl_resource *resource,
                                          struct wl_resource *region);

static void _wl_surface_set_input_region(struct wl_client   *client,
                                         struct wl_resource *resource,
                                         struct wl_resource *region);

static void _wl_surface_set_buffer_transform(struct wl_client   *client,
                                             struct wl_resource *resource,
                                             int32_t             transform);

static void _wl_surface_set_buffer_scale(struct wl_client   *client,
                                         struct wl_resource *resource,
                                         int32_t             scale);

static void _wl_surface_damage_buffer(struct wl_client   *client,
                                      struct wl_resource *resource, int32_t x,
                                      int32_t y, int32_t width, int32_t height);

static void _wl_surface_offset(struct wl_client   *client,
                               struct wl_resource *resource, int32_t x,
                               int32_t y);

static void _wl_surface_destroy(struct wl_client   *client,
                                struct wl_resource *resource);

static void _wl_surface_handle_resource_destroy(struct wl_resource *resource);

static struct vt_buffer_attachment_t *
_wayland_buffer_attachment_get_or_create(struct vt_buffer_t *buf,
                                         struct wl_resource *res);

static void _wayland_buffer_attachment_destroy(struct vt_buffer_t *buf,
                                               const void *owner, void *data);
static void _wayland_buffer_attachment_end_use(struct vt_buffer_t *buf,
                                               const void *owner, void *data);
static void _wayland_buffer_handle_res_destroy(struct wl_listener *listener,
                                               void               *data);

static const struct wl_surface_interface surface_impl = {
    .attach = _wl_surface_attach,
    .commit = _wl_surface_commit,
    .damage = _wl_surface_damage,
    .frame = _wl_surface_frame,
    .set_opaque_region = _wl_surface_set_opaque_region,
    .set_input_region = _wl_surface_set_input_region,
    .set_buffer_scale = _wl_surface_set_buffer_scale,
    .set_buffer_transform = _wl_surface_set_buffer_transform,
    .offset = _wl_surface_offset,
    .destroy = _wl_surface_destroy,
    .damage_buffer = _wl_surface_damage_buffer,
#ifdef WL_SURFACE_GET_RELEASE_SINCE_VERSION
    .get_release = vt_proto_surface_release_request,
#endif
};

static const struct vt_buffer_attachment_implementation_t
    wayland_buffer_attachment_impl = {
        .end_use = _wayland_buffer_attachment_end_use,
        .destroy = _wayland_buffer_attachment_destroy};

struct vt_proto_wl_surface_t {
  struct vt_compositor_t *comp;
};

static struct vt_proto_wl_surface_t _proto;

void _wl_surface_attach(struct wl_client *client, struct wl_resource *resource,
                        struct wl_resource *buffer, int32_t x, int32_t y) {
  VT_PROFILE_SCOPE();
  struct vt_surface_t *surf =
      resource ? wl_resource_get_user_data(resource) : NULL;

  if (!surf) {
    VT_PARAM_CHECK_FAIL(_proto.comp);
    return;
  }

  VT_TRACE(surf->comp->log, "Got compositor.surface_attach");

  bool legacy_offset = false;

  /* Offset handling */
  if (wl_resource_get_version(resource) >= WL_SURFACE_OFFSET_SINCE_VERSION) {
    if (x != 0 || y != 0) {
      wl_resource_post_error(
          resource, WL_SURFACE_ERROR_INVALID_OFFSET,
          "wl_surface.attach x/y must be zero for wl_surface version >= %u",
          WL_SURFACE_OFFSET_SINCE_VERSION);
      return;
    }
  } else {
    legacy_offset = true;
  }

  if (buffer && !vt_proto_xdg_decoration_validate_attach(surf))
    return;

  /* Buffer handling */
  struct vt_buffer_t *new_buf = NULL;

  if (buffer) {
    new_buf = vt_wl_buffer_ref(buffer);

    if (!new_buf) {
      VT_WL_OUT_OF_MEMORY(surf->comp, client);
      return;
    }

    if (new_buf->retired_target ||
        (new_buf->target &&
         (!new_buf->target->lent ||
          !vt_surface_has_role(surf, VT_SURFACE_ROLE_VT_SHELL_OUTPUT) ||
          surf->role.data != new_buf->target->output->shell_output))) {
      vt_buffer_unref(&new_buf);
      wl_resource_post_error(resource, 0, "invalid output buffer attachment");
      return;
    }
  }

  /* Modify pending state after everything succeeded */
  if (legacy_offset) {
    surf->pending.offset_set = true;
    surf->pending.offset_x = x;
    surf->pending.offset_y = y;
  }

  /* Replace any previously pending buffer */
  if (surf->pending.buf)
    vt_buffer_unref(&surf->pending.buf);

  surf->pending.buf = new_buf;
  surf->pending.buffer_attached = true;
}

void _wl_surface_commit(struct wl_client   *client,
                        struct wl_resource *resource) {
  VT_PROFILE_SCOPE();
  (void)client;
  struct vt_surface_t *surf = wl_resource_get_user_data(resource);

  if (!surf) {
    VT_PARAM_CHECK_FAIL(_proto.comp);
    return;
  }

  VT_TRACE(surf->comp->log, "Got wl_surface.commit for surface %p",
           (void *)surf);

#ifdef WL_SURFACE_GET_RELEASE_SINCE_VERSION
  if (!wl_list_empty(&surf->pending.release_callbacks) && !surf->pending.buf) {
    wl_resource_post_error(resource, WL_SURFACE_ERROR_NO_BUFFER,
                           "release callbacks need a non-null attachment");
    return;
  }
#endif

  /* the shell can unbind between attach and commit */
  if (surf->pending.buf && surf->pending.buf->retired_target) {
    wl_resource_post_error(resource, 0, "retired output buffer");
    return;
  }

  if (!vt_surface_validate_commit(surf)) {
    VT_ERROR(surf->comp->log, "wl_surface.commit: Commit validation failed");
    return;
  }

  if (!vt_surface_emit_content_update(surf)) {
    VT_ERROR(surf->comp->log,
             "wl_surface.commit: Failed to emit content update");
    return;
  }

  vt_proto_text_input_surface_commit(surf);
  VT_TRACE(surf->comp->log, "surface.commit Finsihed commit.");
}

static void _surface_frame_callback_destroy(struct wl_resource *resource) {
  VT_PROFILE_SCOPE();
  struct vt_surface_frame_callback_t *cb = wl_resource_get_user_data(resource);

  if (!cb)
    return;

  wl_list_remove(&cb->link);
  wl_list_init(&cb->link);

  free(cb);
}

void _wl_surface_frame(struct wl_client *client, struct wl_resource *resource,
                       uint32_t callback) {
  VT_PROFILE_SCOPE();
  struct vt_surface_t *surf =
      resource ? wl_resource_get_user_data(resource) : NULL;

  if (!surf) {
    VT_PARAM_CHECK_FAIL(_proto.comp);
    return;
  }

  VT_TRACE(surf->comp->log, "Got wl_surface.frame");

  struct wl_resource *res =
      wl_resource_create(client, &wl_callback_interface, 1, callback);

  if (!res) {
    VT_WL_OUT_OF_MEMORY(_proto.comp, client);
    return;
  }

  struct vt_surface_frame_callback_t *cb = calloc(1, sizeof(*cb));

  if (!cb) {
    wl_resource_destroy(res);
    VT_WL_OUT_OF_MEMORY(_proto.comp, client);
    return;
  }
  cb->res = res;
  wl_list_init(&cb->link);

  wl_resource_set_implementation(res, NULL, cb,
                                 _surface_frame_callback_destroy);

  wl_list_insert(surf->pending.frame_callbacks.prev, &cb->link);

  VT_TRACE(surf->comp->log,
           "wl_surface.frame: Queued callback %p for surface %p.", (void *)cb,
           (void *)surf);
}
void _wl_surface_damage(struct wl_client *client, struct wl_resource *resource,
                        int32_t x, int32_t y, int32_t width, int32_t height) {
  VT_PROFILE_SCOPE();
  (void)client;
  struct vt_surface_t *surf =
      resource ? wl_resource_get_user_data(resource) : NULL;

  if (!surf) {
    VT_PARAM_CHECK_FAIL(_proto.comp);
    return;
  }

  VT_TRACE(surf->comp->log, "Got wl_surface.damage");

  pixman_region32_union_rect(&surf->pending.damage_surface,
                             &surf->pending.damage_surface, x, y, width,
                             height);

  VT_TRACE(surf->comp->log,
           "wl_surface.damage: Accumulated damage [x: %i, y: %i, w: %i, "
           "h: %i] into pending surface damage of surface %p",
           x, y, width, height, (void *)surf);
}

void _wl_surface_damage_buffer(struct wl_client   *client,
                               struct wl_resource *resource, int32_t x,
                               int32_t y, int32_t width, int32_t height) {
  VT_PROFILE_SCOPE();
  (void)client;
  struct vt_surface_t *surf =
      resource ? wl_resource_get_user_data(resource) : NULL;

  if (!surf) {
    VT_PARAM_CHECK_FAIL(_proto.comp);
    return;
  }

  VT_TRACE(surf->comp->log, "Got wl_surface.damage_buffer");

  pixman_region32_union_rect(&surf->pending.damage_buffer,
                             &surf->pending.damage_buffer, x, y, width, height);

  VT_TRACE(surf->comp->log,
           "wl_surface.damage_buffer: Accumulated damage [x: %i, y: %i, w: %i, "
           "h: %i] into pending buffer damage of surface %p",
           x, y, width, height, (void *)surf);
}

void _wl_surface_set_opaque_region(struct wl_client   *client,
                                   struct wl_resource *resource,
                                   struct wl_resource *region) {
  VT_PROFILE_SCOPE();
  (void)client;
  struct vt_surface_t *surf = wl_resource_get_user_data(resource);

  if (!surf) {
    VT_PARAM_CHECK_FAIL(_proto.comp);
    return;
  }

  struct vt_region_t *r = NULL;

  if (region) {
    r = wl_resource_get_user_data(region);

    if (!r)
      return;
  }

  pixman_region32_clear(&surf->pending.opaque_region);

  if (region) {
    pixman_region32_copy(&surf->pending.opaque_region, &r->region);
  }

  surf->pending.opaque_region_changed = true;

  VT_TRACE(surf->comp->log,
           "wl_surface.set_opaque_region: updated pending opaque region for "
           "surface %p",
           (void *)surf);
}

void _wl_surface_set_input_region(struct wl_client   *client,
                                  struct wl_resource *resource,
                                  struct wl_resource *region) {
  VT_PROFILE_SCOPE();
  (void)client;
  struct vt_surface_t *surf = wl_resource_get_user_data(resource);

  if (!surf) {
    VT_PARAM_CHECK_FAIL(_proto.comp);
    return;
  }

  struct vt_region_t *r = NULL;

  if (region) {
    r = wl_resource_get_user_data(region);

    if (!r)
      return;
  }

  pixman_region32_clear(&surf->pending.input_region);

  surf->pending.input_region_infinite = r == NULL;

  if (r) {
    pixman_region32_copy(&surf->pending.input_region, &r->region);
  }

  surf->pending.input_region_changed = true;

  VT_TRACE(surf->comp->log,
           "wl_surface.set_input_region: updated pending input region for "
           "surface %p",
           (void *)surf);
}

void _wl_surface_set_buffer_transform(struct wl_client   *client,
                                      struct wl_resource *resource,
                                      int32_t             transform) {
  VT_PROFILE_SCOPE();
  (void)client;
  struct vt_surface_t *surf =
      resource ? wl_resource_get_user_data(resource) : NULL;

  if (!surf) {
    VT_PARAM_CHECK_FAIL(_proto.comp);
    return;
  }

  if (transform < WL_OUTPUT_TRANSFORM_NORMAL ||
      transform > WL_OUTPUT_TRANSFORM_FLIPPED_270) {
    wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_TRANSFORM,
                           "invalid transform %d", transform);
    VT_WARN(surf->comp->log, "%p", (void *)surf);
    return;
  }

  surf->pending.buffer_transform = transform;

  surf->pending.buffer_transform_changed = true;

  VT_TRACE(surf->comp->log,
           "wl_surface.set_buffer_transform: Set pending transform=%d for "
           "surface %p",
           transform, (void *)surf);
}

void _wl_surface_set_buffer_scale(struct wl_client   *client,
                                  struct wl_resource *resource, int32_t scale) {
  VT_PROFILE_SCOPE();
  (void)client;
  /* [0]: Sets buffer scale for HiDPi displays. This needs to be
   * applied when rendering. */
  struct vt_surface_t *surf =
      resource ? wl_resource_get_user_data(resource) : NULL;

  if (!surf) {
    VT_PARAM_CHECK_FAIL(_proto.comp);
    return;
  }

  /* 1. Check for invalid input.
   * According to the spec, a scale < 1 is not valid. */
  if (scale < 1) {
    wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_SCALE,
                           "invalid buffer scale %d", scale);
    return;
  }

  /* 1. Set the buffer scale*/
  surf->pending.buffer_scale = scale;
  surf->pending.buffer_scale_changed = true;

  VT_TRACE(surf->comp->log,
           "wl_surface.set_buffer_scale: Set pending scale=%d for surface %p",
           scale, (void *)surf);
}

void _wl_surface_offset(struct wl_client *client, struct wl_resource *resource,
                        int32_t x, int32_t y) {
  VT_PROFILE_SCOPE();
  (void)client;
  struct vt_surface_t *surf = wl_resource_get_user_data(resource);

  if (!surf) {
    VT_PARAM_CHECK_FAIL(_proto.comp);
    return;
  }

  surf->pending.offset_x = x;
  surf->pending.offset_y = y;
  surf->pending.offset_set = true;

  VT_TRACE(surf->comp->log,
           "wl_surface.offset: Set pending offset=[%d, %d] for surface %p", x,
           y, (void *)surf);
}

void _wl_surface_destroy(struct wl_client   *client,
                         struct wl_resource *resource) {
  (void)client;
  struct vt_surface_t *surf =
      ((struct vt_surface_t *)wl_resource_get_user_data(resource));

  if (!surf) {
    VT_PARAM_CHECK_FAIL(_proto.comp);
    return;
  }

  VT_TRACE(surf->comp->log,
           "Got wl_surface.destroy: Destroying surface resource.");

  wl_resource_destroy(resource);
}

void _wl_surface_handle_resource_destroy(struct wl_resource *resource) {
  struct vt_surface_t *surf = wl_resource_get_user_data(resource);

  if (!surf || !surf->comp) {
    VT_PARAM_CHECK_FAIL(_proto.comp);
    return;
  }

  VT_TRACE(surf->comp->log, "Got wl_surface.destroy");

  /* A submitted frame may still be awaiting its page-flip event. Drop all
   * borrowed references before freeing the surface, including duplicates
   * and entries on other outputs. */
  struct vt_output_t *output;

  wl_list_for_each(output, &surf->comp->outputs, link_global) {
    struct vt_presented_surface_t *entry, *tmp;

    wl_list_for_each_safe(entry, tmp, &output->presented_surfaces, link) {
      if (entry->surf != surf)
        continue;

      wl_list_remove(&entry->link);
      free(entry);
    }
  }

  vt_subsurface_surface_destroy(surf);

  vt_proto_pointer_constraints_surface_destroy(surf);
  vt_proto_keyboard_shortcuts_inhibit_surface_destroy(surf);
  vt_proto_viewporter_surface_destroy(surf);
  vt_proto_commit_timing_surface_destroy(surf);
  vt_proto_fifo_surface_destroy(surf);

  if (surf->tearing_control)
    wl_resource_set_user_data(surf->tearing_control, NULL);

  if (surf->alpha_modifier)
    wl_resource_set_user_data(surf->alpha_modifier, NULL);

  if (surf->content_type)
    wl_resource_set_user_data(surf->content_type, NULL);

  vt_proto_fractional_scale_surface_destroy(surf);
  vt_proto_surface_outputs_forget_surface(surf);
  vt_proto_presentation_discard(&surf->presentation_feedbacks);
  surf->res = NULL;

  struct vt_seat_t *seat = surf->comp->seat;

  if (seat && seat->cursor_output_surface == surf)
    seat->cursor_output_surface = NULL;

  if (seat && seat->drag.icon == surf)
    seat->drag.icon = NULL;

  if (surf->mapped) {
    vt_surface_set_mapped(surf, false);
  } else {
    if (seat)
      vt_proto_wl_data_device_surface_unavailable(seat, surf);

    vt_window_manager_surface_unavailable(&surf->comp->wm, surf);
  }

  if (surf->comp->seat) {
    struct vt_seat_t *seat = surf->comp->seat;

    assert(seat->kb_focus.surf != surf);
    assert(seat->ptr_focus.surf != surf);

    if (seat->cursor.surf == surf) {
      seat->cursor.surf = NULL;
      seat->cursor.owner = NULL;
    }
  }

  /* Unlink from compositor list */
  wl_list_remove(&surf->link);

  if (surf->scene_node) {
    vt_scene_node_damage_whole(surf->comp, surf->scene_node);
    vt_scene_node_destroy(surf->comp, surf->scene_node);
    surf->scene_node = NULL;
  }

  vt_surface_pending_state_fini(&surf->pending);
  vt_surface_applied_state_fini(&surf->applied);

  {
    struct vt_content_update_t *cu, *tmp;

    wl_list_for_each_safe(cu, tmp, &surf->content_updates, queue_link) {
      vt_content_update_destroy(cu);
    }
  }

  {
    struct vt_surface_addon_t *addon, *tmp;

    wl_list_for_each_safe(addon, tmp, &surf->addons, link) {
      vt_surface_addon_destroy(addon);
    }
  }

  // The applied buffer use belongs to the surface, independently of its
  // pending state and queued content updates.
  vt_surface_apply_buffer_use(surf, NULL);

  wl_resource_set_user_data(resource, NULL);
  free(surf);
}

static struct vt_buffer_attachment_t *
_wayland_buffer_attachment_get_or_create(struct vt_buffer_t *buf,
                                         struct wl_resource *res) {
  VT_PROFILE_SCOPE();
  struct vt_buffer_attachment_t *wl_attachment =
      vt_buffer_find_attachment(buf, NULL, &wayland_buffer_attachment_impl);

  if (!wl_attachment) {
    struct vt_wayland_buffer_attachment_t *wl_data =
        calloc(1, sizeof(*wl_data));

    if (!wl_data) {
      return NULL;
    }

    wl_data->resource = res;

    wl_attachment = vt_buffer_add_attachment(buf, NULL, wl_data,
                                             &wayland_buffer_attachment_impl);

    if (!wl_attachment) {
      free(wl_data);
      return NULL;
    }

    wl_data->resource_destroy_listener.notify =
        _wayland_buffer_handle_res_destroy;

    wl_resource_add_destroy_listener(wl_data->resource,
                                     &wl_data->resource_destroy_listener);
  }

  return wl_attachment;
}

static void _wayland_buffer_attachment_destroy(struct vt_buffer_t *buf,
                                               const void *owner, void *data) {
  VT_PROFILE_SCOPE();
  (void)buf;
  (void)owner;

  struct vt_wayland_buffer_attachment_t *wl_buf = data;

  if (!wl_buf)
    return;

  free(wl_buf);
}

static void _wayland_buffer_attachment_end_use(struct vt_buffer_t *buf,
                                               const void *owner, void *data) {
  VT_PROFILE_SCOPE();
  (void)buf;
  (void)owner;

  struct vt_wayland_buffer_attachment_t *wl_buf = data;

  if (!wl_buf)
    return;

  if (wl_buf->resource)
    wl_buffer_send_release(wl_buf->resource);
}

static void _wayland_buffer_handle_res_destroy(struct wl_listener *listener,
                                               void               *data) {
  VT_PROFILE_SCOPE();
  (void)data;

  struct vt_wayland_buffer_attachment_t *wl_buf =
      wl_container_of(listener, wl_buf, resource_destroy_listener);

  wl_buf->resource = NULL;

  wl_list_remove(&wl_buf->resource_destroy_listener.link);
  wl_list_init(&wl_buf->resource_destroy_listener.link);
}

struct vt_buffer_t *vt_wl_buffer_ref(struct wl_resource *buffer) {
  struct vt_buffer_t *buf =
      vt_buffer_get_or_create_from_wayland_resource(buffer);

  /* the output pool releases its buffers when it lends them again */
  if (!buf || (!buf->target && !buf->retired_target &&
               !_wayland_buffer_attachment_get_or_create(buf, buffer)))
    return NULL;

  return vt_buffer_ref(buf);
}

bool vt_proto_wl_surface_init(struct vt_surface_t *surf,
                              struct wl_client *client, uint32_t id,
                              uint32_t version) {
  if (!surf) {
    return false;
  }

  // Get the surface's wayland resource
  struct wl_resource *res =
      wl_resource_create(client, &wl_surface_interface, version, id);

  if (!res) {
    VT_WL_OUT_OF_MEMORY(surf->comp, client);
    return false;
  }
  wl_resource_set_implementation(res, &surface_impl, surf,
                                 _wl_surface_handle_resource_destroy);
  surf->res = res;

  _proto.comp = surf->comp;
  wl_list_insert(&surf->comp->surfaces, &surf->link);
  vt_proto_surface_outputs_track(surf);

  return true;
}
